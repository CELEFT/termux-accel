# MediaCodec to VA-API 抽象层架构与实现指南

在 Termux / proot / chroot 环境下，Linux 桌面应用（如 `mpv`、`ffmpeg`、`chromium`、`obs`）普遍依赖 **VA-API (`libva`)** 调用硬件视频编解码，而 Android 宿主机仅向用户态暴露 **Android NDK `AMediaCodec`**（底层对应高通 Venus/Iris 或联发科 VPU 硬件单元）。

构建一个 `libva-mediacodec`（即 `mediacodec_drv_video.so`）驱动后端，即可让所有支持 VA-API 的 Linux 软件透明调用手机硬件编解码器。

---

## 1. 整体架构与跨容器通信拓扑

在 `termux-accel` 中，根据运行环境不同，存在两种部署形态：

### 形态 A：Termux 原生环境（进程内直连，性能最高）
Linux 应用（如 Termux 版的 `mpv`）直接加载自定义的 `mediacodec_drv_video.so`，该 `.so` 动态链接 Android NDK 的 `libmediandk.so`，在同一个进程空间内直接操作 `AMediaCodec`。

### 形态 B：proot / chroot 容器环境（跨边界 C/S 代理架构）
由于 proot/chroot 内的 glibc 进程无法直接安全调用 Android Bionic 链接的 `libmediandk.so`，需要采用 **Unix Domain Socket + 共享内存（`ashmem` / `dma-buf`）** 的双端代理架构：

```text
[ Linux 容器 (glibc) ]                          [ Android / Termux 宿主机 (Bionic) ]
  MPV / FFmpeg / Chromium                                 termux-vaapi-daemon
          │                                                       │
     libva.so.2                                             libmediandk.so
          │                                                       │
mediacodec_drv_video.so ──(Unix Socket + SCM_RIGHTS FD)──> AMediaCodec (Venus / VPU)
          │                                                       │
   [ EGL / Vulkan ] <──────(AHardwareBuffer / DMA-BUF)────────────┘
```

---

## 2. 核心概念映射表（VA-API $\leftrightarrow$ AMediaCodec）

实现 `libva` 驱动接口（定义在 `<va/va_backend.h>` 中的 `VADriverVTable`），本质上是将 VA-API 的状态机翻译为 `AMediaCodec` 的异步/同步缓冲区队列操作：

| VA-API 概念 / 接口 | Android NDK `AMediaCodec` 对应实现 | 关键技术细节 |
| :--- | :--- | :--- |
| **`VAProfile` / `VAEntrypoint`** | `AMediaCodec_createDecoderByType` / `createEncoderByType` | `VAProfileH264Main/High` $\rightarrow$ `"video/avc"`<br>`VAProfileHEVCMain/Main10` $\rightarrow$ `"video/hevc"`<br>`VAProfileVP9Profile0` $\rightarrow$ `"video/x-vnd.on2.vp9"`<br>`VAProfileAV1Profile0` $\rightarrow$ `"video/av01"` |
| **`VAConfigID` / `VAContextID`** | `AMediaFormat` + `AMediaCodec*` 实例 | 在 `vaCreateContext` 时配置宽、高、CSD（SPS/PPS/VPS）并调用 `AMediaCodec_configure` + `AMediaCodec_start`。 |
| **`VASurfaceID`** | `AHardwareBuffer` 或 `NV12` 线性内存块 | 每一个 `VASurface` 绑定一个输出帧索引（OutputBuffer Index）或关联的 `AHardwareBuffer` 句柄。 |
| **`VABufferID`** (`VASliceDataBufferType`) | `AMediaCodec_dequeueInputBuffer` + `getInputBuffer` | 将 VA-API 传入的 Slice 比特流（注意补全 Annex-B 起始码 `00 00 00 01`）拷贝进 InputBuffer 并 `queueInputBuffer`。 |
| **`vaEndPicture`** | 触发解码并轮询 `dequeueOutputBuffer` | 通知驱动当前帧的所有 Slice 已提交完毕，等待硬件产出解码帧。 |
| **`vaSyncSurface` / `vaPutSurface`** | 帧就绪等待 / 导出帧缓冲 | 阻塞直到对应 `VASurfaceID` 的 `AMediaCodec` 输出缓冲就绪；若用于渲染则导出给 X11/Wayland/EGL。 |

---

## 3. 零拷贝渲染链路（Zero-Copy Pipeline）—— 解决撕裂与高 CPU 占用

如果解码后的 NV12 像素数据通过 `memcpy` 拷回 CPU 内存再上传到 OpenGL/Vulkan 纹理，4K 60fps 下会产生巨大的内存带宽开销并诱发画面卡顿。

**标准零拷贝实现路径：**
1. **输出端绑定 `ANativeWindow` / `ImageReader`：**
   * 在 Android 端创建 `AImageReader_newWithUsage(..., AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE)`，获取其 `ANativeWindow*` 并传递给 `AMediaCodec_configure`。
2. **提取底层 `AHardwareBuffer`：**
   * 解码完成后调用 `AImageReader_acquireLatestImage` $\rightarrow$ `AImage_getHardwareBuffer` 获取硬件缓冲区句柄。
3. **跨进程传递与导入 Turnip / Zink：**
   * 通过 `AHardwareBuffer_sendHandleToUnixSocket`（底层基于 `SCM_RIGHTS` 传递 `dma-buf` 文件描述符）将缓冲区零拷贝发送给容器内的 VA-API 驱动。
   * 在 `vaExportSurfaceHandle`（实现 `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`）中直接返回该 `dma-buf` FD。
   * **结果：** Chromium、MPV（`--gpu-context=x11egl` 或 `waylandvk`）可直接通过 `EGL_EXT_image_dma_buf_import` 或 Turnip Vulkan 扩展直接采样硬件解码器输出的纹理，**全程 0 次 CPU 像素拷贝**。

---

## 4. `libva` 驱动核心骨架代码（`mediacodec_drv_video.c`）

以下为实现 VA-API 后端动态库（编译为 `mediacodec_drv_video.so` 并设置 `LIBVA_DRIVER_NAME=mediacodec`）的核心结构框架：

```c
#include <stdlib.h>
#include <string.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>

// 1. 驱动上下文数据结构
typedef struct {
    int socket_fd;          // 连接到宿主机 termux-vaapi-daemon 的套接字
    void *surface_table;    // VASurfaceID -> 远程/本地 Buffer 映射表
    void *context_table;    // VAContextID -> Codec 实例映射表
} mediacodec_driver_data_t;

// 2. 查询支持的编码格式 (Profiles)
static VAStatus mc_QueryConfigProfiles(
    VADriverContextP ctx,
    VAProfile *profile_list,
    int *num_profiles)
{
    int i = 0;
    profile_list[i++] = VAProfileH264Main;
    profile_list[i++] = VAProfileH264High;
    profile_list[i++] = VAProfileHEVCMain;
    profile_list[i++] = VAProfileHEVCMain10;
    profile_list[i++] = VAProfileVP9Profile0;
    profile_list[i++] = VAProfileAV1Profile0;
    *num_profiles = i;
    return VA_STATUS_SUCCESS;
}

// 3. 创建渲染表面 (VASurface)
static VAStatus mc_CreateSurfaces2(
    VADriverContextP ctx,
    unsigned int format,
    unsigned int width,
    unsigned int height,
    VASurfaceID *surfaces,
    unsigned int num_surfaces,
    VASurfaceAttrib *attrib_list,
    unsigned int num_attribs)
{
    mediacodec_driver_data_t *drv = (mediacodec_driver_data_t *)ctx->pDriverData;
    // TODO: 向宿主机守护进程申请 num_surfaces 个 AHardwareBuffer 槽位
    // 并分配对应的 VASurfaceID 填入 surfaces[]
    return VA_STATUS_SUCCESS;
}

// 4. 提交解码比特流并结束当前帧 (vaEndPicture)
static VAStatus mc_EndPicture(
    VADriverContextP ctx,
    VAContextID context)
{
    mediacodec_driver_data_t *drv = (mediacodec_driver_data_t *)ctx->pDriverData;
    // 1. 汇总当前帧收集到的 VAPictureParameterBuffer (SPS/PPS) 与 VASliceDataBuffer (NALU)
    // 2. 若缺少 Annex-B 起始码 (0x00000001)，在此处自动补全
    // 3. 发送至 AMediaCodec_queueInputBuffer() 并绑定目标 VASurfaceID
    return VA_STATUS_SUCCESS;
}

// 5. 导出 DMA-BUF 供 OpenGL/Vulkan 零拷贝渲染 (现代 MPV/Chromium 必需)
static VAStatus mc_ExportSurfaceHandle(
    VADriverContextP ctx,
    VASurfaceID surface_id,
    uint32_t mem_type,
    uint32_t flags,
    void *descriptor)
{
    if (!(mem_type & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }

    VADRMPRIMESurfaceDescriptor *desc = (VADRMPRIMESurfaceDescriptor *)descriptor;
    // TODO: 从宿主机接收对应 VASurfaceID 的 dma-buf fd
    // 填充 desc->fourcc = VA_FOURCC_NV12;
    // 填充 desc->objects[0].fd = received_dmabuf_fd;
    // 填充 desc->layers[0] 的 stride 与 offset
    return VA_STATUS_SUCCESS;
}

// 6. 释放驱动资源
static VAStatus mc_Terminate(VADriverContextP ctx)
{
    mediacodec_driver_data_t *drv = (mediacodec_driver_data_t *)ctx->pDriverData;
    if (drv) {
        // 关闭 socket 连接并释放资源
        free(drv);
        ctx->pDriverData = NULL;
    }
    return VA_STATUS_SUCCESS;
}

// 7. libva 强制入口符号：__vaDriverInit_<主版本>_<次版本>
__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_20(VADriverContextP ctx)
{
    struct VADriverVTable *vtable = ctx->vtable;

    ctx->max_profiles = 16;
    ctx->max_entrypoints = 4;
    ctx->max_attributes = 16;
    ctx->max_image_formats = 8;
    ctx->max_subpic_formats = 4;
    ctx->max_display_attributes = 4;
    ctx->str_vendor = "CELEFT termux-accel MediaCodec VA-API Driver";

    vtable->vaTerminate = mc_Terminate;
    vtable->vaQueryConfigProfiles = mc_QueryConfigProfiles;
    vtable->vaCreateSurfaces2 = mc_CreateSurfaces2;
    vtable->vaEndPicture = mc_EndPicture;
    vtable->vaExportSurfaceHandle = mc_ExportSurfaceHandle;
    // 其余必填回调：vaQueryConfigEntrypoints, vaCreateConfig, vaCreateContext,
    // vaBeginPicture, vaRenderPicture, vaSyncSurface, vaDeriveImage 等

    mediacodec_driver_data_t *drv = calloc(1, sizeof(mediacodec_driver_data_t));
    ctx->pDriverData = drv;

    return VA_STATUS_SUCCESS;
}
```

---

## 5. 落地开发避坑指南（工程实践重点）

在将此模块合入 `termux-accel` 时，有 4 个移动端特有的“深坑”需要提前处理：

1. **FFmpeg / VA-API 切片数据缺少起始码（Start Code）：**
   * VA-API 传递给驱动的 `VASliceDataBufferType` 往往是**裸 NALU 数据**（不带 `0x00000001`），而 Android `AMediaCodec` 严格要求输入为带起始码的 **Annex-B** 字节流。必须在 `vaRenderPicture` 阶段拼接 `00 00 00 01`，否则解码器会直接丢帧或报错 `MEDIA_ERROR_MALFORMED`。
2. **颜色格式（Color Format）对齐差异：**
   * 高通骁龙硬件解码器默认输出私有格式 `QOMX_COLOR_FormatYUV420PackedSemiPlanar32m`（带特定的 stride/slice-height 内存对齐，甚至带 UBWC 压缩），而联发科天玑可能输出 `OMX_MTK_COLOR_FormatYV12` 或 `COLOR_FormatYUV420Flexible`。
   * **对策：** 在配置 `AMediaFormat` 时强制指定 `KEY_COLOR_FORMAT = 2135033992`（`COLOR_FormatYUV420Flexible`），并通过 `AMediaFormat` 读取实际输出的 `stride` 和 `slice-height` 填入 `VADRMPRIMESurfaceDescriptor`。
3. **B 帧重排（PTS/DTS 乱序）与异步生命周期：**
   * H.264 High / HEVC 包含 B 帧时，`AMediaCodec` 的输入帧顺序（解码顺序 DTS）与输出帧顺序（显示顺序 PTS）不一致。必须用 `presentationTimeUs` 作为唯一 Key 建立 `VASurfaceID` 映射表，不能假设先进先出（FIFO）。
4. **集成进 `termux-accel` 的环境变量：**
   * 编译部署后，在你的启动脚本中追加以下变量即可自动生效：
     ```bash
     export LIBVA_DRIVERS_PATH=/usr/lib/dri
     export LIBVA_DRIVER_NAME=mediacodec
     export MOZ_X11_EGL=1 # 开启 Firefox/Chromium VA-API 硬解
     ```