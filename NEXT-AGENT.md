# 任务书：termux-accel 剩余工作

> 重写于 2026-12-30 · 2026-12-31 同步参数集与 API 覆盖进度 · 分支 `debug/ffmpeg-syncsurface-stall`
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
| VA-API 非 MF 入口覆盖（`check-coverage`） | ✅ `69 PASS, 0 FAIL, 0 UNIMPL, 2 UNSUPP`（MF 按规范返回 UNIMPLEMENTED） |
| 最小 VPP（`scale_vaapi` NV12 缩放）与本地 surface/copy/lock/PutSurface | ✅ 已实现并做像素级验证 |
| Chrome 加载驱动并选中 `VaapiVideoDecoder` | ✅ 已通（`scripts/chrome-tva.sh`） |
| `vaExportSurfaceHandle` / dma-buf 导出 | ❌ **未实现（唯一实质阻塞；现返回 `UNSUPPORTED_MEMORY_TYPE` 而非 UNIMPLEMENTED）** |
| fence | ❌ 恒 0 占位 |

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

### P0 —— Chrome / 应用的硬解：dma-buf / DRM PRIME 导出（先做这个）

现状：Chrome 已能加载 tva 驱动并选中 `VaapiVideoDecoder`（`使用文档.md` §7.3），
但 `VaapiVideoDecoder::CreateFrame()` 调 `vaExportSurfaceHandle`，
`tva_ExportSurfaceHandle` 返回 `VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE`（无真实 dma-buf fd）→ 回退软解。
注：D1（`build-ndk/ahbprobe`）必须在 Termux 原生侧 shell 运行，PRoot 内看不到 `/data/data/com.termux`。

`doc/VIDEOPIPE-DESIGN.md` 的依赖顺序仍然有效：

**P0.1 D1 原生侧 AHB 探测**
- 工具已入库并编好：`build-ndk/ahbprobe`（源码 `tools/ahbprobe.c`）。
- 在 **Termux 原生侧**运行一次，确认
  `AHardwareBuffer_allocate → lock/unlock → sendHandleToUnixSocket → 收 fd → mmap`
  是否成立。PRoot 内会被 gralloc-mapper/SELinux 挡住，下不了结论。
- 若 AHB 这条路不通，先测量其他可能的 fd 来源（例如 daemon 侧通过
  `AHardwareBuffer`/`dmabuf` 导出，或确认 `/dev/dma_heap` 在原生侧的可用性）。

**P0.2 D2 fd 下发 ABI**
- 现有握手只传 memfd/eventfd 三个 fd。设计：扩展握手（遵守版本前缀纪律，
  老客户端不挂起）或另开 socket。需要明确拍板并写进 `include/accel.h` 注释。
- 容器内 `/dev/dma_heap/*` 写打开被 SELinux 拒绝（`untrusted_app_25`），
  所以 dma-buf 只能由原生侧分配再下发。

**P0.3 D3 实现 `vaExportSurfaceHandle`**
- 文件：`vaapi/tva_va.c`（函数 `tva_ExportSurfaceHandle`）。
- 至少支持 `VA_EXPORT_SURFACE_READ_ONLY` + `VA_EXPORT_SURFACE_SEPARATE_LAYERS`
  与 `DRM_PRIME_2`：返回 `VADRMPRIMESurfaceDescriptor`（fd、fourcc、stride、offset、
  size、layer 数量）。注意描述符内 fd 的归属（libva 调用方会 close，驱动要 dup 或
  明确所有权）。
- 若 surface 仍由驱动 malloc 持有，导出的是一个只读快照/共享 fd 还是真共享内存，
  需要先想清楚生命周期和同步；不要只在描述符里塞一个无效 fd。

**P0.4 D4 消费端验收**
- 至少一个真实消费者：mpv / ffmpeg `hwdownload` / Chrome 播放，读到非零画面。
- 判定看帧数据与计数（luma 非零、帧数对上），不看 exit code。

**范围决断（必须先做）**：MediaCodec 当前是 **ByteBuffer 输出**再由 daemon 写入
memfd 环；真正的零拷贝还需要把 daemon 输出改接 Surface/ImageReader。
先把 D4 的验收目标定成「`vaExportSurfaceHandle` 返回有效 dma-buf，消费者能读回
正确画面」，还是「端到端真零拷贝」；后者是对 `src/backend_mediacodec.c` 的大改。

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
  - H.264 参数集恢复默认开启（不再需要 `TVA_VA_SPS_SYNTH`；`=0` 关闭；in-band SPS/PPS 直通），
    无 env 典型流仍需 `TVA_VA_PS_FILE` 或显式 `TVA_VA_PS_L0`；HEVC/AV1 的 ffmpeg 路径仍需
    `TVA_VA_PS_FILE`（VA-API 不含 HEVC extras 与 AV1 序列/refresh 字段，硬约束禁止猜值）。

### P2 —— 其他后端与性能（先测再优化）

- GPU（Vulkan/OpenCL）、NPU（优先寄生 onnxruntime 的 QNN EP）：目前只有
  `accel.h` 的后端抽象与 `null` 合成兜底，无真实后端。
- 性能：批量归还、2MB 大页对齐、多生产者；先拿到原生 vs proot 对照数据。
- 现有基准只有 `scripts/bench-vaapi.sh`（smoke 全帧同步，含 IPC 往返）：
  H.264 720p ~92 fps、HEVC 2K ~46 fps、HEVC 4K ~33–41 fps、AV1 4K 真实视频 ~46 fps、
  VP9 ~96 fps、VP8 ~209 fps。

---

## §3 验收标准

1. `make -C vaapi check-vaapi` 全 PASS（当前 8 套）与 `make -C vaapi check-coverage` 全 PASS
   （当前 69 PASS / 0 FAIL / 0 UNIMPL / 2 UNSUPP）。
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
├── include/tva.h / include/accel.h            环与 ABI（D2 要动这里）
├── vaapi/tva_va.c                             VA-API 驱动（含本地 VPP、参数集恢复、导出接口）
├── vaapi/tva_link.c                           容器侧 fd/环传输
├── tools/ahbprobe.c                           D1 探针（原生侧运行）
├── tools/drm_shim_tva.c                       Chrome 的 libdrm 垫片
├── scripts/chrome-tva.sh                      启动 Chrome 的封装
├── scripts/harness.sh / bench-vaapi.sh / build-ndk.sh
├── src/backend_mediacodec.c                   解码后端（零拷贝需接 Surface）
├── src/backend_mediacodec_enc.c               编码后端
└── doc/VIDEOPIPE-DESIGN.md                    零拷贝管线依赖与里程碑
```

---

## §6 三条最容易踩的

1. **`stride != width` 不是 bug。** Qualcomm 宽对齐 128、高对齐 32；
   1080p 落在 1920x1088 缓冲里，`crop_bottom=1079`，多出 8 行是对齐填充。
2. **configure/start 失败也必须 `stop()` 再 `delete()`**：直接 delete 会销毁
   Codec2 回调线程正在用的 mutex → SIGABRT → 看护重启进同一失败 → 整机硬解全死。
3. **短包（v1 客户端）必须能处理**：先读 32 字节前缀，据 `version` 再决定多读多少。
   `accel-probe --simulate-v1` 专门回归这条。
