# VIDEOPIPE 渲染管线：设想与边界

> 状态：**设想，未实现（零拷贝管线本体）**。本文只界定目标、依赖顺序和验证方法。
> **2026-12-31 更新**：D1（原生侧 AHB 分配/fd 往返）、D2（dma-buf fd 下发 ABI，复用会话
> socket + `SCM_RIGHTS`，`ACCEL_CAP_DMABUF`）、D3（`vaExportSurfaceHandle(DRM_PRIME_2)`
> 返回真实 dma-buf fd）已实现并真机验证；D4 完成“导出 fd 独立 mmap 读回正确画面”，
> 但真实 Chrome 播放与 MediaCodec 输出改接 Surface/ImageReader 的**真零拷贝**尚未做。
> 实现与实测见 `doc/DMABUF-EXPORT-DESIGN.md`。
> **2026-12-31（P0-A 后）补充**：真实 Chrome 已在 Vulkan 合成路径导入并显示本驱动的
> 线性 NV12 dma-buf（P0-A 验收 PASS，见 `HANDOFF.md` 统一状态表）；第 2 章表格中的
> 「malloc surface / export 返回 UNIMPLEMENTED」**已过时**，仅作历史设想保留——
> 现状以 `HANDOFF.md` 与 `doc/DMABUF-EXPORT-DESIGN.md` 为准。第 5 章风险中
> 「ABI 未定」也已落定（复用会话 socket + `SCM_RIGHTS`，`ACCEL_CAP_DMABUF`）。

## 1. 目标

把 VA-API 解出来的帧在不经过 CPU 拷贝的前提下送到渲染端
（X11/Wayland/EGL/Vulkan），替代现在「daemon 解码 → memfd 环 → 驱动内存」
的拷贝路径。所谓「videopipe 渲染管线」就是这条零拷贝链路。

## 2. 现状（历史设想 —— 下表已过时，现状见 HANDOFF.md 统一状态表）

| 事实 | 含义 |
|---|---|
| 驱动 `tva_va.c` 的 surface 内存由驱动侧持有（malloc），帧通过 memfd 环逐字节拷进来 | 根本不存在共享 fd，无法直接 import 成 GPU 纹理 |
| `vaExportSurfaceHandle` 现返回 `VA_STATUS_ERROR_UNIMPLEMENTED` | 渲染器拿不到 dma-buf |
| 容器内 `/dev/dma_heap/*` **写打开被 SELinux 拒绝**（`untrusted_app_25`） | 驱动自己分配 dma-buf 这条路不通 |
| MediaCodec 解码走 **ByteBuffer 输出**，再由 daemon 写入环 | 即使有 fd 通道，这一步仍是拷贝 |

## 3. 依赖顺序

1. **D1 原生侧分配**：在 Termux 原生侧分配 `AHardwareBuffer`。
   工具已入库：`tools/ahbprobe.c`（`build-ndk/ahbprobe`），做
   `allocate → lock/unlock → sendHandleToUnixSocket → recvmsg 收 fd → mmap`。
   它在 PRoot 内被 gralloc-mapper 挡住（与 MediaCodec 同因），
   **需要在原生侧运行一次**才能知道这条路是否成立。
2. **D2 fd 下发**：把 dma-buf fd 从 daemon 交给容器侧驱动。
   现有握手只传 memfd/eventfd 三个 fd；新增通道要么扩 ABI，要么另开
   socket——这是需要明确拍板的设计点。
3. **D3 驱动导出**：`vaExportSurfaceHandle(DRM_PRIME_2)` 返回该 fd、
   fourcc、stride、offset。需要先有 D2 拿到的 fd。
4. **D4 应用 import**：EGL `EGL_EXT_image_dma_buf_import` / Vulkan /
   X11 DRI3；or ffmpeg `hwdownload`（走 `vaExportSurfaceHandle`）。

## 4. 里程碑（每步都要可验证）

| 里程碑 | 内容 | 验证 |
|---|---|---|
| M1 | 原生侧 AHB 分配 + fd 往返 | `ahbprobe` 打印 `mmap(fd): ok` 且 fd target 表明是 dma-buf |
| M2 | daemon 把一块 AHB 的 fd 交给驱动 | 驱动日志显示收到 fd，`fstat` 成功 |
| M3 | `vaExportSurfaceHandle` 对一个 surface 返回 DRM_PRIME_2 | 调用方拿到 fd、尺寸/stride 正确 |
| M4 | 真实渲染器出图 | mpv / ffmpeg hwdownload 能读回非零画面 |
| M5 | 多 surface、生命周期、同步 | fence/释放不泄漏、不死锁 |

判定一依旧：看帧数据和计数，不看 exit code；未跑过的步骤不写 PASS。

## 5. 主要风险 / 尚未决定的事

- **MediaCodec 输出仍是 ByteBuffer**：要让 D3 有意义的零拷贝，
  daemon 侧最终得把解码输出接到 `Surface`/`ImageReader`，这是对
  `src/backend_mediacodec.c` 的大改，不只是导出一个 fd。
- **fence**：目前恒为 0（无同步）；零拷贝后必须补上，否则渲染器可能读到
  半帧。
- **ABI**：dma-buf fd 的传递方式未定（扩 `accel.h` / 新 socket / 复用握手）。
- **只在原生侧验证过的东西**不能在 PRoot 里下结论（gralloc 的教训）。

## 6. 非目标

- 不在本文定义任何「videopipe」API 或命令行；
- 在 D1/D2 走通之前不写渲染管线代码。
