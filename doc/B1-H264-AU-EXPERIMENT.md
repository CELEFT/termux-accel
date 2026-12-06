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

---

# 第二轮：H2 否决与 H1 的有效检验（2026-12-06 13:26）

## 状态变化

| 项 | 上一轮 | 本轮 |
|---|---|---|
| H1 | INCONCLUSIVE（未到达解码器） | **NOT SUPPORTED**（已到达，仍 3 帧） |
| H2 | 未验证 | **NOT SUPPORTED**（被既有证据否决） |
| backend 分类器 | 只看首个 NAL | 扫描全部 NAL |

## H2：被既有工作路径否决

H2 假设「MediaCodec 已 start 后用 `BUFFER_FLAG_CODEC_CONFIG` 提交 CSD 不被接受」。

**否证**：smoke 测试走的正是这条路径，且 90/90 通过。

实测（`TVA_MC_TRACE=1`，`testdata/h264_baseline.h264`，1280×720）：

```
[mc] queued seq=4 codec=0 in_len=612 ...     ← 入队 seq 从 4 开始
入队总数: 91 · VIDEO 出帧: 90
[mc] configure#27 caller=context_create ... started ok
[mc] configure#28 caller=deccfg ... started ok   ← CSD 在 start 之后提交
```

seq 1–3 未出现在 queued 列表 → 它们被 `is_param_set()` 收进 CSD，
经 `mc_submit_csd()` 以 `AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG` 在 **start 之后**提交，
随后 90 帧全部解出。

**结论：该设备接受「start 之后提交 codec-config」，H2 的前提不成立。**
无需再做替代交付方式的 A/B —— 替代方案要解决的问题不存在。

（注：这不排除 CSD 内容有别的缺陷，但「start 之后」这一时序因素已被排除。）

## H1：分类器修复后可被真正检验

### 修复内容

`src/backend_mediacodec.c`：新增 `nal_kinds()` 遍历全部 Annex-B NAL
（识别 3/4 字节起始码），`is_param_set()` 改为：

```c
return ps && !vcl;      /* 只有不含 VCL 的单元才是 CSD */
```

含 VCL 的混合单元走解码路径，解码器自行解析带内参数集。

### A/B 结果（分类器修复后，同一二进制）

| 组 | 运行 | exit | stored | VIDEO | queued | class(data) | class(csd) |
|---|---|---|---|---|---|---|---|
| A | A1 | 251 | 3 | 3 | 12 | 12 | 1 |
| A | A2 | 251 | 3 | 3 | 12 | 12 | 1 |
| B | B1 | 251 | **3** | **3** | **12** | **12** | **0** |
| B | B2 | 251 | **3** | **3** | 10 | 10 | 0 |

B 组的合并单元**确实被分类为 data 并进入解码器**（`class(csd)=0`、`queued=12`），
这是 H1 的第一次有效检验。

**结果：仍然只有 3 帧。H1 = NOT SUPPORTED。**

即使 SPS+PPS+IDR 位于同一个输入 buffer，MediaCodec 依旧在输出 3 帧后停止。

## 由此确立的事实

1. 停滞与 **AU 打包方式无关**（打包与未打包同为 3 帧）。
2. 停滞与 **CSD 提交时序无关**（该时序在 smoke 路径上工作正常）。
3. 停滞发生在 **输入已被解码器接受之后** —— 12 个单元全部 `queued`，
   解码器输出前 3 帧后不再输出，客户端同步超时。

因此故障分类确定为 **B 类**，且范围已收窄到：
**媒体解码器在这条输入上，解码到第 4 个 picture 时停止产出。**

## 尚未验证的下一批假设

- **H3**：ffmpeg 的 slice 数据缺少解码器所需的某个元素（例如 slice 头之后的
  `slice_type`/`frame_num` 与 SPS 的 `log2_max_frame_num_minus4` 不匹配），
  导致第 4 帧起解码失败且不报错。
- **H4**：ffmpeg 每帧一次 `vaSyncSurface` 造成输入饥饿 —— 客户端阻塞等待输出，
  而解码器需要更多输入才继续产出，形成死锁。
  判别方法：把 driver 的同步预算临时改小（只用于实验）观察是否提交更多输入，
  或统计「客户端阻塞期间 uplink 是否有待处理单元」。
- **H5**：`low-latency` / `vendor.qti-ext-dec-picture-order.enable` 两个私有键在
  ffmpeg 这类「每次一帧」的喂入节奏下改变了解码器的输出策略。
  注意：上一轮曾用 `DMD_NO_*` 关闭它们测试 AV1 4K，**未针对本故障测试过**。

## 本轮回归

| 用例 | 结果 | 证据 |
|---|---|---|
| H.264 1280×720 | PASS | 90/90，luma 7,181,037 |
| H.264 810×1440 | PASS | 90/90，luma 9,302,071 |
| H.264 1282×722 | PASS | 90/90，luma 7,435,158 |
| HEVC 2560×1440 | PASS | 30/30 |
| HEVC 3840×2160 | PASS | 30/30 |
| AV1 2560×1440 | PASS | 30/30 |
| AV1 3840×2160 | PASS | 30/30 |

（首轮回归曾因漏设 `TVA_VA_DEBUG=1` 得到 stored=0，那是日志未开，非回归；已重跑取真实计数。）

---

# 第三轮：根因锁定为**合成参数集的保真度**（2026-12-06 13:35）

## 决定性对照

同一二进制、同一码流、同一 daemon，**只改变参数集来源**：

| 参数集来源 | ffmpeg exit | 驱动 stored | daemon VIDEO | 入队 |
|---|---|---|---|---|
| 合成（`TVA_VA_SPS_SYNTH=1`） | 251 | **3** | 3 | 10–12 |
| **文件里的真实 SPS/PPS**（`TVA_VA_PS_FILE=<stream>`） | **0** | **90** | **90** | **90** |

```
[tva-va] using parameter sets from .../testdata/h264_baseline.h264 (114 bytes)
[tva-va] synthesised SPS+PPS (114 bytes) after DECCFG
→ stored=90  VIDEO=90  入队=90  exit=0
```

**结论：整条 ffmpeg → VA-API → MediaCodec 链路是通的。**
唯一的缺陷是合成器产出的 SPS/PPS 与该设备解码器所要求的不完全一致。

## 本轮排除的假设

| 假设 | 结果 | 证据 |
|---|---|---|
| AU 打包方式（H1） | **否决** | 合并与不合并同为 3 帧，且合并单元已正确分类为 data |
| CSD 提交时序（H2） | **否决** | smoke 路径同样在 start 之后以 CODEC_CONFIG 提交，90/90 |
| 喂入节奏 / 输入饥饿（H4） | **否决** | smoke 在 `TVA_VA_DEPTH=1`（每帧同步）下仍 90/90 |
| PPS 内容 | **已修正，非根因** | 修正后 PPS 与真实流逐字节一致（`68cb83cb20`），仍 3 帧 |
| VUI 缺失 | **已加，非根因** | 加入最小 VUI 后仍 3 帧 |

## 已修正的内容（保留）

1. **PPS 使用真实字段**，不再写死 0：
   - `num_ref_idx_l0_default_active_minus1` ← `VASliceParameterBufferH264`
   - `pic_init_qp_minus26` / `pic_init_qs_minus26` / `chroma_qp_index_offset`
     ← `VAPictureParameterBufferH264`
   - 修正后合成 PPS 与真实 PPS **逐字节一致**。
2. **SPS 加入最小 VUI**（timing_info）。
3. **`TVA_VA_DEPTH`**：smoke 的流水深度可配置，用于隔离喂入节奏。
4. **`TVA_VA_PS_FILE`**：实验开关，从基本码流读取真实 SPS/PPS 替代合成。

## 仍未定位：合成 SPS 与真实 SPS 的剩余差异

已知差异（合成 vs 真实）：

| 字段 | 合成 | 真实 | 说明 |
|---|---|---|---|
| `constraint_set_flags` | 0x00 | 0xC0 | VA-API **不提供**该字段 |
| `level_idc` | 40 (写死) | 31 | VA-API **不提供**该字段 |
| VUI 内容 | 最小（仅 timing） | 完整 | 已加最小版，非根因 |
| SPS 尾部 | `…05 b9` | `…05 bb 01 10 …` | 受上述字段影响 |

`VAPictureParameterBufferH264` **不携带** `level_idc` 与 constraint flags
（已用 `grep` 确认结构体无该成员），因此无法直接保真。

## 下一步（最小实验建议）

用二分法定位：把真实 SPS 的字段逐个替换为合成值，每步只改一个：

1. 真实 SPS + 合成 PPS → 若 90 帧，问题在 SPS；若 3 帧，问题在 PPS。
2. 在 1 的结论上，逐个替换 `constraint flags`（0xC0→0x00）、`level_idc`（31→40）、VUI。
3. 定位到具体字段后，再决定修法：
   - 若 `level_idc` 是关键 → 从 `VAConfigAttrib` 或驱动配置里取，或按分辨率推导合规值。
   - 若 constraint flags 是关键 → 按 profile 按惯例写入（Baseline/Main 写 0xC0）。
   - 若 VUI 是关键 → 按 `VAPictureParameterBufferH264` 可用信息补全。

## 本轮回归

七项 smoke 在分类器改动后全部通过（90/90 ×3、30/30 ×4，luma 非零）。
`TVA_VA_DEPTH` 与 `TVA_VA_PS_FILE` 均为默认关闭的实验开关。

---

# 第四轮：SPS 字段隔离（2026-12-06 15:17）

## 方法

不写解析器，直接**正向构造变体参数集文件**，用 `TVA_VA_PS_FILE` 注入，
其余一切不变（同一二进制、同一码流、同一 daemon、同一 PPS）。

真实 SPS 头部 `67 42 c0 1f …`：字节 2 = constraint_set_flags，字节 3 = level_idc，
单字节即可改，不引入 emulation-prevention 复杂度。

## 结果

| 实验 | flags | level | VUI | stored | VIDEO | exit |
|---|---|---|---:|---:|---:|
| R0 | 0xC0 | 31 | 真实 | **90** | 90 | 0 |
| R1 | 0x00 | 31 | 真实 | **90** | 90 | 0 |
| R2 | 0xC0 | 40 | 真实 | **90** | 90 | 0 |
| R3 | 0x00 | 40 | 真实 | **90** | 90 | 0 |

**constraint_set_flags 与 level_idc 均被排除。** R3 的这两个字段
（`0x00` / `40`）与合成 SPS 完全相同，仍然 90/90。

## 字段级 diff（合成 vs R3）

解析两者 RBSP，以下字段**全部一致**：

`profile_idc=66`、`constraint_set_flags=0x00`、`level_idc=40`、`sps_id=0`、
`log2_max_frame_num_minus4=0`、`pic_order_cnt_type=2`、`max_num_ref_frames=3`、
`gaps=0`、`pic_width_in_mbs_minus1=79`、`pic_height_in_map_units_minus1=44`、
`frame_mbs_only=1`、`direct_8x8_inference=1`、`frame_cropping=0`、`vui_present=1`。

**唯一差异在 VUI 的比特内容**：

```
合成: 67 42 00 28 d9 00 50 05 ba 10 00 00 03 00 10 00 00 03 03 28 40
R3  : 67 42 00 28 d9 00 50 05 bb 01 10 00 00 03 00 10 00 00 03 03 c0 f1 83 24 80
                                                             └──────────── 多出的字段
```

## 三种 VUI 状态的对照（同一路径）

| VUI | 结果 |
|---|---|
| 无 VUI | **3 帧** |
| 我们的最小 timing VUI | **3 帧** |
| 真实 VUI | **90 帧** |

**结论：决定因素是 VUI 的内容**，而当前手写的最小 VUI 不被该解码器接受。
注意「无 VUI」同样失败，所以不能简单地靠省略 VUI 绕开。

## 尚未完成

- 未解码真实 VUI 的完整字段（`aspect_ratio` / `video_signal_type` /
  `chroma_loc` / `bitstream_restriction` 等），因此不知道哪个字段是必需的。
- 未实现 §6 要求的 level 推导与 constraint flags 按 profile 生成
  （本轮已证明这两项不影响本用例，优先级应下调）。
- 合成 SPS 路径**仍未达到 90/90**。

## 下一步

解码真实的 VUI 字段，逐项对照我们的最小 VUI，找出必需字段后按语义补全。
若某些字段无法从 VA-API 获得，应按 H.264 语义省略而不是编造，
并明确记录「该字段信息不足，无法恢复」。

**参考**：真实 VUI 的尾部 `03 c0 f1 83 24 80` 形似 `bitstream_restriction` 段；
`bb` 与我们的 `ba` 仅最低位不同，说明 VUI 起始标志之后立刻出现分歧。

---

# 第五轮：真实 VUI 解析与运行时参数（2026-12-06 15:24）

## 已完成的解析（可靠结论）

真实 SPS，EPB 移除后 RBSP 23 B，VUI 在 bit 63–168 结束、剩余 8 bit 为 trailing，
**解析干净无错位**：

| VUI 字段 | 真实值 |
|---|---|
| aspect_ratio_info_present_flag | 1 |
| aspect_ratio_idc | 1（1:1 方形像素） |
| overscan_info | 0 |
| video_signal_type | 0 |
| chroma_loc_info | 0 |
| timing_info_present_flag | 1 |
| num_units_in_tick | 1 |
| time_scale | **60** |
| fixed_frame_rate_flag | **0** |
| nal_hrd / vcl_hrd | 0 / 0 |
| pic_struct_present_flag | 0 |
| bitstream_restriction_flag | 1 |
| motion_vectors_over_pic_boundaries | 1 |
| max_bytes_per_pic_denom | 0 |
| max_bits_per_mb_denom | 0 |
| log2_max_mv_length_h/v | 11 / 11 |
| max_num_reorder_frames | 0 |
| max_dec_frame_buffering | 3 |

## VUI 逐字段正向实验：**全部 90/90，VUI 不是根因**

以 Python 从零构造 SPS（非 patch 字节），逐组添加：

| 变体 | VUI 内容 | stored |
|---|---|---|
| R0_min | 仅 timing(1/60/0) | **90** |
| R1_ar | + aspect_ratio | **90** |
| R7_br | + bitstream_restriction | **90** |
| R9_ar_br | + 两者 | **90** |
| T50_F1 | timing(1/**50**/**1**) — 与 C 合成器同值 | **90** |
| T60_F1 / T50_F0 / T60_F0 | timing 其余组合 | **90** |

**结论：VUI 的任何字段与任何取值组合都不影响本用例。** 任务书假设的
aspect/overscan/video_signal/chroma_loc/timing/pic_struct/bitstream_restriction
**全部排除**。HRD 在真实流中不存在（NOT APPLICABLE）。

## C 合成器写出的 SPS 字节也是正确的

把 `/tmp/sps4`（直接调用 `tva_h264_build_sps_pps`）生成的 SPS 通过
`TVA_VA_PS_FILE` 喂回去：**90/90**。

所以合成器的**比特级输出没有问题**。

## 真正的差异在运行时参数

驱动在真实 FFmpeg 会话中收到的值（新增 `pps inputs` 日志）：

```
sps inputs: profile=13 poc_type=2 log2fn=0 log2poc=12 nref=3 w_mbs=79 h_mbs=44 entropy=0
pps inputs: qp26=-3 qs26=0 chroma_qp=-2 second_qp=-2 l0=0 l1=0 wpred=0 wbip=0 deblock=1
```

对比真实 PPS 解析结果：

| 字段 | 真实 PPS | 运行时 FFmpeg 给的值 |
|---|---|---|
| num_ref_idx_l0_default_active_minus1 | **2** | **0** |
| pic_init_qp_minus26 | -3 | -3 ✅ |
| chroma_qp_index_offset | -2 | -2 ✅ |

**`num_ref_idx_l0` 是唯一不吻合的字段**，且它决定 P 片参考列表长度。

## 未完成：单变量验证失败

试图只改 PPS 的 l0（真实 SPS + l0=0 / l0=2 两个 PPS）验证，结果：

| 变体 | stored |
|---|---|
| l0=0 | 3 |
| l0=2 | **0** |

`l0=2` 的 PPS 字节是 `68cb831240`，而真实 PPS 是 `68cb83cb20` —— **字节不同**，
说明本轮临时 Python PPS 构造器有 bug，该实验**无效**（INCONCLUSIVE），
不能据此证明 l0 是根因，也不能据此否定。

## 下一步（明确）

1. 修正 PPS 构造器，使其对真实值（l0=2, l1=0, qp26=-3, qs26=0, cqp=-2,
   deblock=1）产出**逐字节等于** `68cb83cb20` 的输出；在此之前任何 PPS 实验都不可信。
2. 用该构造器做 l0=0 vs l0=2 的单变量实验。
3. 若 l0 确为根因：`VASliceParameterBufferH264.num_ref_idx_l0_active_minus1`
   在 ffmpeg 路径下给的是 0，而流的 PPS 默认是 2 —— **VA-API 不提供该信息**。
   需要设计 fail-closed 策略或改用其他来源（例如从 slice 头的
   `num_ref_idx_active_override_flag` 推断）。
