# termux-accel 交接说明

> 重写于 2026-12-30 · 2026-12-31 更新 VA-API Phase 1/2/3 实测状态 · 分支 `debug/ffmpeg-syncsurface-stall`
> 旧版 HANDOFF（2026-09-30，协议 v2 刚完成时）的状态描述已全部过期，已由本文件取代。
> 完整历史与诊断过程见 `doc/TERMUX-ACCEL.md`；使用者操作手册见 `使用文档.md`。

---

## 0. 一句话状态

**解码（5 种编码，H.264/HEVC 已零配置）与编码（H.264）都已在真机跑通并实测；Phase 2 的
dma-buf / DRM PRIME 导出 MVP 已完成并实测；P0-A 已验收：真实 Chrome 158 在 Vulkan 合成
路径导入本驱动的线性 NV12 dma-buf 并正确显示（720p/1080p/10 分钟 soak 全 PASS）。
P0-C2 后半（受控开关 `TVA_MC_OUTPUT=image-reader`）已接入 acceld 解码后端并实测。
**可交付成品差距见 `doc/DELIVERABLE-GAP.md`**：最高优先是 G1（驱动无锁，ffmpeg 默认
多线程下偶发随机帧失败，约 5–17%，`-threads 1` 规避），其次是 G3（真零拷贝 C3 +
fence）、G2（Chrome GL 路径回落软解）、G4（只验证过一台高通设备）。
fence 仍为 0，MediaCodec 输出尚未把 dma-buf fd 交给驱动；`ACCEL_CAP_FENCE` 不置位。**

---

## 1. 当前已验证状态（2026-12-30 复测）

环境：vivo V2352A / 高通 SM8635 / Android 14 / Android 内核 6.1.57，
TMOE Debian 13 ARM64 PRoot 容器 + Termux 原生侧 `acceld`（`build-ndk/acceld`，
`TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec`、`TERMUX_ACCEL_VENC_BACKEND=venc.mediacodec`）。

### 1.1 离线单测与 smoke（本次亲自复跑，全部 PASS）

```sh
make -C vaapi check-vaapi
# → 8 套（pps / av1 / av1-frame / av1-stream / hevc / hevc-parse / vp8 / h264-slice）全 PASS

export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 TVA_VA_SLOT_BYTES=13000000
```

| smoke 命令 | 结果 |
|---|---|
| `tva_va_smoke testdata/h264_baseline.h264 1280 720 h264` | PASS 90/90 |
| `tva_va_smoke testdata/h264_bframes.h264 640 480 h264` | PASS 90/90 |
| `tva_va_smoke testdata/h264_portrait.h264 810 1440 h264` | PASS 90/90 |
| `tva_va_smoke testdata/h265_main.h265 1280 720 hevc` | PASS 90/90 |
| `tva_va_smoke testdata/hevc_2k.h265 2560 1440 hevc` | PASS 30/30 |
| `tva_va_smoke testdata/hevc_4k.h265 3840 2160 hevc` | PASS 30/30 |
| `tva_va_smoke testdata/av1_2k.ivf 2560 1440 av1` | PASS 30/30 |
| `tva_va_smoke samples/real_av1_4k_60f.ivf 3840 2160 av1` | PASS 60/60 |
| `tva_va_smoke testdata/vp8_640x480.ivf 640 480 vp8` | PASS 90/90 |
| `tva_va_smoke testdata/vp9_720p.ivf 1280 720 vp9` | PASS 90/90 |
| `tva_va_enc_smoke 10 1280 720` | PASS 10/10 帧、21983 B、Annex-B 起始码 |

注意：默认下行槽已改为 13,000,000（覆盖到 4K），`TVA_VA_SLOT_BYTES` 不再需要设；
`DISPLAY` 必须是实际存在 X server 的那个（本机 X0 可用）。

### 1.2 ffmpeg VA-API 解码路径（本次复跑，以 `TVA_VA_DEBUG=1` 的 `stored frame` 计数判定）

| 编码 | 环境变量 | stored 帧数 |
|---|---|---|
| H.264 720p | 仅 `TVA_VA_PS_FILE=testdata/h264_baseline.h264`（无需 `SPS_SYNTH`）；或仅 `TVA_VA_PS_L0=2` | 90 / 90 |
| H.264 720p 无 env | 无 | **90**（零配置：占位 PPS + 首个 override=0 slice 的 in-band PPS 修正） |
| H.264 High/B 帧、portrait、odd 无 env | 无 | 90 / 90 / 90（High profile 的 PPS 需写 `transform_8x8_mode_flag`/`pic_scaling_matrix_present_flag`/`second_chroma_qp_index_offset`，此前漏写导致 0 帧；已修） |
| HEVC 2K / 4K / 720p | **无 env 即可**（2026-12-31 自动合成 `tva_hevc_auto_extras`；2K/4K/720p 实测 30/30/90，720p 像素 MAD 0.0000）；`TVA_VA_PS_FILE=<.h265>` 仍可覆盖 | 30 / 30 / 90 |
| AV1 2K / 4K 真实 | 仅 `TVA_VA_PS_FILE=<对应 ivf>`（AV1 无 env 为 0） | 30 / 60 |
| VP8 / VP9 | 无 | 90 / 90 |

**2026-12-31 其它实测补充**：
- `make -C vaapi check-coverage`：无需 daemon 时 `69 PASS, 0 FAIL, 0 UNIMPL, 2 UNSUPP`
  （`ExportSurfaceHandle`/`AcquireBufferHandle` 返回 `UNSUPPORTED_MEMORY_TYPE`）；
  接支持 `ACCEL_CAP_DMABUF` 的 daemon 后 **`70 PASS, 0 FAIL, 0 UNIMPL, 1 UNSUPP`**
  （仅剩 `AcquireBufferHandle`）。非 MF 入口不再返回 `UNIMPLEMENTED`；MF 按 `va.h` 规范保留
  `UNIMPLEMENTED` 并验证通过。
- **Phase 2 dma-buf 导出 MVP（2026-12-31）**：`make -C vaapi check-export`（1300×730
  非 64 对齐高度）**28 PASS, 0 FAIL**；`TVA_VA_DMABUF=0` 时 **1 PASS, 0 FAIL**
  （返回 `UNSUPPORTED_MEMORY_TYPE`）。验证了 `/dmabuf:*` fd、`FD_CLOEXEC`、fstat 大小、
  `LockSurface` 布局一致、VPP 输出经导出 fd 独立 mmap 逐字节一致、SEPARATE/COMPOSED
  及负向错误码。dma-buf 路径下 720p `uv_off=stride*768`（不再是 `stride*720`）：
  纯解码 H.264/VP9 90 帧与软解整帧 `MAD=0.0000`；硬解→`scale_vaapi=640:360`→`hwdownload`
  90 帧 luma mean MAD 0.4535；串行 ffmpeg 矩阵 90/30/30/30/60/90/90 全符合；
  smoke 11 路解码与编码 10/10、mpv `vaapi-copy` 复跑通过。设计/实测见
  `doc/DMABUF-EXPORT-DESIGN.md`。
- 最小 VPP（`VAProfileNone`/`VAEntrypointVideoProc`、NV12 缩放/裁剪/背景填充）像素级验证通过：
  纯 VPP `scale_vaapi=640:360` 30/30 帧（MAD 0.46–0.48）；H.264 硬解→VPP→下载 90/90 帧
  （mean MAD 0.453）。纯解码下载（`hwdownload`，`-hwaccel_output_format vaapi`）H.264 与 VP9
  各 90 帧与软解 `luma MAD = 0.00` 逐像素一致。
- 新增本地 API：`Lock/UnlockSurface`、`SyncSurface2`、`SyncBuffer`、`vaCopy`、`vaPutSurface`(X11)、
  `Get/PutImage` 修正、display/subpicture/CreateBuffer2/QueryProcessingRate 明确规范码。

判定纪律：**不看 ffmpeg exit code，不看 `frame=`**——软解回落也会给 0 帧。
AV1 输入不要再强制 `-f av1`，按 `使用文档.md` §7.2 的命令直接 `-i <ivf>`。

### 1.3 Chrome 路径（2026-12-27/30/31，见 `使用文档.md` §7.3）

**P0-A 验收（2026-12-31，HEAD f90e464 + 诊断工具，Chrome 158.0.8127.36 真机）**：
`scripts/chrome-play-check.mjs` 采样 + 截图判定：

| 组 | 路径 | stored frame | Export | 结论 |
|---|---|---|---|---|
| 720p testsrc2 | Vulkan（默认） | 463 | 23 | PASS（画面正确） |
| 1080p testsrc2 | Vulkan（默认） | 455 | 22 | PASS（画面正确） |
| 720p × 610s soak | Vulkan（默认） | **18,276**（73212 RenderPicture） | 23 | PASS：无崩溃，GPU fd 174→173 稳定 |
| 720p | GL（强制） | 0 | 0 | CONDITIONAL：回落软解，位置 = `PickDecoderOutputFormat` 要 NV12→AR24 ImageProcessor 而 VPP 只广告 NV12 |

A2 描述符探针（`make -C vaapi export-dump`）：1280×720 / 1300×730 / 3840×2160 全部
导出干净 —— 单 object、modifier=0（线性）、SEPARATE(R8+GR88)/COMPOSED(NV12) 与
LockSurface 一致、fstat size 正确、FD_CLOEXEC 置位、fd target `/dmabuf:qcom,system`；
4K UV offset=8355840（stride 3840 × 对齐高度 2176）。



- `scripts/chrome-tva.sh` + `tools/drm_shim_tva.c` 已能让 Chrome 加载 tva 驱动并
  选中 `VaapiVideoDecoder`（about:gpu 列出 9 个 profile）。
- `vaQueryConfigAttributes` 已返回 `VAConfigAttribRTFormat`（Chrome 否则丢弃全部 profile）。
- **Chrome 实播已进入 VA-API 解码路径（2026-12-31）**：本地 H.264 MP4 在
  `--use-angle=vulkan --use-vulkan` + feature 集下，驱动收到 `CreateContext`、
  `CreateSurfaces2`、`RenderPicture`（265 次/10s）、`ExportSurfaceHandle`（22 个
  surface 升级 dma-buf，fd 真实可用），`stored frame` 持续增长，视频正常播放。
  两个真 bug 在过程中修掉：
  1. `h264_recover_ps()` 对 I slice（无参考列表）也要求 L0≠0 → Chrome 每个 IDR
     都被拒（`l0_default_unavailable`）；现在只对 P/B 做 fail-closed。
  2. `tva_InitContext()` 里 `calloc` 后 `link.fd == 0`（合法 fd = stdin）；从未
     `tva_va_link_open()` 的 context 在 `vaTerminate` 时会 `close(0)`，Chrome 的
     `close()` 覆盖层发现 fd 0 被其 ScopedFD 拥有 → 直接 abort GPU 进程
     （日志 `Crashing due to FD ownership violation`）。现初始化为 -1。
  3. H.264 零配置 PPS 修正（2026-12-31 晚）：之前合成出的 PPS 用 I 帧的 l0=0 当默认值，
     override=0 的 P/B slice 因此被错解；现在首个 override=0 的 P/B slice 用客户端上报的
     PPS 默认值重建 PPS 并随该 slice **in-band** 下发（`tva_va.c` EndPicture）。
     **修好后 Chrome 的“绿屏”也消失了**（截图 testsrc2 色条正确，stored frame 213–230/10s）。
  - **剩余**：(a) 默认 GL 合成路径（不带 `--use-vulkan`）不再崩，但
    `PickDecoderOutputFormat` 初始化 ImageProcessor 后解码器被销毁（回落软解），原因未查；
    (b) fence 仍为 0，真零拷贝未做；(c) `vaAcquireBufferHandle` 未实现。

### 1.4 统一状态表（2026-12-31，本表为唯一状态来源）

状态仅取：`PASS` / `CONDITIONAL` / `FAIL` / `NOT_IMPLEMENTED` / `NOT_TESTED`。

| 功能 | 状态 | 测试环境 | 测试命令 | 证据 | 限制/回退 |
|---|---|---|---|---|---|
| IPC 双环/握手/版本协商 | PASS | 真机 SM8635 | `make test-umm`、`accel-probe --simulate-v1` | HANDOFF §1.1 | ABI 冻结 |
| MediaCodec 解码 H.264/HEVC/AV1/VP8/VP9 | PASS | 真机 | `make -C vaapi smoke` + smoke 矩阵 | HANDOFF §1.1 | ByteBuffer 路径保留 |
| H.264 ffmpeg 零配置（无参数集文件/无 env） | PASS | 真机 | `ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi ...`（无 env） | stored=90（baseline/high/main/portrait/odd/B 帧）；B 帧 MAD 0.0000 | slice header 解析失败仍 fail-closed |
| HEVC ffmpeg 零配置 | PASS | 真机 | 同上（无 env） | 2K 30 / 4K 30 / 720p 90；720p MAD 0.0000 | tiles/scaling-list/RPS 表/long-term 流 fail-closed，需 `TVA_VA_PS_FILE` |
| AV1 ffmpeg | CONDITIONAL | 真机 | `TVA_VA_PS_FILE=<IVF> ffmpeg ...` | 2K 30 / 4K 60 | **必须** `TVA_VA_PS_FILE`（VA 缺 refresh_frame_flags/order hint） |
| H.264 编码 | PASS | 真机 | `tva_va_enc_smoke 30 1280 720` | 30/30、40118 B | 仅 H.264；宽高 16 对齐 |
| VPP（NV12 缩放/裁剪/填充） | PASS | 真机 | `scale_vaapi` 用例 | HANDOFF §1.2 | 仅 NV12；ARGB 输出未做 |
| `vaExportSurfaceHandle` DRM_PRIME_2 | PASS | 真机 | `make -C vaapi check-export`（28 PASS）+ `export-dump` | HANDOFF §1.3 A2 | 无 AHB daemon / `TVA_VA_DMABUF=0` → UNSUPPORTED_MEMORY_TYPE |
| **Chrome 导入 dma-buf 并播放（Vulkan 合成）** | **PASS** | 真机 Chrome 158 | `node scripts/chrome-play-check.mjs --video v.mp4 --seconds N` | 720p 463 / 1080p 455 / soak 610s 18276 帧、截图正确、无崩溃 | 需 `scripts/chrome-tva.sh`（shim + hardware-video-device-path + feature 集） |
| **Chrome 播放（GL 合成）** | **CONDITIONAL** | 真机 Chrome 158 | `... --gl` | 0 stored frame，回落软解；画面正确 | 需 VPP 支持 AR24/BGR4 输出后复测（未做） |
| `vaAcquireBufferHandle` | NOT_IMPLEMENTED | — | `check-coverage`（1 UNSUPP） | — | 按路线图 P1 |
| P0-B 帧状态机/所有权契约 | **PASS（registry 门控）** | host | `make test-umm`（state-machine + lifecycle 组） | publish/import 门控、fence slot dup/move、stale handle、churn 无泄漏 | 设计见 `doc/FRAME-SYNC-DESIGN.md`；`ACCEL_CAP_FENCE` 仍不置位 |
| fence / sync_file | NOT_IMPLEMENTED（wire 侧） | — | — | `fence` 恒 0；registry 已有 fence fd 承载（publish/take） | 等 P0-C1 fence 实测后接 wire；`ACCEL_CAP_FENCE` 不置位 |
| **MediaCodec ImageReader 原型（P0-C1）** | **PASS** | 原生侧 Bionic（run_native） | `build-ndk.sh` 后 `LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 ./build-ndk/image-reader-probe <h264> 320 <ref>` | 320 帧、22 个独立 AHB（编解码器输出轮转，非 CPU 拷贝）、dma-buf fd 6/6 真实（`/dmabuf:qcom,system`）、Y 平面与软解**逐字节一致**（stride 1280 线性）、teardown 后 fd 无泄漏（23≤49） | **发现**：QC 解码器默认输出 UBWC（AHB 格式 0x7F000789），`AImage_getPlaneData` 是压缩字节；加 `vendor.qti-vdec-ubwc=0` + `KEY_COLOR_FORMAT=19` + `AImageReader_newWithUsage(CPU_READ_OFTEN\|GPU_SAMPLED_IMAGE)` 后输出变**线性**（0x7F000784）——这是真零拷贝可行的前提 |
| **UMM 状态机/fence 承载（P0-C2 registry 部分）** | **PASS（host）** | host | `make test-umm` | publish/take_fence/state API + 门控测试全过；wire ABI 未动 | ImageReader→UMM 接线（C2 后半）见下；异步 fence 为 fd 承载层，未接 wire |
| **ImageReader→UMM 桥接（P0-C2 后半）** | **PASS（原生探针）** | 原生侧 Bionic（run_native） | `build-ndk/umm-reader-probe <h264> 320` | 320 帧全部 register→publish→import→release→（eventfd 替身 release fence）RELEASE_PENDING→recycle 走通：immediate=160 / pending=160 / recycled=160；publish 前 import 被 -EAGAIN 拒；consumer dup fd 全部为有效 dmabuf+CLOEXEC、描述符与 AHB 布局一致；结束后 live UBO=0、fd 49→17 无泄漏 | 尚未接 acceld 主后端（`backend_mediacodec.c` 未改）；无真实 GPU consumer，release fence 用 eventfd 替身、QC acquire fence=-1（内部同步） |
| **ImageReader 输出模式接入解码后端（P0-C2 后半）** | **PASS（真机，受控开关）** | 真机 SM8635 | daemon `TVA_MC_OUTPUT=image-reader ... --restart` 后跑 ffmpeg VA 解码 | H.264 baseline/B 帧/portrait 90、HEVC 2K 30、VP9 90、VP8 90、AV1(`TVA_VA_PS_FILE`) 30，全部与 ByteBuffer 基线一致；H.264 硬解 `hwdownload` 与软解**逐字节一致**（90 帧）；默认未设 env 时行为不变（`make check` / `check-vaapi` / coverage 70/0/0/1 / export 28/0 / Chrome PASS 285 帧、23 exports）；多会话 daemon fd 稳定（24→22，无 dmabuf 残留） | 仅受控开关原型：payload 仍是 CPU 拷进环槽（未接 VA surface / UMM 零拷贝，C3 待做）。三个实测坑：(1) ImageReader maxImages=4，一次 release 多个 output buffer（render=1）会**静默丢帧** → 改单进单出；(2) `AImageReader_getWindow` 返回的 window 归 reader 所有，不能 `ANativeWindow_release`（double-release SIGSEGV）；(3) VP8 输出是平面 YV12（0x32315659，pixelStride=1）按 NV12 读会越界 SIGSEGV → 按 pixelStride 分派并交织成 NV12 |
| **`accel_dmabuf` SCM_RIGHTS 泄漏修复** | **PASS（真机回归）** | 原生侧 | `build-ndk/dmabuf-leak-probe 48` | 修复前 32 次 alloc/close fd 增长 37；修复后预热 8 次后全程持平（growth-after-warm=0）。根因：`AHardwareBuffer_sendHandleToUnixSocket` 本机一次送 **2 个 fd**（cmsg_len=24），旧 `ahb_export_fd` 的 `CMSG_SPACE(sizeof(int))` 只取第 1 个，daemon 每分配一块 dma-buf surface 漏 1 个 fd | 已同步修正 `tools/image_reader_probe.c`、`tools/ahbprobe.c`、`tools/umm_reader_probe.c` 的同类提取 |
| **UMM 异步 fence（P0-B2）** | **PASS（host）** | host | `make test-umm`（async-fences 组） | acquire fence 按消费者 dup 分发、release fence → RELEASE_PENDING → recycle 回 FREE、回收守卫、无 fd 泄漏 | kernel fence signal/等待语义设备侧未测（探针记录：QC 此路不返回 acquire fence，acquire 内部同步） |
| 长时间稳定性（>10 min） | PASS（Vulkan 播放 10 min） | 真机 | soak 脚本 | GPU fd 174→173、daemon fd 稳定 | 30 min+ 长测未跑（P2） |
| **ImageReader 模式验收脚本** | **PASS** | 容器 | `sh scripts/check-vaapi-reader.sh`（daemon 带 `TVA_MC_OUTPUT=image-reader`） | 8/8 PASS（7 路编码帧数 + H.264 像素逐字节） | 像素步骤受 G1 偶发影响，重跑即过；daemon 模式需在原生侧日志确认 |
| **G1 驱动线程安全（可交付差距，未修）** | **FAIL（偶发 ~5–17%）** | 真机 | 重复 20 次 `ffmpeg -hwaccel_output_format vaapi ... -vf hwdownload` | 默认线程偶发随机帧失败：`SyncSurface: no frame arrived` 或 `Failed to read image ... invalid VABufferID`；`-threads 1`/`-threads 2` 0/45；daemon 仅发 50 唯一 seq 而驱动收到 51 次（double-peek 下行环槽）；`vaapi/tva_va.c` 无任何锁（0 处 pthread/mutex）；默认 ByteBuffer 与 reader 模式均复现 | 临时规避 `ffmpeg -threads 1`；修法方向见 `doc/DELIVERABLE-GAP.md` G1（驱动级递归互斥锁 + 并发回归） |

---

## 2. 架构与不可协商的红线

| 层 | 事实 |
|---|---|
| 容器侧驱动 | `vaapi/tva_va.c`（~3100 行）+ `tva_link.c`（唯一碰路径的文件） |
| IPC | Unix socket + `SCM_RIGHTS` 一次性握手 → memfd 双环（UP / DOWN）+ 两个 eventfd |
| 原生侧 | `src/acceld.c` + `vdec.mediacodec` / `venc.mediacodec` 后端（弱符号注册） |
| 编码路径 | 驱动侧 H.264/HEVC 编码入口；daemon 侧 `backend_mediacodec_enc.c` |

**红线（实测数字支撑，改代码前先读）**：

1. **热路径不得有带路径的 syscall**：已打开 fd 上的 `write` ≈ 0.23 µs，
   `open`/`stat` ≈ 110 µs（约 600 倍）。所有路径在建连阶段解析一次。
2. **不要把 eventfd 改成纯自旋**：跨进程唤醒 ≈ 25–35 µs 是调度器成本。
3. **环的 `seq` 语义不许改**（初值 `i`，发布 `p+1`，归还 `p+N`）；
   `seq` 是请求身份不是时间戳，慢消费者绝不能被覆写。
4. **版本协商先读固定 32 字节前缀**再按 `version` 读扩展（`--simulate-v1` 回归）。
5. **参数集路径 fail-closed**：没有真实参数集来源就 0 帧并写原因，不补零猜默认值
   （H.264 的 `num_ref_idx_l0_default_active_minus1` 曾因此让 ffmpeg 3 帧后停滞）。
6. **不编造数字**：没测过写"未测"；不把"编译通过"当"功能可用"；
   不用合成样本证明解码器正常（`samples/real_av1_4k_60f.ivf` 就是为此入库的）。

**环境事实**：daemon 必须在 **Termux 原生侧**跑——PRoot 内 MediaCodec
第一次取 buffer 会因缺 gralloc-mapper 而 SIGABRT（`libui.so: LOG_ALWAYS_FATAL`）。
原生侧启动需要 `LD_LIBRARY_PATH=/apex/com.android.i18n/lib64`。
改了 `build-ndk/acceld` 必须重启 daemon；只改驱动 `.so` 不用重启。

---

## 3. 还没做的事（按优先级）

### P0 —— Phase 2 剩余：Chrome 实播验证 / fence / 真零拷贝

> **已完成（2026-12-31）**：D1 原生侧 AHB 探测与分配（`AHardwareBuffer_allocate` +
> `lockPlanes` + `sendHandleToUnixSocket`）、D2 fd 下发 ABI（握手后会话 socket 上的
> 32 字节控制请求 + `SCM_RIGHTS`，`ACCEL_CAP_DMABUF` 能力位，hello/reply/handoff 布局
> 不变）、D3 `vaExportSurfaceHandle(DRM_PRIME_2)`（真实 dma-buf fd、SEPARATE/COMPOSED、
> 错误码）、D4 验收口径“导出 fd 独立 mmap 读回正确画面”（`check-export` 28/0）。
> 实现见 `src/accel_dmabuf.c`、`vaapi/tva_link.c`、`vaapi/tva_va.c`，
> 设计与实测见 `doc/DMABUF-EXPORT-DESIGN.md`。

> **2027-01-02 本轮新增**：见 `doc/DELIVERABLE-GAP.md`。最高优先变为 **G1 驱动线程安全**
> （ffmpeg 默认多线程偶发失败），其次 C3 真零拷贝 + fence、G2 Chrome GL 路径、
> G4 第二台设备验证。

剩余（按顺序）：

1. **Chrome 端到端播放验证**：在 Termux 原生侧重启带 AHB 的 daemon 后，用
   `scripts/chrome-tva.sh` 实播，确认 `VaapiVideoDecoder::CreateFrame()` 与 NativePixmap
   接受该线性 NV12 dma-buf（modifier=0、单 object、Y/UV 各自 offset/stride）。
   判据：about:gpu 仍选中 `VaapiVideoDecoder`，播放时驱动日志出现解码/导出、画面非绿/非黑。
2. **fence / 跨引擎同步**：当前 fence=0，依赖 `vaSyncSurface` 返回前 CPU 已把像素写入
   dma-buf 后备；若未来 MediaCodec/GPU 直接写 AHB，必须补 sync_file/显式同步。
3. **真零拷贝（独立大改）**：MediaCodec 输出仍是 ByteBuffer → daemon 写 memfd 环 →
   驱动拷入 dma-buf 后备 surface。改接 Surface/ImageReader 并让 UMM/UBO 直接持有 AHB
   fd 是后续阶段；先用实测确认 4K60 瓶颈再决定。
4. **`vaAcquireBufferHandle` / `vaReleaseBufferHandle`**：VABuffer 的 dma-buf 句柄尚未
   实现，继续按规范返回 `UNSUPPORTED_MEMORY_TYPE` / `INVALID_BUFFER`，按需补。

原有 UMM 脚手架（`tva_hw_frame_desc_t`、`accel_mk_ops_t`、`src/accel_umm.c`、
`acceld --umm-stats`、`make test-umm`）保持不变，真零拷贝阶段再与 UBO 对接。

### P1 —— 正确性与覆盖边界

| 项 | 现状 |
|---|---|
| fence | `fence` 字段恒 0 占位；当前导出依赖 CPU 同步完成，真零拷贝/GPU 直写前必须补，否则可能读到半帧 |
| 参数集/码流边界 | AV1：每 TU 恰显示一帧、不支持 hidden-only TU、一次 context 只解析一次 IVF；HEVC：tiles / SPS 级 RPS 表等合成器表达不了的流退回原始 PS 透传；VP8 的 ffmpeg 路径依赖重建帧前缀；不支持 4K 以上 |
| AV1 合成器 | `tva_av1_obu.c` / `tva_av1_frame.c` 已独立测试但未接入驱动（VA-API 不提供 `refresh_frame_flags` / `RefOrderHint` 等字段） |
| slice header parser | **已实现并接入驱动**：提供 `pps_id` 与 `override=1` 时的精确 L0/L1；`override=0` 且 VA l0=0 的 PPS 默认 L0 在 VA-API 下结构性不可得，仍 fail-closed |
| H.264/HEVC/AV1 无 env ffmpeg | H.264 默认自动恢复参数集（in-band SPS/PPS 直通）；`override=0` L0=0 未知、HEVC extras、AV1 序列字段仍按红线 fail-closed（见 `doc/VAAPI-FULL-AND-VKVIDEO-DESIGN.md` Phase 1） |
| VPP / 驱动 API 覆盖 | 最小 VPP（NV12 缩放/裁剪/背景填充）与本地 surface/copy/lock/sync/PutSurface 已实现；非 MF 入口 0 个 `UNIMPLEMENTED`；`vaExportSurfaceHandle(DRM_PRIME_2)` 已返回真实 dma-buf fd（见 P0/Phase 2）；剩余 VPP 附加滤镜、非 NV12 格式、`vaAcquireBufferHandle`、fence |

### P2 —— 性能（先测再优化）

批量归还、2MB 大页对齐、多生产者。目前只有 `scripts/bench-vaapi.sh` 的
smoke 全帧同步数字（H.264 720p ~92 fps、HEVC 2K ~46 fps、AV1 4K 真实视频 ~46 fps 等），
没有原生 vs proot 对照数据。

---

## 4. 文件地图

```
termux-accel/
├── README.md                 项目简介与当前状态
├── 使用文档.md                用户手册（最常查）
├── HANDOFF.md                本文件
├── NEXT-AGENT.md             下一轮任务书
├── include/tva.h            环 / fd 握手 / 描述符
├── include/accel.h          后端抽象 / wire ABI / 版本协商
├── src/                       daemon、后端、客户端库、探针
│   ├── acceld.c
│   ├── accel_dmabuf.c / accel_dmabuf.h  原生侧 AHardwareBuffer→dma-buf fd 分配
│   ├── backend_mediacodec.c      vdec.mediacodec
│   ├── backend_mediacodec_enc.c  venc.mediacodec
│   ├── tva.c / accel.c / probe.c / client.c
├── vaapi/                    容器侧驱动 + 参数集合成器 + 测试
│   ├── tva_va.c                 驱动主体（解码/编码/PS 处理）
│   ├── tva_link.c               传输（唯一碰路径）
│   ├── tva_h264_sps.c / tva_hevc_parse.c / tva_hevc_ps.c
│   ├── tva_av1_obu.c / tva_av1_frame.c / tva_av1_stream.c
│   ├── tva_vp8_frame.c
│   ├── tva_va_smoke.c / tva_va_enc_smoke.c / tva_va_conflict_test.c
│   ├── tva_va_coverage.c        VA-API 入口覆盖/本地 VPP 检查
│   ├── tva_va_export_test.c     dma-buf 导出设备测试 (check-export)
│   └── Makefile               all / smoke / check-vaapi / check-coverage / check-export
├── tools/                     mcprobe.c / ahbprobe.c / drm_shim_tva.c
├── scripts/                   build-ndk.sh / gen-test-streams.sh / bench-vaapi.sh /
│                               chrome-tva.sh / extract-ps.py / harness.sh /
│                               termux-accel-start.sh（配置驱动，默认零配置）/
│                               termux-accel-stop.sh / termux-accel-watchdog.sh /
│                               termux-accel-boot.sh / acceld.conf.example
├── testdata/                  gen-test-streams.sh 生成的测试码流（不入库）
├── samples/real_av1_4k_60f.ivf  真实 AV1 4K 样本（入库）
└── doc/                       TERMUX-ACCEL.md（历史）、VIDEOPIPE-DESIGN.md 等
```

---

## 5. 接手后的第一条命令

```sh
cd /home/CELEFT/dsh/qq/termux-accel
git status --short                 # 应为干净
make -C vaapi check-vaapi          # 离线 8 套
# 确认 daemon 在跑；没有则按 使用文档.md §5 在 Termux 原生侧启动
pgrep -a acceld
LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 TVA_VA_SLOT_BYTES=13000000 \
  vaapi/tva_va_smoke testdata/h264_baseline.h264 1280 720 h264 | tail -1
```

然后按 `NEXT-AGENT.md` 的 P0 顺序推进。
