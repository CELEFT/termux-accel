# B1：H.264 合成 SPS/PPS 与首个 IDR 合并提交 —— A/B 实验结果

## 1. Git 与工作区

| 项 | 值 |
|---|---|
| Branch | `debug/ffmpeg-syncsurface-stall` |
| HEAD（实验前） | `1e668da` |
| 工作区 | 干净 |
| 注意 | 任务书标注的基线是 `94910a9`；实际已推进到 `1e668da`（其上是**仅文档**提交，代码差异为零） |

## 2. 环境

| 项 | 值 |
|---|---|
| 设备 / SoC | vivo V2352A / Qualcomm SM8635 |
| Android / Kernel | 14 (SDK 34) / 6.1.57-android14 |
| 容器 | TMOE Debian，PRoot |
| NDK / API | r30 (30.0.16248370) / API 36 |
| libva | 1.23.0 |
| Daemon | `acceld`，原生 Termux，`TVA_MC_TRACE=1`，日志 `/tmp/acceld.log` |
| 驱动 | `vaapi/tva_drv_video.so`（本轮重新构建，0 诊断） |
| FFmpeg | 容器内系统 ffmpeg |

输入：

```
testdata/h264_baseline.h264
sha256 = 90ff48d9db826054c5f0c2d4429351ab8ce5c1888ae4fa95afc14e363637f9c1
size   = 1,213,969 B   编码 = H.264 ConstrainedBaseline 1280×720，90 帧
```

## 3. 实验设计

**同一二进制**跑两臂，靠环境变量切换，保证只变一个变量。

| 组 | 环境 | 行为 |
|---|---|---|
| A | `TVA_VA_SPS_SYNTH=1` | 合成 SPS/PPS 作为**独立**上行单元（当前实现） |
| B | `TVA_VA_SPS_SYNTH=1 TVA_VA_AU_MERGE=1` | 合成 SPS/PPS 与首个 IDR **合并**为一个上行单元 |

B 臂实现要点（`vaapi/tva_va.c`，`tva_EndPicture()`）：

- 是否 IDR **由其自身 NAL 头判定**（`nal_ref_idc != 0 && nal_unit_type == 5`），
  不是「第一个 picture 必然是 IDR」的假设。非 IDR 时该臂不生效，走正常路径。
- 合并缓冲区做溢出检查（`total < n || total > 8 MiB` 则拒绝），分配失败/超限/提交失败
  均返回错误且**不置 `ps_sent`**。
- 合并成功后跳过 `submit_picture()`，避免 slice 被提交两次。
- `TVA_VA_AU_MERGE` 未设置时，代码路径与实验前**逐字节相同**。

## 4. 结果

| 组 | 运行 | ffmpeg exit | 驱动 stored | daemon VIDEO 出帧 | daemon 入队 | 合并日志 |
|---|---|---|---|---|---|---|
| A | A1 | 251 | **3** | 3 | 12 | 0 |
| A | A2 | 251 | **3** | 3 | 12 | 0 |
| B | B1 | 251 | **0** | **0** | **0** | 1 |
| B | B2 | 251 | **0** | **0** | **0** | 1 |

A 组稳定复现「3 帧后停滞」，与已记录现象一致。

B 组驱动侧确认执行了合并：

```
[tva-va] merged AU: sps+pps=21 slice=26999 total=27024 idr=1
[tva-va] merged SPS+PPS with first IDR into one unit
[tva-va] SyncSurface(1): no frame arrived
```

但 daemon 侧：

```
[6] session end: 0 results (0 B), 2 submissions
```

**只有 2 个提交**（DECCFG + 合并单元），且 **`queued` 为 0** ——
`mc_execute()` 从未把合并单元送进 MediaCodec。

## 5. 原因：合并单元被后端当作纯参数集吞掉

`src/backend_mediacodec.c` 第 698 行：

```c
if (is_param_set(c->codec_id, in, in_len)) {
```

而 `is_param_set()` 第 160 行对 H.264 的判定是：

```c
int t = b[off] & 0x1f;
return (t == 7 || t == 8);          /* 只看第一个 NAL */
```

合并单元以 **SPS（type 7）** 开头，因此被判定为「纯参数集」，
整包 27,024 B（含 IDR slice）被累积进 CSD，slice 从未进入解码器。

**这不是 H1 被证伪，而是 H1 没有被执行到。** 实验变量在到达解码器之前就被拦截了。

## 6. H1 结论：**INCONCLUSIVE**

判定依据（任务书 §7.2）：

- B 组没有输出 90 帧 → 不能写 SUPPORTED。
- 但 B 组也**没有把合并后的 access unit 交给解码器** → 不能写 NOT SUPPORTED。

要真正检验 H1，必须先让合并单元以**帧数据**的方式进入 MediaCodec，
而不是被 `is_param_set()` 拦成 CSD。这需要改动 backend 的分类规则 ——
本轮任务书明确禁止，故到此为止。

## 7. H2 观察（只记录，不与 H1 混谈）

读 `mc_submit_csd()` 与 `mc_configure()` 后确认：

| 问题 | 实测 |
|---|---|
| CSD 走 `AMediaFormat` 的 `csd-0` 还是输入 buffer | **输入 buffer** |
| 是否设置 codec-config 标志 | 是：`AMEDIADECODEC_BUFFER_FLAG_CODEC_CONFIG` |
| PTS / size | `queueInputBuffer(idx, 0, csd_len, 0, FLAG_CODEC_CONFIG)`，PTS=0 |
| 发生在 configure 前 / start 前 / start 后 | **start 之后**（`mc_execute` 收到参数集单元时才提交） |
| configure/start 的返回值 | 日志 `[mc] configure: started ok`，无失败 |

**未验证**（本轮不测）：该设备是否接受「codec 已 start 后」的 codec-config 缓冲区。
若要验，需单独实验，不能与 H1 混在同一轮。

## 8. 回归（默认开关下，`TVA_VA_SPS_SYNTH` 与 `TVA_VA_AU_MERGE` 均未设置）

| 用例 | 结果 | 证据 |
|---|---|---|
| H.264 1280×720 | **PASS** | 90/90 |
| H.264 810×1440 | **PASS** | 90/90 |
| H.264 1282×722 | **PASS** | 90/90 |
| HEVC 2560×1440 | **PASS** | 30/30 |
| HEVC 3840×2160 | **PASS** | 30/30 |
| AV1 2560×1440 | **PASS** | 30/30 |
| AV1 3840×2160 | **PASS** | 30/30 |
| 构建（驱动 / daemon） | **PASS** | 各 0 诊断 |
| `git diff` 是否触及 backend / IPC ABI | 否 | 仅 `vaapi/tva_va.c` |

## 9. 修改文件

| 文件 | 修改 | 理由 |
|---|---|---|
| `vaapi/tva_va.c` | 新增 `TVA_VA_AU_MERGE` 实验臂：IDR 判定、合并缓冲区、溢出与失败处理、跳过重复提交 | 检验 H1 |
| `doc/B1-H264-AU-EXPERIMENT.md` | 本报告 | — |

未修改 `include/accel.h`、`src/backend_mediacodec.c`、`src/acceld.c`。

## 10. 下一步建议

H1 要变得可检验，必须解决「分类器把合并单元当 CSD」这一前置问题。三条路线：

1. **后端按「是否含 VCL NAL」分类，而不是只看首个 NAL**
   —— 一个单元里既有参数集又有 slice 时，把参数集并入 CSD，同时把 slice 喂给解码器。
   这是最贴近语义的修法，但需要改 backend（本轮禁止）。
2. **驱动侧不改，改由后端识别「参数集 + 首个 VCL」这一形态**，等价于 1。
3. 先验 H2：确认「start 之后提交 codec-config」是否被该设备接受。
   若 H2 不成立，A 组的 3 帧现象可能另有解释，H1 的优先级要重排。

**建议顺序：先 H2（只读代码 + 一次可控实验，不碰 backend），再决定 H1 是否需要改 backend。**

## 11. 未验证项（NOT VERIFIED）

- 合并 access unit 进入解码器后的行为（被拦截，未到达）。
- 像素有效性（本组无输出）。
- hwdownload（依赖 B1 通过）。
- 编码器、VP8/VP9、能力公布、`accel-client --file`（本轮范围外，NOT RUN）。
