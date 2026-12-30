# 完整 VA-API 模拟与 Vulkan Video 演进设计

> 状态：**设计方案（待确认后分阶段实现）** · 2026-12-30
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
| Surface / Image | Create/Destroy/Derive/Get/Put | `vaExportSurfaceHandle` / `vaAcquireBufferHandle` / `vaReleaseBufferHandle` 仍为 `UNIMPLEMENTED`；无 dma-buf/DRM PRIME 与 fence |
| VPP | 无 | `vaCreateFilter` / `vaDestroyFilter` / `vaQueryFilterCapability` / 子图 / 滤镜全缺 |
| 状态机/查询 | Sync/QueryStatus/QuerySurfaceError/QuerySurfaceAttributes | 状态枚举完整性、错误码细分、`vaQuerySurfaceAttributes` 的 format/profile 能力需与真实硬件一致 |
| 显示/其他 | Display 属性等多为桩 | `vaQueryDisplayAttributes` / `vaGetDisplayAttributes` 等按需补齐 |
| 参数集自给 | H.264 需 `TVA_VA_PS_SYNTH`/`TVA_VA_PS_FILE`；HEVC/AV1 依赖 `TVA_VA_PS_FILE` | ffmpeg 路径不传参数集，目前靠外部文件；目标改为驱动自行重建/缓存，环境变量仅作调试覆盖 |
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

后续扩展：`vainfo` 输出、ffmpeg/mpv/GStreamer 命令矩阵纳入 `scripts/harness.sh`
或独立 `scripts/check-vaapi-full.sh`；任何 `VA_STATUS_ERROR_UNIMPLEMENTED` 都记为
已知缺口。固定一份“验收矩阵”：编解码 × profile × 分辨率 × surface 读写 × 导出/导入。

### Phase 1 —— 参数集自给（取消环境变量依赖）

> 纠错（与 `doc/TERMUX-ACCEL.md` §3 硬约束一致）：H.264 的 PPS
> `num_ref_idx_l0_default_active_minus1` **无法**从 slice header 反推——`override=0`
> 时 active 数在 PPS 里、不在 slice 里；`override=1` 时 slice 里只有当片覆盖值。
> 因此 H.264 的 L0 默认值在 ffmpeg VA-API 路径下是结构性不可得的，只能 fail-closed
> （`TVA_VA_PS_FILE` / `TVA_VA_PS_L0` 兜底）。不能靠解析 slice 消除它。

1. **H.264 slice header parser（已实现，待接线）**：`vaapi/tva_h264_slice.c/h`
   + `tva_h264_slice_test.c`（`make -C vaapi test-h264-slice`，已并入 `check-vaapi`）。
   产出 `override` 标志与（`override=1` 时）切片声明的 active 值，用于
   交叉校验 VA 上报值、检测多 slice 冲突、诊断 `pps_id`；**不**伪造 PPS 默认值。
2. **HEVC**：从 `VAPictureParameterBufferHEVC`/`VASliceParameterBufferHEVC` 字段
   重建 VPS/SPS/PPS（复用 `tva_hevc_ps.c`），目标是去掉 `TVA_VA_PS_FILE` 依赖。
3. **AV1**：补齐可从 VA 参数推导的字段，明确不可推导字段的策略（拒绝或可选 PS 文件）。
4. 验收：同一组测试码流在**不设任何 `TVA_VA_*` 环境变量**下 ffmpeg/smoke 全通过
   （`TVA_VA_PS_FILE` 仅作为不可推导流的显式兜底）。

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

### Phase 3 —— VPP / Image / 能力完整性

1. VPP 滤镜（缩放、去隔行、色彩空间/格式转换的最小集）：可用 daemon 侧原生
   `MediaCodec` / GPU（Vulkan compute）或 CPU 兜底实现；先支持 ffmpeg `-vf scale`
   走 VA-API 的常见路径。
2. `vaPutImage`/`vaGetImage`、subpicture、display attributes 等补齐或明确返回
   `VA_STATUS_ERROR_UNSUPPORTED_*` 且 `vaQuery*` 不宣称支持。
3. 10-bit（P010）与更多 profile：先以 `vainfo`/硬件 MediaCodec profile 实测为准，
   只广告真实能解的 profile。
4. 回归：`make -C vaapi check-vaapi` 全绿 + 真机矩阵全 PASS。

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

## 6. 建议的下一步

1. 先做 **Phase 0**：写 `tools/vaapi_coverage` 审计工具，生成当前缺口清单。
2. 再按 **Phase 1 → 2 → 3 → 4** 推进；Phase 1（参数集自给）收益最大且不依赖
   dma-buf，可立即开始；Phase 2 与 UMM/Chrome dma-buf 阻塞项共用基础。
3. Vulkan Video 等 Phase 2 的 UMM/dma-buf/fence 就绪后启动，避免返工。
