# termux-accel 未解决问题清单

> 生成时间：2026-12-06 11:50 (Asia/Shanghai)
> 基线提交：`4950291`（AV1 4K 结案）
> 用途：交给外部模型分析。**本文只描述尚未解决的问题**；已解决的部分见
> `doc/REVIEW-2026-12-06.md` 与 `doc/AV1-4K-ISSUE.md`。

---

## 0. 当前已经确认可用的部分（不要重复排查）

同一 daemon、同一构建，设备实测，帧数 `stored == synced == VCL 单元数`：

| 编码 | 分辨率 | 帧数 |
|---|---|---|
| H.264 | 1280×720 / 810×1440 / 1282×722 | 各 90/90 |
| HEVC | 2560×1440 / 3840×2160 | 各 30/30 |
| AV1 | 2560×1440 / 3840×2160 | 各 30/30 |

链路：`VA-API 客户端 → tva_drv_video.so → Unix socket + memfd 双环 → acceld（Termux 原生）→ MediaCodec（NDK ByteBuffer 模式）`。

环境：vivo V2352A / SM8635 / Android 14 / 内核 6.1.57-android14 / TMOE Debian PRoot /
NDK r30 API 36 / libva 1.23 / `untrusted_app_25` / `/dev/dri` 存在但 EACCES（一律走 X11）。

---

## 问题 1（P0）：ffmpeg 端到端跑不通 —— SPS/PPS 到不了 MediaCodec

### 1.1 现象

```
[VAAPI] Opened VA display via X11 display :0.
[VAAPI] libva: Trying to open .../vaapi/tva_drv_video.so
[VAAPI] libva: Found init function __vaDriverInit_1_23
[VAAPI] VAAPI driver: termux-accel VAAPI bridge (MediaCodec).
[h264 @ ...] Failed setup for format vaapi: hwaccel initialisation returned error.

ffmpeg: 0 frames decoded   （exit 251）
```

命令（注意：`-hwaccel vaapi` 默认只找 DRM 节点，**必须**显式指定 X11 设备）：

```sh
TVA_VA_SPPS_SYNTH=1 TVA_VA_DEBUG=1 \
LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f h264 -i testdata/h264_baseline.h264 -an -f null -
```

（上例中 `TVA_VA_SPPS_SYNTH` 为笔误，正确变量名是 `TVA_VA_SPS_SYNTH`。）

### 1.2 根因链条（两段，均已定位）

**第一段：ffmpeg 不转发参数集。** `vaRenderPicture` 实际收到：

```
buf[0] type=0  (VAPictureParameterBufferH264) size=672
buf[1] type=1  (VAIQMatrixBuffer)
buf[0] type=4  (VASliceParameterBuffer)
buf[1] type=5  (VASliceData) size=26999  first=65 88 84 27   ← 裸 IDR slice
```

`0x65` 是 H.264 IDR 的 NAL 头，**前面没有起始码，也没有 SPS/PPS**。
源文件里是有的 —— ffmpeg 解析后只把 slice 交给驱动。

**第二段（当前真正卡住的地方）：参数集下发顺序错了。**

`vaapi/tva_va.c` 当前的行序是：

```
1640:  if (!c->ps_sent && c->have_pic && getenv("TVA_VA_SPS_SYNTH")) {  ← 先发 SPS/PPS
1679:      if (!c->dec_cfg_sent) { dec_submit_cfg(d, c); }              ← 后发 DECCFG
1688:  if (submit_picture(d, c) < 0)                                     ← 最后发 slice
```

而 daemon 侧处理 `ACCEL_KIND_DECCFG` 时会 **stop + delete + 重建 codec**，重建会执行
`c->csd_len = 0; c->csd_submitted = 0;` —— 把刚收到的 SPS/PPS **清空**。于是 slice 到达时
解码器没有任何参数集，MediaCodec 不出帧、不报错。

日志顺序直接印证：

```
[tva-va] synthesised SPS/PPS (21 bytes, split at 13)
[tva-va] declared to daemon: codec=0 1280x720 profile=13
[tva-va] EndPicture: 26999 bitstream bytes, first=65888427
[tva-va] SyncSurface(1): no frame arrived
```

**修法**：把 1640 那段 `if (!c->ps_sent …)` 整块移到 DECCFG 调用之后、`submit_picture` 之前。

### 1.3 已被证明正确的部分（不要重做）

SPS/PPS 生成器 `vaapi/tva_h264_sps.c`（225 行：bit writer + Exp-Golomb + 防竞争字节）
**语法是对的**，判定方式可重复：

```sh
/tmp/sps2 > /tmp/synth_ps.bin                 # 用匹配的参数生成
cat /tmp/synth_ps.bin /tmp/slice.h264 > /tmp/try.h264
ffmpeg -f h264 -i /tmp/try.h264 -f null -     # 软解
# → Stream #0:0: Video: yuv420p(progressive), 1280x720 ; frame=1
```

生成的字节与真实 SPS 几乎一致：

```
合成: 00 00 00 01 67 42 00 28 d9 00 50 05 b9 00 00 00 01 68 ce 3c 80
真实:            67 42 c0 1f d9 00 50 05 bb 01 10 …
```

**注意一个曾经导致误判的坑**：把纯 SPS/PPS 文件喂 `ffprobe` 会得到 `width=0 height=0`，
那是「文件里没有 picture」的必然结果（`missing picture in access unit`），
**不能据此判定生成器错误**。验证 SPS 必须带一个真实 slice。

### 1.4 已知但不确认的点

- `vaExportSurfaceHandle` 当前返回 `VA_STATUS_ERROR_UNIMPLEMENTED`（`tva_va.c:1772/1778/1786`）。
  `-hwaccel_output_format vaapi` 是否会需要它（DRM PRIME 导出）**未验证**。若需要，
  则必须补一个基于 `vaDeriveImage` 的降级路径，或改用 `hwdownload`。
- `vaSyncSurface` 的超时预算是 2s + 8s。ffmpeg 侧报 `Failed to sync surface 0x1: 1`，
  说明它等到了超时；参数集修好后这个超时是否还该保留，未评估。
- 驱动的 `TVA_VA_SPS_SYNTH` 开关默认关闭。修顺序时若直接打开，会影响所有 H.264 解码路径
  （当前 H.264 走的是「源文件自带 SPS/PPS」的路径，合成器不该介入）。

### 1.5 验收标准

1. `ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va -f h264 -i testdata/h264_baseline.h264 -f null -`
   的 `TVA_VA_DEBUG=1` 日志里出现 `stored frame` 计数 > 0；
   **不能用 exit code 或 `frame=` 判定**（软解回落也会给 `frame=90` 且 exit 0）。
2. `vainfo` 与解码路径不回退：现有七项矩阵仍全绿。
3. `-vf hwdownload,format=nv12` 一并能跑。

---

## 问题 2（P1）：VA-API 能力公布是硬编码，不是真实查询

`vaapi/tva_va.c` 的 `k_prof_entries[]` 是写死的 11 个入口点（7 VLD + 4 EncSlice）。
真实 MediaCodec 能力从未查询过（`AMediaCodecList` 不在该 NDK 头的导出符号里，
`AMediaCodec_createDecoderByType` 可用但只能判存在，不能取最大分辨率/对齐）。

文档要求「只公布已实现并实测支持的 Profile/Entrypoint」。当前状态是「公布了，但部分未实测」
（EncSlice 的四个入口点从未产出过码流，见问题 3）。

**验收**：公布的集合 == 实测通过的集合；未实测的必须从公布列表移除或标注。

---

## 问题 3（P1）：编码后端从未在真机产出过码流

`src/backend_mediacodec_enc.c`（471 行）已注册为 `venc.mediacodec`，
`--list-backends` 可见，协议级验证过（7 units 与 daemon 精确配对）。
但**从未产出过一个字节的码流**：只在 null 后端下验证过管道。

`vaapi/tva_va_enc_smoke` 可以做验收，但需要 `TERMUX_ACCEL_VENC_BACKEND=venc.mediacodec`。

**已知风险点**：`AMEDIAFORMAT_KEY_PROFILE` 的映射值、`"prepend-sps-pps-to-idr-frames"`
字面串、`AMEDIACODEC_CONFIGURE_FLAG_ENCODE` 下的 color-format 21 是否被接受，全部未经真机确认。

---

## 问题 4（P2）：VP8 / VP9 从未端到端测过

驱动公布了 `VAProfileVP8Version0_3` 与 `VAProfileVP9Profile0` 的 VLD 入口点，
但测试工具 `vaapi/tva_va_smoke.c` 只接受 `h264|hevc|av1` 三个参数，
`testdata/vp9_720p.ivf` 存在却从未被跑过。

AV1 那次修复（A3：非 NAL 编码器整包提交）同时覆盖 VP8/VP9，
所以它们**很可能**已经能工作，但没有证据。

**验收**：smoke 支持 `vp8|vp9`，`testdata/vp9_720p.ivf` 跑出非零帧。

---

## 问题 5（P2）：`sniff_codec()` 无法识别 AV1 / VP8 / VP9

`src/backend_mediacodec.c` 的 `sniff_codec()` 只能从 Annex-B 起始码读 NAL 头，
因此只能识别 H.264 与 HEVC。若客户端发 `ACCEL_CODEC_UNKNOWN` 并推 AV1，
sniff 返回 -1，解码器会停在默认的 H.264。

当前不是故障（驱动总会先发显式 DECCFG），但这是一个**协议层的静默错误路径**。

**验收**：要么让 sniff 能识别 AV1 OBU 头（`0x12/0x1a` 等）与 VP8/VP9 关键帧头，
要么在 `ACCEL_CODEC_UNKNOWN` + 非 NAL 数据时明确拒绝并回一个错误状态。

---

## 问题 6（P2）：每会话多一次无用的 codec 创建

`mc_context_create()` 仍以猜测的 H.264 / 1920×1080 配置一次 decoder，
随后 DECCFG 到达再 stop/delete 重建。每次会话多一次
create/configure/start/stop/delete 的完整生命周期。

曾经尝试「完全不猜、首次使用时才配置」（提交 `8f3076b`），**导致四种格式全部零帧并已 revert**
（`aac1c05`）。原因是删掉 `mc_context_create` 的配置后，「首次使用时建 codec」的路径没有被走到 ——
不是思路错，是实现错。

**若要重做**：必须先在 `mc_context_create`、DECCFG 分支、以及首个数据单元三处
各加一条无条件日志，确认路径被走到，再改逻辑。

---

## 问题 7（P2）：dma-buf / DRM PRIME / fence 全缺，且无任何性能数据

- `vaAcquireBufferHandle` / `vaReleaseBufferHandle` / `vaExportSurfaceHandle` 返回 UNIMPLEMENTED。
  原因：`/dev/dma_heap/*` 的写打开在 `untrusted_app_25` 域下被 SELinux 拒绝（实测 9 个 heap 全部拒绝）。
- 帧传输是 **memcpy 到 memfd**，每帧一次拷贝。
- `accel_frame_hdr.fence` 恒为 0。
- 没有任何 FPS / 延迟 / CPU / 内存数据。

文档明确说当前阶段不以零拷贝为验收条件，所以这不算缺陷；但**性能数据缺失**是。

**验收**：给出 720p/2K/4K 的解码 FPS、每帧端到端延迟、daemon CPU、RSS、丢帧数。

---

## 问题 8（P3）：harness 的 `real decode` 检查仍为 SKIP

`scripts/harness.sh` 的 `real decode` 依赖 `accel-client --file`，而该参数从未实现。
它检查的是「容器侧参考客户端」这条路径，与 VA-API 路径是两条独立的入口。

**验收**：`accel-client --file <stream> --codec <c>` 实现，harness 该项不再 SKIP。

---

## 附：一份可复现的操作流程（供分析者理解上下文）

```sh
# ① Termux 原生侧起 daemon（必须在原生侧：PRoot 内 MediaCodec 首次取 buffer 会撞 gralloc）
pkill -f build-ndk/acceld; sleep 1
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec \
  <rootfs>/home/CELEFT/dsh/qq/termux-accel/build-ndk/acceld -v -t \
  > /data/data/com.termux/files/usr/tmp/acceld.log 2>&1 &

# ② 容器内跑验收
cd /home/CELEFT/dsh/qq/termux-accel
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
export TVA_VA_SLOT_BYTES=13000000 TVA_VA_UP_SLOT_BYTES=8388608
vaapi/tva_va_smoke testdata/av1_4k.ivf 3840 2160 av1
```

关键调试开关：

| 变量 | 作用 |
|---|---|
| `TVA_VA_DEBUG=1` | 驱动侧 trace（含 geometry、stored frame） |
| `TVA_MC_TRACE=1` | daemon 侧每次入队与空 poll |
| `TVA_VA_SPS_SYNTH=1` | 打开 SPS/PPS 合成（默认关） |
| `TVA_VA_SLOT_BYTES` | 下行槽大小，4K 需 ≥ 12,441,600 |

daemon 日志里的 `[mc] configure#N caller=...` 是判断「是否发生了多余重建」的唯一可靠依据。
