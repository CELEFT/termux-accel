# 任务书：termux-accel 剩余工作

> 重写于 2026-12-30 · 2026-12-31 同步参数集、API 覆盖与 Phase 2 dma-buf 导出进度 · 分支 `debug/ffmpeg-syncsurface-stall`
> 上一版（2026-09-30）的任务 P0「让真实解码跑通」与 P0.6 编码、P1/P2 中的
> 大部分已经完成并真机验证。本文件只保留**当前仍然成立**的约束和剩余任务。
> 现状与已完成项见 `HANDOFF.md`，操作命令见 `使用文档.md`。

---

## §0 接手时请原样采信的事实（2026-12-30 复测）

环境：vivo V2352A / 高通 SM8635 / Android 14 / Android 内核 6.1.57 / TMOE Debian 13
ARM64 PRoot + Termux 原生侧 daemon。

| 层 | 状态 |
|---|---|
| IPC（双环、fd 握手、eventfd）、版本协商（含 v1 短包） | ✅ 已验证 |
| 守护进程（单实例、优雅退出、降级、后端选择） | ✅ 已验证 |
| `vdec.mediacodec` 解码后端 | ✅ 真机实测：H.264/HEVC/AV1/VP8/VP9 全通过 |
| `venc.mediacodec` 编码后端 + 驱动编码入口 | ✅ 真机实测：H.264 720p 30/30 |
| 参数集合成/解析器与离线单测（`check-vaapi` 8 套） | ✅ 全部 PASS |
| VA-API 非 MF 入口覆盖（`check-coverage`） | ✅ 有 daemon `70 PASS, 0 FAIL, 0 UNIMPL, 1 UNSUPP`；无 daemon `69 PASS, 0 FAIL, 0 UNIMPL, 2 UNSUPP`（MF 按规范返回 UNIMPLEMENTED） |
| 最小 VPP（`scale_vaapi` NV12 缩放）与本地 surface/copy/lock/PutSurface | ✅ 已实现并做像素级验证 |
| Chrome 加载驱动并选中 `VaapiVideoDecoder` | ✅ 已通（`scripts/chrome-tva.sh`，默认 Vulkan 合成） |
| **Chrome 端到端播放（P0-A，2026-12-31）** | ✅ **PASS**：Vulkan 合成路径真实导入线性 NV12 dma-buf 并显示正确画面。720p 463 帧 / 1080p 455 帧 `stored frame`、各 22–23 次 `ExportSurfaceHandle`、10 分钟 soak 无崩溃无 fd 泄漏；诊断工具 `scripts/chrome-play-check.mjs`、`vaapi/tva_export_dump`。GL 合成路径 CONDITIONAL：Chrome 要求 NV12→AR24 ImageProcessor 而 tva VPP 只广告 NV12，回落软解（判定脚本 `--gl` 可复现） |
| `vaExportSurfaceHandle` / dma-buf 导出 | ✅ **Phase 2 MVP 已实现并实测**：真实 dma-buf fd、SEPARATE/COMPOSED、`check-export` 28 PASS/0 FAIL；无 daemon 或 `TVA_VA_DMABUF=0` 时仍返回 `UNSUPPORTED_MEMORY_TYPE` |
| `vaAcquireBufferHandle` | ❌ 未实现（返回 `UNSUPPORTED_MEMORY_TYPE`） |
| fence | ❌ 恒 0 占位（当前 CPU 同步完成；真零拷贝前必须补） |

**第一条命令（别改代码，先重跑基线）：**

```sh
cd /home/CELEFT/dsh/qq/termux-accel
make -C vaapi check-vaapi
LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 TVA_VA_SLOT_BYTES=13000000 \
  vaapi/tva_va_smoke samples/real_av1_4k_60f.ivf 3840 2160 av1 | tail -1
# 期望：result PASS (60/60 pictures synced, ...)
```

`DISPLAY` 用本机实际可用的那个（本机 `X0`）；`TVA_VA_SLOT_BYTES=13000000`
是 2K/4K 必需。daemon 不在跑时按 `使用文档.md` §5 在 Termux 原生侧启动。

---

## §1 不可协商的约束（实测数字，别用推理覆盖）

1. **容器侧热路径不得有任何带路径的 syscall。**
   实测：已打开 fd 上的 `write` ≈ 0.23 µs；`open`/`stat` ≈ 110 µs（约 600 倍）。
   4K60 预算 16.7 ms/帧 → 每帧 150 次路径调用就吃光全部预算。
   所有路径在建连阶段解析一次，之后只用 fd 和共享内存。
2. **不要为省一次 eventfd 改成纯自旋。** eventfd ≈ 0.43 µs；
   跨进程唤醒 ≈ 25–35 µs 是调度器成本，自旋省不掉。
3. **环的 `seq` 语义不许改。** `slot[i].seq` 初值 `i`；生产者发布 `seq = p+1`；
   消费者归还 `seq = p+N`。改错会静默丢帧或覆写。
4. **`seq` 是请求身份，不是时间戳。** 提交和结果用同一个 `seq` 配对，
   不能靠到达顺序（解码器重排、NPU 乱序完成）。
5. **版本协商必须真做。** 先读固定 32 字节前缀、据 `version` 再读扩展。
   扩展必须紧跟前缀（`include/accel.h` 的 `_Static_assert` 钉住）。
6. **慢消费者永远不能被覆写。**
7. **参数集 fail-closed。** 没有真实来源就 0 帧并打印原因，不补零猜默认值。
8. **交接纪律**：不编造数字；不把"编译通过"当"功能可用"；不用合成样本证明解码器；
   与旧文档冲突时以实测为准并指出旧文档错在哪；改热路径前先测。

`build-ndk/` 与 `build/` 是 gitignore 的构建产物；`build-ndk/acceld` 改后必须重启
daemon 才生效，驱动 `.so` 不用。

---

## §2 任务顺序

### P0.0（最高优先，2027-01-02 新发现）驱动线程安全

- **现象**：`ffmpeg` 默认多线程（解码线程 + `hwdownload` filter 线程共用同一 VADisplay）
  跑 90 帧 `-vf hwdownload,format=nv12` 解码，约 5–17% 的运行随机帧失败：
  `SyncSurface(N): no frame arrived`（伴随 `frame seq=X has no surface`，同一 seq 被
  处理两次 → `drain_once` double-peek 同一个下行环槽）或
  `Failed to read image from surface ... invalid VABufferID`（`vaGetImage` 的 image buffer
  槽被并发占用）。默认 ByteBuffer 与 reader 模式都复现；`-threads 1` 0/25、`-threads 2`
  0/20，`-filter_threads 1` 仍 4/25。
- **根因**：`vaapi/tva_va.c` 没有任何锁（0 处 pthread/mutex）。需加递归互斥锁保护
  vtable 入口（至少 Begin/Render/EndPicture、SyncSurface、Derive/Get/PutImage、
  Create/Destroy/Map/UnmapBuffer、Create/DestroyImage、QuerySurfaceStatus、
  ExportSurfaceHandle）或至少锁 `drain_once`/`pend` 表与 buffer/image id 分配器。
- **验收**：新增并发回归（两线程同时 submit/sync 或直接重复上面 20 次循环）0 失败；
  现状与证据见 `doc/DELIVERABLE-GAP.md` G1。
- 临时规避（写进 `使用文档.md`）：`ffmpeg -threads 1 ...`。

### P0 —— Phase 2 剩余：Chrome 实播 / fence / 真零拷贝

**已完成（2026-12-31，勿重复实现）**：
- D1 原生侧 AHB：`src/accel_dmabuf.c` 在 Termux 原生 daemon 内
  `AHardwareBuffer_allocate(Y8Cb8Cr8_420) → lockPlanes → sendHandleToUnixSocket → fd`，
  `fstat` 取 size；NDK 构建带 `-DHAVE_AHB -landroid`，host 构建走 stub。
- D2 fd 下发：`ACCEL_CAP_DMABUF (0x8)` 能力位；握手后复用会话 socket，32 字节
  `tva_ctl_alloc_req/resp`（`include/tva.h`，`_Static_assert`）+ 同一消息内
  `SCM_RIGHTS` 下发多个 fd；驱动侧 `tva_va_link_alloc_dmabufs()`。不改
  hello/reply/handoff 布局与协议版本。
- D3/D4（本期口径）：`vaExportSurfaceHandle(DRM_PRIME_2)` 返回真实 dma-buf fd
  （SEPARATE/COMPOSED、错误码）；驱动 surface 升级为 dma-buf 后备，所有 NV12 偏移走
  `s->uv_off`；`TVA_VA_DMABUF=0` 可退回 malloc 路径。`check-export` 28/0 验证
  独立 mmap 与 VPP 输出逐字节一致；ffmpeg/mpv/smoke/像素回归全过（见
  `doc/DMABUF-EXPORT-DESIGN.md` §8）。**注意：改了 daemon（`build-ndk/acceld`）必须重启
  原生侧 daemon 才带 `ACCEL_CAP_DMABUF`。**

**下一步（按顺序）**：

**P0.1 Chrome 实播验证 —— ✅ 已完成（2026-12-31，P0-A 验收通过）**
- Vulkan 合成路径（脚本默认）：`VaapiVideoDecoder::CreateFrame()` 接受线性 NV12
  dma-buf（modifier=0，SEPARATE R8+GR88 / COMPOSED NV12 两种 layout）。720p
  463 / 1080p 455 `stored frame`，`ExportSurfaceHandle` 22–23 次，画面正确
  （testsrc2 色条截图），无 FD ownership 崩溃、无 GPU process 退出、无软解回退。
- 10 分钟 soak（720p 660s 视频 + 脚本 610s 采样）：PASS，GPU 进程 fd 数稳定
  （174→173），daemon 侧无持续增长。结果与复现命令见 `HANDOFF.md` 统一状态表。
- A2 描述符探针：`make -C vaapi export-dump SIZES="1280x720 1300x730 3840x2160"`
  ——导出描述符与 LockSurface 一致、fstat size 正确、FD_CLOEXEC 置位、
  fd target `/dmabuf:qcom,system`，4K 的 UV offset 按对齐高度（2176 行）落在
  8355840。
- **GL 合成路径单独结论（CONDITIONAL）**：不崩溃，能选中 VaapiVideoDecoder，
  但 `PickDecoderOutputFormat` 需要 NV12→AR24/BGR4 的 ImageProcessor
  （GL 路径 renderable_fourccs 只有 AR24/BGR4，`supports_nv12_gl_native_pixmap=false`），
  tva VPP 只广告 NV12 → factory 返回 null → 解码器销毁 → 软解回退（0 stored frame，
  画面仍正确）。要在 GL 路径硬解需给 VPP 增加 ARGB 输出（未做，按 roadmap 排期）。
- 过程中修掉的两个驱动 bug（I slice L0 检查、`link.fd=0`）与绿屏根因
  （PPS 默认 L0 错误，非 dma-buf 导入）见 git log 19e61f6/7d05ca3/f90e464。

**P0.2（下一轮起点）fence / 同步与生命周期契约**
- 目前 `fence=0`，只保证 `vaSyncSurface` 返回后 CPU 已将像素写入 dma-buf 后备。
- 真零拷贝或 GPU 直接消费前必须补 sync_file/显式同步，避免读到半帧。

**P0.3 真零拷贝（C1/C2 桥接原型已完成，C3 待做）**
- **C1 已完成（2026-12-31）**：`tools/image_reader_probe.c`（`build-ndk.sh` 产出
  `build-ndk/image-reader-probe`）在原生侧验证 MediaCodec → ImageReader →
  AHardwareBuffer → dma-buf fd 全链路：320 帧、22 个独立输出 AHB、Y 平面与软解逐字节
  一致（stride 1280 线性）、teardown 后无 fd 泄漏。**关键发现**：QC 默认输出 UBWC
  （AHB 格式 0x7F000789，`AImage_getPlaneData` 为压缩字节）；需要
  `vendor.qti-vdec-ubwc=0` + `KEY_COLOR_FORMAT=19` +
  `AImageReader_newWithUsage(CPU_READ_OFTEN|GPU_SAMPLED_IMAGE)` 才能得到线性输出
  （0x7F000784）。真零拷贝桥接必须沿用这三个开关，否则下游（VA surface/Chrome 线性导入）
  无法消费 UBWC。
- **C2 桥接原型已完成（2027-01-02）**：`tools/umm_reader_probe.c`
  （`build-ndk/umm-reader-probe <h264> 320`）把每一帧真实 AHB→dma-buf fd 走完
  UMM 生命周期：register→publish→import→release→（release fence 替身发送）
  RELEASE_PENDING→recycle；320 帧全通、publish 前 import 被 -EAGAIN 拒、无 fd 泄漏
  （49→17）。顺带修出真 bug：本机 `AHardwareBuffer_sendHandleToUnixSocket` 一次送
  **2 个 fd**，旧 `ahb_export_fd`（`src/accel_dmabuf.c`，生产 daemon 路径）只取第 1 个 →
  每块 dma-buf surface 漏 1 fd；已修并加 `tools/dmabuf_leak_probe.c` 回归。
  仍未接 acceld 主后端（`backend_mediacodec.c` 未改）。
- **C2 后半已完成（2027-01-02）**：`src/backend_mediacodec.c` 新增受控开关
  `TVA_MC_OUTPUT=image-reader`（默认不设 = 原 ByteBuffer 路径完全不变；reader 创建
  失败自动回退 ByteBuffer 并打日志）。reader 模式下 codec 输出走
  `AImageReader_newWithUsage(..., CPU_READ_OFTEN|GPU_SAMPLED_IMAGE, 4)` 的 window，
  format 设 `vendor.qti-vdec-ubwc=0` + `KEY_COLOR_FORMAT=19`，`poll_output` 做严格
  单进单出（release 一个 output buffer→立即 acquire），几何从 AImage 量（stride=Y
  rowStride、slice=h、crop=w-1/h-1）并按原 `ACCEL_KIND_FORMAT`+`ACCEL_KIND_VIDEO`
  协议序列化为 NV12（协议/驱动零改动）。实测：H.264 baseline/B/portrait 90、HEVC
  2K 30、VP9 90、VP8 90、AV1(PS_FILE) 30 与基线一致；H.264 与软解逐字节一致。
  **三个坑（已写进 FRAME-SYNC-DESIGN §8）**：ImageReader maxImages=4 批量 render 会
  丢帧；`AImageReader_getWindow` 的 window 不能 `ANativeWindow_release`；VP8 是平面
  YV12（pixelStride=1）需交织转 NV12，否则越界 SIGSEGV。
- **C3（下一步，排在 G1 之后）**：把 reader 帧接到 VA surface / UMM（零拷贝），fence 走
  `AImage_deleteAsync(releaseFenceFd)`；网络/线协议按版本化消息扩展（不改
  hello/handoff ABI）。`vaAcquireBufferHandle` 仍 NOT_IMPLEMENTED。
  端到端成品差距见 `doc/DELIVERABLE-GAP.md`。
- ByteBuffer→memfd 环路径继续保留为默认回退（不动）。

**P0.4 `vaAcquireBufferHandle` / `vaReleaseBufferHandle`**
- VABuffer 的 dma-buf 句柄未实现，继续返回 `UNSUPPORTED_MEMORY_TYPE` / `INVALID_BUFFER`；
  按真实应用需求补。

### P1 —— fence 与正确性

- **fence 目前恒 0 占位**。跨设备交接必须显式 sync；零拷贝启用后若缺 fence
  会花屏/错值。正确性优先于性能。
- 已知覆盖边界（不要求本轮全补，按需排期，改动必须带 harness/单测）：
  - AV1：每 TU 恰显示一帧、不支持 hidden-only TU、一次 context 只解析一次 IVF、
    IVF 必须与解码流一致；`TVA_VA_PS_FILE` 未设时 fail-closed。
  - HEVC：合成器表达不了的流（tiles、SPS 级 RPS 表等）退回原始参数集透传。
  - VP8：ffmpeg 路径依赖重建帧前缀（`tva_vp8_frame.c`）。
  - 不支持 4K 以上、多层/多 slice 的参数集合成。
  - `tva_av1_obu.c` / `tva_av1_frame.c` 已独立测试但未接入驱动
    （VA-API 不提供 `refresh_frame_flags` / `RefOrderHint`）。
  - slice header parser 已实现并接入驱动（`pps_id`、`override=1` 精确 L0/L1）；但 `override=0`
    时 PPS 默认 L0 不在 slice 里、ffmpeg 又常报 0，**无法**从 VA-API 恢复，须保持 fail-closed。
  - H.264 零配置：不再需要 `TVA_VA_SPS_SYNTH` / `TVA_VA_PS_FILE` / `TVA_VA_PS_L0`（2026-12-31 起；
    首个 override=0 的 P/B slice 处 in-band 修正 PPS 默认值）。HEVC 同样零配置（自动合成，
    常见流可用；tiles/scaling-list/RPS 表/long-term 流仍回 `TVA_VA_PS_FILE`）。AV1 仍需
    `TVA_VA_PS_FILE=<IVF>`（VA-API 缺 refresh_frame_flags / order hint，不能可靠合成帧头）。

### P2 —— 其他后端与性能（先测再优化）

- GPU（Vulkan/OpenCL）、NPU（优先寄生 onnxruntime 的 QNN EP）：目前只有
  `accel.h` 的后端抽象与 `null` 合成兜底，无真实后端。
- 性能：批量归还、2MB 大页对齐、多生产者；先拿到原生 vs proot 对照数据。
- 现有基准只有 `scripts/bench-vaapi.sh`（smoke 全帧同步，含 IPC 往返）：
  H.264 720p ~92 fps、HEVC 2K ~46 fps、HEVC 4K ~33–41 fps、AV1 4K 真实视频 ~46 fps、
  VP9 ~96 fps、VP8 ~209 fps。

---

## §3 验收标准

1. `make -C vaapi check-vaapi` 全 PASS（当前 8 套）；`make -C vaapi check-coverage` 全 PASS
   （有 daemon 70 PASS / 0 FAIL / 0 UNIMPL / 1 UNSUPP；无 daemon 69 / 0 / 0 / 2）；
   有 AHB daemon 时 `make -C vaapi check-export` 28 PASS / 0 FAIL，`TVA_VA_DMABUF=0` 时 1 / 0。
2. 真机 smoke 矩阵（`HANDOFF.md` §1.1）保持全 PASS。
3. `make -C vaapi`、`make` 构建 0 警告（`-Wall -Wextra -std=c11`）。
4. `make syntax-backends` 保持干净。
5. 新增能力必须同时新增测试/检查，不只加代码。
6. 所有真机结论用可复现证据：`stored frame` 计数、daemon
   `submissions == results`、luma sum 非零。**不得以 ffmpeg exit code 或
   `frame=N` 单独判定**（软解回落也会给这两个值）。

---

## §4 报告格式

完成后回一份含以下内容的报告：

```
1. 环境        ：芯片/内核、SELinux 域、daemon 所在侧与后端变量
2. 基线        ：check-vaapi / smoke / ffmpeg 的 PASS 计数与关键日志行
3. 本轮改动     ：文件 + 行数 + 为什么
4. 新增能力验收 ：逐条 PASS/FAIL + 证据（日志行 / 帧统计 / fd 信息）
5. 未完成项 + 阻塞原因
```

---

## §5 文件地图（只列本轮相关）

```
termux-accel/
├── HANDOFF.md / 使用文档.md / README.md     现状与操作手册
├── include/tva.h / include/accel.h            环、ABI、dma-buf 控制请求、ACCEL_CAP_DMABUF
├── vaapi/tva_va.c                             VA-API 驱动（本地 VPP、参数集恢复、dma-buf surface/导出）
├── vaapi/tva_link.c                           容器侧 fd/环传输 + tva_va_link_alloc_dmabufs
├── vaapi/tva_va_export_test.c                 dma-buf 导出设备测试（check-export）
├── src/accel_dmabuf.c / .h                    原生侧 AHardwareBuffer → dma-buf fd
├── tools/ahbprobe.c                           原生侧 AHB 探针（已实测通过）
├── tools/drm_shim_tva.c                       Chrome 的 libdrm 垫片
├── scripts/chrome-tva.sh                      启动 Chrome 的封装
├── scripts/harness.sh / bench-vaapi.sh / build-ndk.sh
├── src/backend_mediacodec.c                   解码后端（真零拷贝需接 Surface）
├── src/backend_mediacodec_enc.c               编码后端（支持 uv_offset）
└── doc/DMABUF-EXPORT-DESIGN.md                Phase 2 设计与实测
```

---

## §6 三条最容易踩的

1. **`stride != width` 不是 bug。** Qualcomm 宽对齐 128、高对齐 32；
   1080p 落在 1920x1088 缓冲里，`crop_bottom=1079`，多出 8 行是对齐填充。
2. **configure/start 失败也必须 `stop()` 再 `delete()`**：直接 delete 会销毁
   Codec2 回调线程正在用的 mutex → SIGABRT → 看护重启进同一失败 → 整机硬解全死。
3. **短包（v1 客户端）必须能处理**：先读 32 字节前缀，据 `version` 再决定多读多少。
   `accel-probe --simulate-v1` 专门回归这条。
