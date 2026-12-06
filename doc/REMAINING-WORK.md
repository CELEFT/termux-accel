# termux-accel 未完成、欠缺与待修改项汇总

> 生成：2026-12-06 12:50 (Asia/Shanghai)
> 基线：分支 `debug/ffmpeg-syncsurface-stall`，HEAD `94910a9`
> 用途：交给外部模型分析。文档只描述**尚未完成**的部分。

---

## A. 已完成并实测通过（不要重做，也不要质疑）

链路：`VA-API 客户端 → tva_drv_video.so → Unix socket + memfd 双环 → acceld（Termux 原生）→ MediaCodec（NDK ByteBuffer 模式）`

**smoke 测试路径**（码流自带参数集，驱动按 NAL 拆分提交）全部实测通过，
帧数 `stored == synced == VCL 单元数`：

| 编码 | 分辨率 | 帧数 |
|---|---|---|
| H.264 | 1280×720 / 810×1440 / 1282×722 | 各 90/90 |
| HEVC | 2560×1440 / 3840×2160 | 各 30/30 |
| AV1 | 2560×1440 / 3840×2160 | 各 30/30 |

**已成型的组件**：

- `vaapi/tva_va.c`：完整 `VADriverVTable`（33 个真实实现 + 生成的空桩），`vaCreateSurfaces2`、`vaDeriveImage`、`vaMapBuffer2`、`vaSyncSurface` 均可用。
- `vaapi/tva_h264_sps.c`：H.264 SPS/PPS 合成器（bit writer + Exp-Golomb + 防竞争字节），**已验证正确**：用其输出拼真实 IDR slice，软件 ffmpeg 能解出 1280×720。
- `src/backend_mediacodec.c`：`vdec.mediacodec` 解码后端，seq 当 PTS 往返，帧-面精确配对。
- `vaapi/tva_va_smoke.c`：解码验收工具（h264/hevc/av1）。
- `src/backend_mediacodec_enc.c`：`venc.mediacodec` 编码后端（**从未产出过码流**，见 C2）。

---

## B. 阻塞性问题（P0）

### B1. ffmpeg 的 VA-API 解码路径：H.264 只解出 3 帧后停滞

**现象**（实测，单次复现，可重复）

```text
[tva-va] declared to daemon: codec=0 1280x720 profile=13
[tva-va] synthesised SPS+PPS (21 bytes) after DECCFG
[tva-va] stored frame seq=3 -> surface 1 (1382400 bytes)
[tva-va] stored frame seq=4 -> surface 2
[tva-va] stored frame seq=5 -> surface 3
[tva-va] SyncSurface(4): no frame arrived
ffmpeg exit 251
```

daemon 侧计数：

```text
入队 12 (seq 3..14) · dequeueOutputBuffer 219 次
TRY_AGAIN_LATER 214 次 · 真实 VIDEO 输出 3 帧 · results 5 (2 FORMAT + 3 VIDEO)
```

**已排除（均有实测证据，勿重复排查）**

| 假设 | 排除依据 |
|---|---|
| `pump_drain` 被 `pump_uplink` 饿死 | `src/acceld.c` 服务循环中 `pump_drain` 是**无条件**调用 |
| 合成 SPS 字段与真实 SPS 不符 | 实测 `poc_type=2 log2fn=0 nref=3 w_mbs=79 h_mbs=44`，与真实 SPS 逐项一致（`log2poc=12` 是 `poc_type=2` 下语法中不存在的字段，builder 已正确跳过） |
| 参数集内容有误 | 同一套合成参数集 + 12 个真实 slice，**软件 ffmpeg 解出 12 帧** |
| seq 映射错乱 | 入队 seq 3–14、出帧 seq 3/4/5、stored 与 daemon 输出一一对应，零未匹配 |
| downlink 丢失 | daemon results 5 == 驱动收到 5 |
| 输入未到达 | 12 个 seq 全部 `queued`，`cap=8847360` 远大于输入长度 |

**结论**：分类 **B**（输入已提交，MediaCodec 停止输出）。且已收敛为
「参数集内容够用，失败在**递交方式**」。

**待验证的主假设 H1**：合成的 SPS/PPS 作为**独立上行单元**递交并被后端累积进 CSD，
与首个 IDR slice 不在同一个 access unit。部分高通解码器只在
「参数集 + 首个 IDR 同属一个 access unit」时进入正常解码状态，否则解出最初几帧后静默停止。

**建议的最小改动**：`vaapi/tva_va.c` 的 `tva_EndPicture()` 合成参数集分支 ——
首个 picture 时，把 SPS/PPS 与当前 slice 拼成**一个**上行单元提交。
不触碰 backend、不触碰 IPC、仅 `TVA_VA_SPS_SYNTH=1` 路径生效。

**次假设 H2**：`mc_submit_csd()` 在 codec 已 start 后的提交方式不被该解码器接受
（需确认是否使用 `AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG`，以及是否在 start 之前提交）。

**验收标准**：`TVA_VA_DEBUG=1` 日志中 `stored frame` ≥ 90，且 `ffmpeg` 解出 90 帧。
**不得**以 exit code 或 `frame=90` 单独判定（软解回落也给这两个值）。

### B2. ffmpeg 路径对所有非 H.264 编码完全不可用（参数集根本没转发）

**现象**（实测）

HEVC 2560×1440：

```text
[tva-va] declared to daemon: codec=1 2560x1440 profile=17
[tva-va] EndPicture: 67461 bitstream bytes, first=2801af08
[tva-va] SyncSurface(1): no frame arrived
daemon: 入队 3 · 真实出帧 0 · session end: 0 results (0 B)
```

`0x28 >> 1 & 0x3f = 20` = `IDR_N_LP`，`0x02 >> 1 = 1` = `TRAIL_R`。
**首批就是 VCL NAL，前面没有 VPS(32)/SPS(33)/PPS(34)。**

**根因**：ffmpeg 的 VA-API 解码路径**不转发任何参数集**；本项目的合成器只实现了 H.264，
因此 HEVC/AV1/VP8/VP9 拿到的是无参数集的裸 slice。MediaCodec 连 FORMAT 帧都不吐。

**对照关系（重要）**

| 编码 | 参数集 | MediaCodec 输出 |
|---|---|---|
| H.264 | 有（合成） | 3 帧后停滞 |
| HEVC | 完全没有 | 0 帧，连格式帧都没有 |

**待完成**：为 HEVC（VPS+SPS+PPS）、AV1（sequence header OBU）、VP8/VP9（keyframe header）
实现参数集合成，**或**找到让 ffmpeg 转发参数集的途径。

`VAPictureParameterBufferHEVC` 内嵌了 SPS/PPS 等价字段，技术上可行；
AV1 可从 `VADecPictureParameterBufferAV1` 重建 sequence header。

**验收标准**：各编码在 ffmpeg 路径下 `stored frame` > 0，且与 B1 修复后一致达到满帧。

> **顺序建议**：先验证 B1 的 H1（H.264 就能从 3 帧变 90 帧），再按同一模式扩 B2。
> 否则 B2 做完大概率也是「3 帧后停」，等于在未验证的假设上叠加工作量。

---

## C. 欠缺的功能（P1）

### C1. VA-API 能力公布是硬编码，未与实测对齐

 的静态表 `k_prof_entries[]` 公布 **8 个 VLD + 4 个 EncSlice**：

```
VLD : H264 ConstrainedBaseline / H264 Main / H264 High
      HEVC Main / HEVC Main10
      VP8 Version0_3 / VP9 Profile0
      AV1 Profile0
EncSlice: H264 ConstrainedBaseline / H264 Main / H264 High / HEVC Main
```

实测支撑情况：

| profile | 实测状态 |
|---|---|
| H264 ConstrBaseline / Main / High | ✅ smoke 通过（ConstrainedBaseline 实际用的就是这个流） |
| HEVC Main | ✅ smoke 通过 |
| **HEVC Main10** | ❌ **从未测过 10-bit 码流** |
| **VP8 / VP9** | ❌ 从未测过（见 C3） |
| **AV1 Profile0** | ✅ 2K/4K smoke 通过 |
| **EncSlice ×4** | ❌ 从未产出过码流（见 C2） |

**需要修改**：对外公布集合必须等于实测通过集合。未验证的先移除或显式标注。
`vaQueryConfigProfiles` / `vaQueryConfigEntrypoints` / `vaGetConfigAttributes` / `vaCreateConfig` 的
一致性与拒绝路径也需要一并梳理。

### C2. 编码后端从未在真机产出码流

`src/backend_mediacodec_enc.c`（471 行）已注册为 `venc.mediacodec`，
`--list-backends` 可见，协议级验证过（7 units 与 daemon 精确配对），
**但从未产出过一个字节的码流**。`vaapi/tva_va_enc_smoke` 已存在但从未在真机上跑通。

已知风险点（全部未经真机确认）：

- `AMEDIAFORMAT_KEY_PROFILE` 的映射值是否被该设备接受
- 字面键 `"prepend-sps-pps-to-idr-frames"`
- `AMEDIACODEC_CONFIGURE_FLAG_ENCODE` 下 NV12（color-format 21）输入颜色格式是否被接受
- 编码器实际选择（硬编 vs 软编）
- PTS 单调性与 EOS 处理

**验收标准**：产出 ≥ 30 帧、文件非空、能被独立 ffmpeg 解码回原始分辨率。

### C3. VP8 / VP9 从未端到端测过

- `vaapi/tva_va_smoke.c` 只接受 `h264|hevc|av1` 三个参数（第 106–107 行）。
- 仓库已有 `testdata/vp9_720p.ivf`，从未跑过。
- AV1 修复时引入的「非 NAL 编码整包提交」路径同样覆盖 VP8/VP9，所以**可能已经能用，但没有证据**。

**需要修改**：smoke 支持 `vp8|vp9`，按 IVF 拆帧（文件头 32 B 后每帧 12 B 头 + payload），
不得把 IVF 文件头直接送进 MediaCodec，不得给 VP8/VP9 payload 加 Annex-B 起始码。

### C4. `sniff_codec()` 无法识别 AV1/VP8/VP9

`src/backend_mediacodec.c` 的 `sniff_codec()` 只能从 Annex-B 起始码读 NAL 头，
因此只能识别 H.264 与 HEVC。客户端若发 `ACCEL_CODEC_UNKNOWN` 并推 AV1，
sniff 返回 -1，解码器停在默认的 H.264。

当前不是故障（驱动总是先发显式 DECCFG，且已修复为「显式声明优先于 sniff」），
但这是**协议层的静默错误路径**。

**需要修改**：要么能识别 AV1 OBU 头与 VP8/VP9 关键帧头，要么在
`ACCEL_CODEC_UNKNOWN` + 非 NAL 数据时明确拒绝并返回错误。

### C5. `accel-client --file` 未实现，harness 的 real decode 仍 SKIP

`scripts/harness.sh` 中 real decode 依赖 `accel-client --file`，该参数从未实现。
这是一条**与 VA-API 路径完全独立的入口**（内置参考客户端），当前为空。

**验收标准**：能读文件、按编码拆分（H.264/HEVC 按 Annex-B、IVF 按帧）、发 DECCFG、
带 PTS、发 EOS、处理 ACCEPTED/PRODUCED 与背压、统计输出帧数；harness 该项不再 SKIP。

---

## D. 需要修改的既有设计（P2）

### D1. 每个会话多一次无用的 decoder 创建

`mc_context_create()` 先以猜测的 H.264 / 1920×1080 配置一次 decoder，
随后 DECCFG 到达再 stop/delete 重建。日志可见：

```text
[mc] configure#1 caller=context_create codec=0 mime=video/avc 1920x1080 declared=0x0
[mc] configure#2 caller=deccfg         codec=4 mime=video/av01 3840x2160 declared=3840x2160
```

**历史教训**：曾尝试「完全不猜、首次使用时才配置」（提交 `8f3076b`），
**导致四种格式全部零帧并已 revert**（`aac1c05`）。原因是删掉 `mc_context_create` 的配置后，
「首次使用时建 codec」的路径没有被走到 —— **不是思路错，是实现错**。

**若要重做**：必须先在 `mc_context_create`、DECCFG 分支、首个数据单元三处
各加一条无条件日志，确认路径被走到，再改逻辑。

### D2. 多 context 交错会互相冲掉 CSD

daemon 会话按**驱动实例**建立，而 `dec_cfg_sent` / `ps_sent` 按 **context**。
两个 context 交替使用时会各自触发 DECCFG 重建，后者的重建清掉前者的 CSD。
单 context（ffmpeg 的实际用法）不受影响。

### D3. 同一 context 内第二次 EOS 不会重发

`eos_sent` 置位后不再清零，第二次 flush 不会发送。EOS 后重开解码的场景未覆盖。

### D4. 链路不重连

`vaapi/tva_va.c` 的 `link_of()` 用 `link_tried` 只打开一次。
daemon 因 `IDLE_END_MS`(30 s) 结束会话后，驱动侧 `d->link.ch` 仍非 NULL，
后续提交全部失败且无法恢复。

### D5. dma-buf / DRM PRIME / fence 全部缺失

- `vaAcquireBufferHandle` / `vaReleaseBufferHandle` / `vaExportSurfaceHandle` 返回
  `VA_STATUS_ERROR_UNIMPLEMENTED`（`tva_va.c` 第 1788 / 1794 / 1802 行）。
- 原因：`/dev/dma_heap/*` 的写打开在 `untrusted_app_25` 域下被 SELinux 拒绝（实测 9 个 heap 全部拒绝）。
- 帧传输是 **memcpy 到 memfd**，每帧一次拷贝。
- `accel_frame_hdr.fence` 恒为 0。

**待确认**：ffmpeg 的 `-hwaccel_output_format vaapi` + `hwdownload` 是否需要
`vaExportSurfaceHandle`。当前 hwdownload 测试因 B1 未通过，**该依赖关系尚未验证**。

### D6. 完全没有性能数据

无一帧 FPS / 延迟 / CPU / RSS / 丢帧数据。文档要求至少 720p / 2K / 4K 各三次，
取 min / median / max。

---

## E. 复现环境与命令

**必须在 Termux 原生侧运行的 daemon**（PRoot 内 MediaCodec 首次取 buffer 会撞
gralloc-mapper 并 SIGABRT 134）：

```sh
pkill -f build-ndk/acceld; sleep 1
TVA_MC_TRACE=1 TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec \
  <rootfs>/home/CELEFT/dsh/qq/termux-accel/build-ndk/acceld -v -t \
  > /data/data/com.termux/files/usr/tmp/acceld.log 2>&1 &
```

**容器侧**（libva / ffmpeg / 驱动都在这里）：

```sh
cd /home/CELEFT/dsh/qq/termux-accel
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
export TVA_VA_SLOT_BYTES=13000000 TVA_VA_UP_SLOT_BYTES=8388608

# FFmpeg（必须显式走 X11 设备，-hwaccel vaapi 默认只找 DRM）
TVA_VA_SPS_SYNTH=1 TVA_VA_DEBUG=1 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f h264 -i testdata/h264_baseline.h264 -an -f null -

# smoke（自变量：码流 宽 高 编码）
vaapi/tva_va_smoke testdata/av1_4k.ivf 3840 2160 av1
```

**调试开关**

| 变量 | 作用 | 默认 |
|---|---|---|
| `TVA_VA_DEBUG=1` | 驱动侧 trace（geometry、stored frame、sps inputs） | 关 |
| `TVA_MC_TRACE=1` | daemon 侧每次入队与每次 dequeueOutputBuffer | 关 |
| `TVA_VA_SPS_SYNTH=1` | 打开 H.264 SPS/PPS 合成 | **关** |
| `TVA_VA_SLOT_BYTES` | 下行槽，4K 需 ≥ 12,441,600 | 默认值 |
| `DMD_NO_LOW_LATENCY` / `DMD_NO_PICTURE_ORDER` | 关闭两个高通私有键 | 不设 |

**环境**：vivo V2352A / SM8635 / Android 14 / 内核 6.1.57-android14 /
TMOE Debian PRoot / NDK r30 (30.0.16248370) API 36 / libva 1.23 / `untrusted_app_25`。

---

## F. 硬约束（不要违反）

1. **不得伪造能力**：`vaQueryConfigProfiles` 公布的集合必须等于实测通过的集合。
2. **不得以 exit code / `frame=N` 判定成功**：必须看 `stored frame` 或 daemon 的
   `results` 中 VIDEO 的条数，并确认像素非零。
3. **不得修改 IPC wire ABI**（`include/accel.h`）而不先评估协议版本与双端同步升级。
4. **不得把 Null backend 的结果当作真机结果。**
5. **不得用延长超时掩盖停滞**（`vaSyncSurface` 当前预算 2 s + 8 s）。
6. **未实测的项必须标 NOT RUN / SKIP，不得写成 PASS。**
7. PRoot 内的失败不得直接当作原生侧结论（vendor/gralloc 依赖差异）。
