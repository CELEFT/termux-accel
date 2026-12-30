# 完整 VA-API 模拟与 Vulkan Video 演进设计

> 状态：**分阶段实施中** —— Phase 0 已落地；Phase 1 已推进（H.264/HEVC 接线，结构性缺失字段仍 fail-closed）；Phase 3 的本地 VPP、surface/image、display/buffer/sync/copy、PutSurface 与“非 MF 零 UNIMPLEMENTED”已完成并实测；Phase 2（dma-buf 导出）与 Vulkan Video 未做 · 更新于 2026-12-31
> 前提：当前 `tva_drv_video.so` 已支持 H.264/HEVC/AV1/VP8/VP9 解码与 H.264/HEVC
> 编码（见 `使用文档.md` §2），但离“完整模拟 VA-API、应用零特殊适配”还有差距；
> Vulkan Video（`VK_KHR_video_*`）列为后续阶段。
> 设计原则：沿用现有 `tva` 双环 IPC 与 `vdec.mediacodec` / `venc.mediacodec` 后端，
> 不推翻协议；先补齐 VA-API 语义，再在其上叠加 Vulkan Video 前端。

---

## 1. 目标

**近期：完整 VA-API 模拟**
- 标准 VA-API 应用（ffmpeg、mpv、GStreamer、Chrome/Chromium、vainfo 等）不改代码、
  不设特殊环境变量即可工作。
- 驱动对向外暴露的 API 不再返回 `VA_STATUS_ERROR_UNIMPLEMENTED`（确实不支持的
  能力按 libva 规范返回明确的 capability/unsupported，而不是伪装成功）。

**远期：Vulkan Video 编解码**
- 提供容器内可加载的 Vulkan Video 前端（或 ICD/层），复用 `acceld` 的
  MediaCodec 后端与 UMM/dma-buf，支持 H.264/HEVC/AV1 解码与编码（视硬件能力）。

---

## 2. 现状缺口盘点（对照 `vaapi/tva_va.c`）

### 2.1 API 表面

| 类别 | 现状 | 缺口 |
|---|---|---|
| 解码 | H.264 / HEVC Main(Main10 声明) / AV1 Profile0 / VP8 / VP9 Profile0 | 10-bit 实际路径未验证；VP9 Profile1/2/3、AV1 Profile1、HEVC 10-bit 需验证/补齐；多 slice/分辨率切换边界 |
| 编码 | H.264 Baseline/Main/High、HEVC Main | 码率控制模式、B 帧、GOP 精细控制、HEVC 10-bit、预览/查询参数补全 |
| Surface / Image | Create/Destroy/Derive/Get/Put/Lock/Unlock/Copy、PutSurface(X11) | `vaExportSurfaceHandle` / `vaAcquireBufferHandle` 返回 `UNSUPPORTED_MEMORY_TYPE`（无 dma-buf fd，待 Phase 2）；无 fence |
| VPP | 本地 NV12 缩放/裁剪/背景填充（`VAProfileNone`/`VAEntrypointVideoProc`） | 附加滤镜模块（降噪/锐化/去隔行/procamp 等）未实现、不广告并以 `UNSUPPORTED_FILTER` 拒绝；输入输出像素格式目前为 NV12 |
| 状态机/查询 | Sync/SyncSurface2/SyncBuffer/QueryStatus/QuerySurfaceError/QuerySurfaceAttributes/GetSurfaceAttributes | 超时按 `timeout_ns` 返回 `TIMEDOUT`；被跳过的 surface 立即失败 |
| 显示/其他 | Display 属性（`VADisplayAttribCopy` 只读）、Subpicture 0 能力语义 | `vaGetDisplayAttributes`/`vaSetDisplayAttributes` 对非支持项返回 `ATTR_NOT_SUPPORTED`；Multi-frame 按 `va.h` 规范保留 `UNIMPLEMENTED` |
| 参数集自给 | H.264 默认自动恢复（无需 `TVA_VA_SPS_SYNTH`）或 `TVA_VA_PS_FILE`；HEVC/AV1 仍靠 `TVA_VA_PS_FILE` 或码流内带参数集 | H.264 `override=0` 且 VA 报 l0=0 时 PPS 默认 L0 不可知（fail-closed）；HEVC extras / AV1 序列 extras 与 `refresh_frame_flags` 不在 VA-API 中，不可凭空猜测 |
| 零拷贝 | 帧经 memfd 环拷贝进驱动 surface | 依赖 dma-buf/DRM PRIME（UMM/UBO、AHardwareBuffer 导出） |

### 2.2 参数集问题的本质

ffmpeg 的 VA-API 解码器只提交 slice（`VASliceDataBuffer`），不转发 SPS/PPS/VPS。
当前驱动用两条路解决：自带合成器 + `TVA_VA_PS_FILE` 外部文件。

完整模拟应当让驱动**自给自足**：

- **H.264**：补 slice header parser。VA-API 不提供 `num_ref_idx_active_override_flag`，
  但解析 slice header 可判定：若 override=0，则 `VASliceParameterBufferH264` 里的
  active 数就是 PPS 默认值，可据此合成 PPS（彻底去掉 `TVA_VA_PS_FILE` 依赖）。
- **HEVC**：`tva_hevc_ps.c` 合成器已有，需从 `VAPictureParameterBufferHEVC` /
  `VASliceParameterBufferHEVC` 字段填全 VPS/SPS/PPS 的 extras（无 PS 文件也可重建）；
  无法表达的流才拒绝并报原因。
- **AV1**：`tva_av1_obu.c` / `tva_av1_frame.c` 已有；缺 `refresh_frame_flags` /
  `RefOrderHint` 等 VA 结构没有的字段，可考虑从 `VADecPictureParameterBufferAV1`
  推演 + 兜底 `TVA_VA_PS_FILE`（保留为可选调试入口）。
- **VP8/VP9**：已实现重建，补回归。

---

## 3. 完整 VA-API 模拟的分阶段方案

### Phase 0 —— 覆盖度审计与一致性基线

已实现 `vaapi/tva_va_coverage.c`（`make -C vaapi coverage`），加载 tva 驱动后
逐项调用公开 VA-API 入口，输出 `PASS / FAIL / UNIMPL / UNSUPP` 清单。当前基线
（2026-12-30 实测）：

```
summary: 20 PASS, 0 FAIL, 5 UNIMPL, 1 UNSUPP
UNIMPL  vaQueryDisplayAttributes / vaGetDisplayAttributes
UNIMPL  vaExportSurfaceHandle(DRM_PRIME_2)
UNIMPL  vaAcquireBufferHandle / vaReleaseBufferHandle
UNSUPP  vaCreateConfig(None/VideoProc)  (即 VPP 未实现)
```

`make -C vaapi check-coverage`（需 `DISPLAY`，不依赖 daemon）一键构建并运行。
覆盖入口从 26 项扩展到 70 项检查（含负向规范错误码断言与 VPP 像素级端到端验证）。

**2026-12-31 实测基线**（`summary` 行）：

```
summary: 69 PASS, 0 FAIL, 0 UNIMPL, 2 UNSUPP
UNSUPP  vaExportSurfaceHandle(DRM_PRIME_2)   -> VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE (0x24)
UNSUPP  vaAcquireBufferHandle                -> VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE (0x24)
```

- **非 MF 功能入口已不再出现 `VA_STATUS_ERROR_UNIMPLEMENTED`**（原来 5 个 UNIMPL +
  1 个 UNSUPP 全部消除）。`vaGetSurfaceAttributes` 是驱动 ABI 钩子（libva 未导出同名
  公开符号），已实现并绑定进 vtable。
- **Multi-frame（MF）是唯一的例外**：`va.h` 对 `vaCreateMFContext` 明确规定
  “`VA_STATUS_ERROR_UNIMPLEMENTED` — no support for multi-frame”，驱动保留该规范
  返回，并在 coverage 中以 `expect_st(want=UNIMPLEMENTED)` 正向断言通过（计入 69 PASS）。
- 剩余两个 `UNSUPP` 是真 dma-buf 导出能力缺口（Phase 2）：surface 目前由容器侧
  malloc 持有，不能塞假 fd 伪装成功。

### Phase 1 —— 参数集自给（已推进到 VA-API 信息论边界，2026-12-31）

> 红线（`doc/TERMUX-ACCEL.md` / `HANDOFF.md` 不可协商约束 5、7）：缺失字段 **fail-closed**，
> 不补零、不猜默认值；`TVA_VA_PS_L0` 只作显式诊断兜底，不当自动来源。

**已接入驱动的内容**（`tva_h264_slice.o` 已加入 `OBJS`）：

1. **H.264 slice header parser 实用化**：
   - 从 slice_header() 读出 `pic_parameter_set_id`，配合新增的
     `tva_h264_build_sps_pps_ex(..., pps_id, ...)` 写入 PPS（SPS id 仍为 builder 的 0，
     PPS 引用该 SPS id；`tva_h264_build_sps_pps` 原签名保持兼容）。
     消除了原 builder 固定 `pps_id=0` 导致非 0 pps_id 流无法合成的问题。
   - 当 slice 的 `num_ref_idx_active_override_flag == 1`（P/B slice）时：slice 自带精确
     `num_ref_idx_l0/l1_active_minus1`，且规范规定此时该 slice 不读取 PPS 默认值——
     因此直接采用 slice 精确值（**包括精确值 0**，不会再误判为“未知”）。
   - 当 `override == 0` 时：仍用 VA 上报的 active 值；`l0 == 0` 保持
     `reason=l0_default_unavailable` 拒绝（ffmpeg 在此处报 0 时无法区分真 0 与未知，
     硬填 0 实测 3 帧后停滞）。
2. **H.264 参数集恢复默认开启（去掉 `TVA_VA_SPS_SYNTH` 门槛）**：
   - 码流 slice data 自带 SPS/PPS（Annex-B 或首 NAL）→ 直接透传，不注入合成对，
     因此 smoke（只传 `VASliceDataBufferType`）与自带参数集的客户端完全不受影响。
   - 否则若设了 `TVA_VA_PS_FILE` → 用文件里的真实参数集（**不再需要 `TVA_VA_SPS_SYNTH`**）。
   - 否则走合成；`TVA_VA_SPS_SYNTH=0` 可显式关闭整个自动恢复用于对照实验。
   - 多 slice 参数冲突、`pps_id` 不合规、L0/L1 不可得仍 fail-closed。新增 **context 级
     粘性 `ps_refused`**：首次参数集拒绝后不再半路给后续帧注入 CSD（避免参考链断裂后的
     10s 空等），直到码流内带参数集或 context 销毁。
3. **HEVC**：识别 slice data 内带的 VPS/SPS/PPS 并直通；`TVA_VA_PS_FILE` 路径不变；
   无任何来源时**立即** fail-closed（`HEVC_PS_REBUILD_REFUSED: reason=ps_unavailable`）。
4. **fail-fast 同步**：fail-closed 拒绝的 picture 将目标 surface 置为 `VASurfaceSkipped`，
   `vaSyncSurface`/`vaSyncSurface2` 遇到 `VASurfaceSkipped` 立即返回
   `VA_STATUS_ERROR_OPERATION_FAILED`（不再白等 2s+8s）。
5. **结构性不可消除的部分（如实记录，不是未完成）**：
   - H.264 `override=0` 且真实 PPS L0 默认非 0 时，VA-API 与 slice header 都不含 PPS 默认值，
     仍需 `TVA_VA_PS_FILE` 或 `TVA_VA_PS_L0`。
   - HEVC 的 PTL/level、参数集 ID、VUI、DPB reorder 声明等 extras，以及 AV1 的序列级 extras
     与 `refresh_frame_flags` / `RefOrderHint[]`，VA-API decode buffer 不提供；`tva_hevc_ps.h`、
     `tva_av1_obu.h`、`tva_av1_frame.h` 明确要求 caller attest，禁止补零。因此 HEVC/AV1 的
     ffmpeg 路径在不设 `TVA_VA_PS_FILE` 且码流不带内带参数集时，仍按设计 fail-closed。

**2026-12-31 真机实测（串行，DISPLAY=:0，daemon 运行中）**：

| 场景 | 结果 |
|---|---|
| `check-vaapi`（8 套件，含新增 `_ex` pps_id 与非 0 pps_id slice override 用例） | 全 PASS |
| H.264 仅 `TVA_VA_PS_FILE=testdata/h264_baseline.h264`（不设 `SPS_SYNTH`/`PS_L0`） | `stored frame` = **90** |
| H.264 仅 `TVA_VA_PS_L0=2`（不设 `SPS_SYNTH`） | `stored frame` = **90** |
| HEVC 仅 `TVA_VA_PS_FILE=<.h265>`（2K/4K/720p） | **30 / 30 / 90** |
| AV1 仅 `TVA_VA_PS_FILE=<ivf>`（2K / 4K 真实视频） | **30 / 60** |
| VP8 / VP9 不设任何参数集 env | **90 / 90** |
| H.264 无 env（`h264_baseline` / `h264_bframes`） | `stored=0`，`reason=l0_default_unavailable`（粘性 fail-fast，进程总耗时约 0.7–0.8s） |
| HEVC 无 env | `stored=0`，`reason=ps_unavailable`（fail-fast） |
| AV1 无 env | `stored=0`，`AV1_PS_FILE_MISSING`（fail-fast） |
| smoke 11 路解码 + H.264 编码 smoke（零参数集 env） | 全部 PASS（编码 10/10） |
| 纯解码 VA → `hwdownload` 与软解逐帧比对（`-hwaccel_output_format vaapi`） | H.264（PS_FILE）与 VP9（无 env）均 90 帧、`luma MAD = 0.00` |
| mpv `--hwdec=vaapi-copy`（H.264 + `TVA_VA_PS_FILE`） | 报告 `Using hardware decoding (vaapi-copy)`，驱动侧 `stored frame` 32（≥30 请求帧） |

注：本机 ffmpeg 测试必须**串行**跑；多个 ffmpeg/smoke 并发打同一个 daemon 时
历史上观测过多会话停滞（本轮曾复现并行 `stored=0`、串行全部恢复），多会话并发仍是
独立待查项。

### Phase 2 —— 内存导出 / 零拷贝 / 同步

依赖前置：UMM/UBO（`src/accel_umm.c`）、dma-buf fd 下发、AHardwareBuffer 原生侧验证
（`tools/ahbprobe.c`）、fence（sync_file）。

1. `vaExportSurfaceHandle`（`DRM_PRIME_2` / `READ_ONLY` / 多层）返回真实 fd +
   fourcc/stride/offset/modifier；`vaAcquireBufferHandle`/`vaReleaseBufferHandle`
   按 `VADRMPRIME` 或 `VABufferInfo` 语义实现。
2. 引入 surface 的 dma-buf 后备存储（来自 daemon 侧 UMM/UBO），驱动不再只持有
   malloc 内存；`vaDeriveImage`/`vaMapBuffer` 对导出 buffer 正确映射。
3. `vaSyncSurface` / `vaQuerySurfaceStatus` 与 fence 联动；跨引擎显式同步。
4. 验收：mpv / ffmpeg `hwdownload` / Chrome `VaapiVideoDecoder` 真实播放；
   4K60 无 CPU 拷贝（以实测数据为准，先测再优化）。

### Phase 3 —— VPP / Image / 能力完整性（部分已完成并实测，2026-12-31）

**已实现并验证**：

1. **最小 VPP（本地 CPU 执行于 surface NV12 内存，无需 daemon/MediaCodec）**
   - `vainfo` 现列出 `VAProfileNone : VAEntrypointVideoProc`；config/context/surface 属性
     按 NV12 (`VA_RT_FORMAT_YUV420`, `VA_FOURCC_NV12`) 支持。
   - `ctx->vtable_vpp`（libva 分配，驱动只填不释放）三个查询函数已实现：
     `QueryVideoProcFilters` 返回 0 个附加 filter 模块；`QueryVideoProcFilterCaps` 返回 0；
     `QueryVideoProcPipelineCaps` 返回 scaling/interpolation/`VA_SRC_BT601`/`VA_SRC_BT709`
     能力与 BT601/BT709、NV12 列表。
     **实现要点（踩坑记录）**：`pipeline_caps` 的数组指针字段必须指向驱动自己的
     `static const` 数组（程序生命周期），**不能**按文档字面 memcpy 进调用方数组——
     实测 Debian ffmpeg 9.1 `vaapi_vpp.c` 传入未初始化的栈上 `VAProcPipelineCaps`，
     其 `*_color_standards` 指针是栈垃圾（写入即 SIGSEGV），ffmpeg 期望驱动直接回填
     指针与数量后读取。
   - 管线执行（`EndPicture` 中 `vpp_end_picture`）：支持 `surface_region` 输入裁剪、
     `output_region` 目标区域（部分区域时按 `output_background_color` ARGB 填背景）、
     双线性缩放（`VA_FILTER_INTERPOLATION_NEAREST_NEIGHBOR` 时走最近邻）与 1:1 快速拷贝、
     原地（src==dst）VPP（先拷源到临时缓冲）、in-flight 深拷贝 `VARectangle` 不持有悬垂指针。
   - 源 surface 尚未 Ready 时（解码器未调 `vaSyncSurface` 就把硬解 surface 交给 VPP），
     驱动先调 `tva_SyncSurface` 等解码帧落入 `src->mem`——这是 `-hwaccel_output_format vaapi`
     直送管线能出正确画面的关键。
   - 不支持的 filter 模块（除 `VAProcFilterNone` 外）在 `vaRenderPicture` 返回
     `VA_STATUS_ERROR_UNSUPPORTED_FILTER`（与 `QueryVideoProcFilters` 不广告 filter 一致）；
     `VA_PROC_PIPELINE_SUBPICTURES` 返回 `VA_STATUS_ERROR_FLAG_NOT_SUPPORTED`。
   - **像素级实测**：lavfi `testsrc2` → `scale_vaapi=640:360` 输出 30/30 帧，与软解双线性
     平均差 MAD 0.46–0.48（满量程 255）；H.264 硬解 → `scale_vaapi=640:360` → `hwdownload`
     输出 90/90 帧（31,104,000 B），与软解+双线性平均差 mean MAD 0.453、最大单帧 MAD 0.471。
   - VPP 用法注意：ffmpeg CLI 必须加 `-hwaccel_output_format vaapi`（否则 CLI 在 filter 前先
     下载成软件 `nv12` 帧，再喂 `hwdownload`/`scale_vaapi` 会因软/硬 surface 类型不匹配协商失败）。

2. **Surface / Image / 同步 / 拷贝 / 显示 / Subpicture / Buffer 补齐**
   - `vaSyncSurface2`：按 `timeout_ns` 等待（0 非阻塞、`VA_TIMEOUT_INFINITE` 走 `SyncSurface`），
     超时返回规范码 `VA_STATUS_ERROR_TIMEDOUT`；`vaSyncBuffer`：编码输出 coded buffer 等结果，
     其余 buffer 无异步操作立即 SUCCESS。
   - `vaLockSurface`/`vaUnlockSurface`：映射 NV12 surface 内存并给出 stride/offset，
     `lock_count` 保护，锁定期间 `vaDestroySurfaces` 返回 `VA_STATUS_ERROR_SURFACE_BUSY`。
     同时修复 `tva_Terminate` 对 `aliases_surface` 的派生图缓冲二次 free 隐患，及 `MapBuffer`
     对已销毁 surface 的悬空映射检查。
   - `vaCopy`：支持同尺寸 NV12 surface→surface（尺寸不符返回 `RESOLUTION_NOT_SUPPORTED`）
     与同类型 buffer→buffer（容量不足返回 `MAX_NUM_EXCEEDED`）；同步完成（兼容 ASYNC 语义），
     非 `VA_EXEC_MODE_DEFAULT` 返回 `FLAG_NOT_SUPPORTED`。`VADisplayAttribCopy` 对应暴露为
     只读 display 属性。
   - `vaGetImage`/`vaPutImage`：按 NV12 plane stride/offset 逐行精确拷贝子矩形（不再整 buffer
     一把 memcpy 导致 pitch 不同时错位），对派生图自身 surface 操作返回规范的 `SURFACE_BUSY`。
   - `vaPutSurface`：在 `VA_DISPLAY_X11` 下用 `ctx->native_dpy` 做 NV12→RGB 转换 + 缩放到
     X11 `Drawable`，支持 `cliprects`（`XSetClipRectangles`），带临时 X error handler 防
     BadDrawable 杀进程；field/deinterlace flags 返回 `FLAG_NOT_SUPPORTED`。
   - Display 属性（Query/Get/Set）、Subpicture 家族（查询返回 0 格式；操作返回
     `INVALID_SUBPICTURE` 等明确码，`SetImagePalette` 对非调色板图返回 `INVALID_IMAGE_FORMAT`）、
     `vaGetSurfaceAttributes`（驱动 ABI 钩子）、`vaCreateBuffer2`（per-MB QP 不支持 →
     `UNSUPPORTED_BUFFERTYPE`）、`vaQueryProcessingRate`（不编造吞吐 → `ATTR_NOT_SUPPORTED`）。
   - `vaExportSurfaceHandle`/`vaAcquireBufferHandle`/`vaReleaseBufferHandle`：分别返回
     `UNSUPPORTED_MEMORY_TYPE` 或对未获取句柄的 `INVALID_BUFFER`（先校验 surface/buffer 指针
     与 ID），不再返回 `UNIMPLEMENTED`。

**Phase 3 仍未做（诚实清单）**：
- VPP 附加滤镜模块（降噪/锐化/去隔行/色调映射/procamp 等）与 NV12 以外的输入输出像素格式
  （如 P010）；rotation/blend/mirror 能力均广告为 0。
- Subpicture 实际混合与关联。
- `vaExportSurfaceHandle` 真 dma-buf fd（属 Phase 2，见下）。
- `vaQuerySurfaceAttributes` 只报 NV12（与 `CreateSurfaces2` 实际接受的 NV12 输出一致；
  `CreateSurfaces2` 对 I420/YV12/NV21 请求也存为 NV12，`DeriveImage`/`QueryImageFormats` 如实报 NV12）。

### Phase 4 —— Vulkan Video 前端（未来）

两条可选路线，推荐 **路线 B**：

- **路线 A：直通原生 Vulkan**（仅设备 kernel/驱动支持 `VK_KHR_video_*` 且可跨边界时）。
  容器侧 ICD 经 vkbridge 风格共享内存环调用宿主机 `/system/lib64/libvulkan.so`；
  要求厂商驱动本身支持 Vulkan Video（移动端普及度受限），需先探测能力。
- **路线 B：在 `acceld` 上实现 Vulkan Video**（与 SoC 无关，推荐）。
  - 容器侧：`libvulkan_tva.so` + ICD JSON（或 Vulkan layer），暴露
    `VK_KHR_video_queue` / `VK_KHR_video_decode_queue` / 编解码 codec 扩展
    （H.264/HEVC/AV1 decode；encode 视后端能力）。
  - 后端：复用 `acceld` 的 `vdec.mediacodec` / `venc.mediacodec`；Vulkan Video 的
    session / DPB / reference slots / bitstream buffer / output image 映射为
    MediaCodec 会话与显存帧。
  - 共享内存与格式：复用 UMM/UBO 与 dma-buf fd 传递（完成 Phase 2 后才可行）；
    `VkImage` 通过 `VK_EXT_external_memory_dma_buf` / `VkSamplerYcbcrConversion`
    零拷贝采样或先走 CPU 兜底。
  - 同步：Vulkan timeline/queue semaphore 映射到 daemon 的 fence/事件；帧输出走
    WSI 直出（X11 DRI3 / Wayland `zwp_linux_dmabuf_v1`）。
  - 分步：先 decode（H.264）→ HEVC/AV1 → encode → WSI/零拷贝 → 性能。
  - 验收：`vulkaninfo` 能力枚举正确；标准 Vulkan Video 示例（如 ffmpeg Vulkan
    decode 或 Vulkan SDK 样本）解码帧数与像素校验通过。

---

## 4. 协议与代码布局建议

- **不修改**现有环的 `seq` 语义与 v2 握手；新增能力用向后兼容的扩展：
  - `include/accel.h` 的 UBO/UBO 消息（已有 `accel_ubo_msg`、`accel_mk_ops_t`）。
  - 需要 fd 传递时优先复用 Unix socket 的 `SCM_RIGHTS`（握手或独立控制通道），
    并遵守版本协商“先读固定前缀、按版本读扩展”的纪律。
- 目录：
  - `vaapi/`：VA-API 驱动与各 coded 的 PS 解析/合成器（现状延续）。
  - `src/`：`acceld` + `vdec.mediacodec` / `venc.mediacodec` + UMM。
  - `tools/`：覆盖度审计工具、环境探针（`mcprobe` / `ahbprobe`）。
  - `vkvideo/`（未来）：guest Vulkan Video ICD + host 侧在 `acceld` 的 vk backend。

## 5. 验收纪律（沿用项目红线）

1. 不编造数字；没测过就写“未测”。
2. 不以 exit code / `frame=N` 判定；看 `stored frame`、daemon
   `submissions == results`、luma 非零、像素校验。
3. 新增能力必须同时新增测试/回归（离线单测 + 真机矩阵 + harness）。
4. 先测再优化；改热路径前先测；不改 `seq` 语义与慢消费者保护。

## 6. 建议的下一步（2026-12-31 更新）

1. **P0 仍是 Phase 2（dma-buf / DRM PRIME 导出与 fd 下发）**：非 MF 驱动入口已经没有
   UNIMPLEMENTED、VPP 与本地 surface API 已补齐，Chrome 硬解只剩真实 dma-buf 导出与
   跨边界 fd 传输这一道硬阻塞。D1（`build-ndk/ahbprobe`）必须在 **Termux 原生侧 shell**
   执行——当前 PRoot 内看不到 `/data/data/com.termux`，容器侧无法直接完成原生验证。
2. Phase 1 剩余的 H.264 L0 真值（override=0 且未知时）、HEVC extras、AV1 序列/刷新标志
   属于 **VA-API 信息缺口**，不应靠猜值消除；除非改走客户端侧参数集转发或配置来源，
   保持 `TVA_VA_PS_FILE` 与 fail-closed 即可。
3. Phase 3 可选增量：更多 VPP 滤镜（如去隔行/缩放 HQ 内核）与非 NV12 格式（按需实测再广告）；
   Vulkan Video（Phase 4）等 Phase 2 的 dma-buf/fence 就绪后启动，避免返工。
