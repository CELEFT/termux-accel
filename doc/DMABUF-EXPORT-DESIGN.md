# Phase 2：dma-buf / DRM PRIME 导出设计（MVP）

> 状态：**MVP 已实现并真机验证（2026-12-31）**；`vaAcquireBufferHandle`、fence 与端到端零拷贝/Chrome 实播仍未做 · 2026-12-31
> 关联：`doc/VAAPI-FULL-AND-VKVIDEO-DESIGN.md` Phase 2、`doc/VIDEOPIPE-DESIGN.md` D1-D4、
> `NEXT-AGENT.md` P0、`HANDOFF.md` §3。

## 1. 目标与范围决断

解决唯一实质阻塞：Chrome `VaapiVideoDecoder::CreateFrame()` 调
`vaExportSurfaceHandle(DRM_PRIME_2)` 需要真实 dma-buf fd，当前驱动 surface 是
进程内 `malloc`，只能返回 `UNSUPPORTED_MEMORY_TYPE`。

**本期范围（D4 验收口径）**：`vaExportSurfaceHandle` 返回有效 dma-buf fd 与正确
的 fourcc/stride/offset/size/modifier，且导出 fd 被另一进程/指针视图 mmap 后能读到
正确画面（含解码/VPP 写入结果）。**不是端到端零拷贝**：MediaCodec 仍是 ByteBuffer
输出，daemon 写环、驱动再拷入 dma-buf 后备的 surface；把 MediaCodec 输出改接
Surface/ImageReader 是后续独立大改（见 `doc/VIDEOPIPE-DESIGN.md` §5）。

`vaAcquireBufferHandle`（对 VABufferID 的 dma-buf 句柄）不在本期范围，继续返回
`UNSUPPORTED_MEMORY_TYPE`。fence 仍为 0（CPU 同步完成）：只要在 `vaSyncSurface`
返回之后导出，dma-buf 内容已由 CPU 写完整，本期不引入 sync_file。

## 2. D1 原生侧实测结论（2026-12-31）

`tools/ahbprobe.c` 编译为 `build-ndk/ahbprobe` 后，在 **Termux 原生侧** 通过临时
runit 服务执行（PRoot 内运行仍会 `gralloc-mapper is missing` → SIGABRT 134）：

```
allocate: rc=0
describe: 64x64 layers=1 format=1 stride=64 usage=0x133
lock(write): rc=0 ptr=ok
unlock: rc=0
sendHandleToUnixSocket: rc=0
recvmsg: n=1 fd=12
fd target: /dmabuf:qcom,system
mmap(fd): ok
exit=0
```

另外用扩展探针在原生侧测了 `AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420`（0x23）：
`1300x730` 分配成功，`stride=1344`（64 对齐），`lockPlanes` 给出 3 个 plane：
Y offset 0 / rowStride 1344 / pixelStride 1；UV 半平面基址 offset
`1032192 = 1344 * 768`（768 = 730 向上 64 对齐），UV rowStride 1344、
pixelStride 2；dma-buf `fstat.st_size = 1548288 = 1344 * 768 * 3 / 2`；
fd target `/dmabuf:qcom,system`，mmap 可读写。`1920x1080` 同理：
stride 1920，UV offset `1920 * 1088`，size `3194880`。
`BLOB` 格式在该设备返回 `-EINVAL`，所以使用 Y8Cb8Cr8_420。

结论：原生侧 `AHardwareBuffer_allocate → sendHandleToUnixSocket → recvmsg 收 fd →
mmap` 成立，dma-buf 由 native daemon 分配、经 `SCM_RIGHTS` 下发到容器侧驱动这条路可行。

## 3. 架构与数据流

```
容器侧 VA driver (glibc)                      Termux 原生侧 acceld (bionic)
─────────────────────────                      ─────────────────────────────
vaCreateSurfaces / link open
  │ 需要 dma-buf 时
  ├─ session socket: tva_ctl_alloc_req ──────▶ 会话循环 ctl_service()
  │                                              AHardwareBuffer_allocate(NV12)
  │                                              lockPlanes 取 stride/uv_offset
  │                                              socketpair + sendHandleToUnixSocket
  │                                              recvmsg 得到 dmabuf fd + fstat size
  ◀──────────── tva_ctl_alloc_resp + N fds ──── sendmsg(SCM_RIGHTS)
  ├─ mmap(fd) 作为 surface 后备内存
  │
解码输出: daemon 写 memfd 环 → 驱动拷入 surface->mem (= mmap 的 dma-buf)
VPP:      本地 CPU 读写同一 mmap
vaExportSurfaceHandle: dup surface 的 dmabuf fd 填 VADRMPRIMESurfaceDescriptor
```

surface 的 `mem` 仍是普通指针，所有解码存储、VPP、GetImage/PutImage、LockSurface、
Copy、PutSurface 都无需区分后端；只把 UV 平面偏移从隐含的
`stride * height` 显式化为 `s->uv_off`。

## 4. 协议：能力位 + 会话 socket 控制消息

不改 `accel_hello` / `accel_reply` / `tva_handoff_meta` 的布局，不升协议版本：
旧驱动忽略新能力位；新驱动在能力位缺失时完全不发控制消息，继续 malloc 路径。

- `include/accel.h` 新增 `ACCEL_CAP_DMABUF 0x00000008u`。
  daemon 编译带 AHB 支持时在 reply.caps 中置位；host/无 AHB 构建不置位。
- 复用握手后仍保持打开的会话 socket（daemon 会话循环原本只 `peer_closed` 窥探，
  现在额外非阻塞读取控制请求）。
- `include/tva.h` 新增固定宽度结构（`_Static_assert` 钉住大小）：

```c
#define TVA_CTL_MAGIC   0x54444354u  /* 'T','D','C','T' */
#define TVA_CTL_OP_ALLOC 1u
#define TVA_CTL_MAX_FDS  16u

struct tva_ctl_alloc_req {   /* 32 B */
    uint32_t magic, op;
    uint32_t width, height;  /* 可见尺寸，偶数 */
    uint32_t fourcc;         /* DRM_FORMAT_NV12 == VA_FOURCC_NV12 */
    uint32_t count;          /* 1..TVA_CTL_MAX_FDS */
    uint32_t _rsvd[2];
};

struct tva_ctl_alloc_resp {  /* 32 B，后跟 count 个 SCM_RIGHTS fd */
    uint32_t magic, status;  /* status: 0 成功，否则 errno 正值/非 0 */
    uint32_t count;          /* 随 resp 附带的 fd 数 */
    uint32_t stride;         /* luma 行字节数 */
    uint32_t uv_offset;      /* UV 半平面起始字节偏移 */
    uint32_t size;           /* dma-buf 总字节数（fstat） */
    uint32_t alloc_h;        /* 分配高度（诊断） */
    uint32_t _rsvd;
};
```

- 客户端 `tva_va_link_alloc_dmabufs()`（`tva_link.c`，唯一碰 socket 的驱动文件）：
  写固定请求，`recvmsg` 同时读 resp 与 cmsg fd（`MSG_CMSG_CLOEXEC`）；校验
  magic/status/count，任何错误都关闭已收到的 fd 并返回失败。
- 服务端 `src/accel_dmabuf.c`：
  - `accel_dmabuf_available()` 返回是否编译了 AHB 支持；
  - `accel_dmabuf_alloc(w,h,fourcc,&info,&fd)`：分配
    `AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420`，usage
    `CPU_READ_OFTEN|CPU_WRITE_OFTEN|GPU_SAMPLED_IMAGE`；`lockPlanes` 取实际
    stride / UV offset（取 pixelStride==2 的两个 plane 偏移的较小者，验证为偶数且
    与 Y rowStride 一致），unlock；内部 socketpair 用
    `AHardwareBuffer_sendHandleToUnixSocket` 取原生 dmabuf fd，`fstat` 取 size；
    发完后关闭内部 fd 与 AHB 引用（导出的 fd 保持 dma-buf 引用）。
  - 校验：偶数宽高、0 < w,h <= 8192、count <= 16、所有子分配同几何；
    失败释放已分配对象并返回非 0 status。
- 会话循环在 `pump_*` 前后各调一次 `ctl_service()`；请求可能分多次到达，按
  `ctl_have` 累积到 32 字节再处理；`tva_wait(..., 50)` 的 50ms 轮询给出上限延迟，
  控制路径不在热路径。会话断连清理无需额外 UMM 记录（fd 已由客户端持有，
  daemon 不保留引用）。
- 公平性/兼容：旧 daemon 无 CAP_DMABUF → 新驱动不请求；新 daemon 对旧驱动不主动
  发任何东西。

## 5. 驱动 surface 后备与布局

`struct tva_va_surface` 增加：
- `size_t uv_off;`——UV 平面起始偏移（malloc 路径 = `stride * height`，与旧布局完全一致；
  dma-buf 路径来自 AHB `lockPlanes`，例如 1300x730 为 `stride * 768`）。
- `size_t map_len;`、`int dmabuf_fd;`（-1 表示 malloc）、`uint32_t dmabuf_size;`。
- `s->bytes` 保持“逻辑可见字节数”=`uv_off + stride * (height/2)`；dma-buf 容量校验
  `bytes <= dmabuf_size`。

分配策略：
1. `surf_alloc_mem()` 先按原方式 calloc（保证无 daemon/测试环境零变化）。
2. 仅当 `d->link.ch != NULL` 且 `caps & ACCEL_CAP_DMABUF` 且 `TVA_VA_DMABUF != "0"`
   时，把一批同尺寸 surface 通过一次控制请求升级为 dma-buf：`mmap(fd)`，
   校验 stride/pitch、uv_offset、size 后，把旧 CPI 数据按行拷入新映射（UV 用各自
   uv_off），`munmap/free` 旧内存，更新 stride/uv_off/bytes/map_len/fd。
3. 不在 `vaCreateSurfaces` 主动打开链路（否则会在编码应用里错误地先建 decoder 会话）。
   链路因首次真正解码/编码建立后，`link_of()` 在返回前升级所有已存在 surface；
   之后新建的 surface 在 `make_surfaces()` 里若链路已开则直接升级。
4. `vaExportSurfaceHandle` 时若 surface 还不是 dma-buf：若链路已开则尝试升级；
   若链路未开且不存在编码 context，则尝试以 DECODE 建立链路并升级（覆盖 VPP/本地
   surface 导出）；仍失败则返回 `UNSUPPORTED_MEMORY_TYPE`（无 daemon 时与旧行为一致）。
5. 清理统一走 `surf_free_mem()`：dma-buf 则 `munmap(map_len) + close(fd)`，否则 `free`。
   覆盖 `DestroySurfaces`、`Terminate`、`make_surfaces` 失败回滚。

所有 UV 偏移计算改用 `s->uv_off`：`surf_store_frame`、`DeriveImage` offsets[1]、
`LockSurface` chroma_u/v_offset、`SetSurfaceAttributes`、`GetImage/PutImage`、
`nv12_copy_surface`、`vpp_end_picture`、`PutSurface`。

## 6. `vaExportSurfaceHandle` 语义

- `mem_type` 仅支持 `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`，其余返回
  `UNSUPPORTED_MEMORY_TYPE`；surface 无效返回 `INVALID_SURFACE`；descriptor 为空返回
  `INVALID_PARAMETER`；同时设 `SEPARATE_LAYERS|COMPOSED_LAYERS` 返回 `INVALID_PARAMETER`。
- 无 dma-buf 后备（无 daemon/旧 daemon/升级失败/`TVA_VA_DMABUF=0`）返回
  `UNSUPPORTED_MEMORY_TYPE`，不返回假 fd。
- 成功后填 `VADRMPRIMESurfaceDescriptor`（`va_drmcommon.h`），`memset` 清零：
  - `fourcc = VA_FOURCC_NV12`，`width/height` 为 surface 可见尺寸；
  - `objects[0].fd = dup_cloexec(s->dmabuf_fd)`（调用方负责 close）；
    `objects[0].size = s->dmabuf_size`；`drm_format_modifier = 0`（线性）；
    `num_objects = 1`（NV12 两平面在同一 dma-buf 对象内）。
  - `SEPARATE_LAYERS`（默认/显式）：`num_layers=2`；
    layer0 `DRM_FORMAT_R8`，offset 0，pitch stride；
    layer1 `DRM_FORMAT_GR88`，offset `s->uv_off`，pitch stride；各 1 plane，
    `object_index[0]=0`。
  - `COMPOSED_LAYERS`：`num_layers=1`，`DRM_FORMAT_NV12`，`num_planes=2`，
    offsets `{0, s->uv_off}`，pitches `{stride, stride}`，`object_index={0,0}`。
- 方向位（READ_ONLY/WRITE_ONLY/READ_WRITE）只作导出提示，不改变 fd；导出不做事后同步。

## 7. 测试与验收

1. 离线：`make check`、`make -C vaapi check-vaapi`、`make syntax-backends` 全过；
   `check-coverage` 仍 `69 PASS, 0 FAIL, 0 UNIMPL, 2 UNSUPP`（无 daemon 时导出仍 UNSUPP）。
2. 新增设备测试 `vaapi/tva_va_export_test.c`（`make -C vaapi check-export`，需 daemon +
   AHB + X display）：
   - 用 1300x730（宽 64 对齐、高非 64 对齐）surface，通过 `LockSurface` 写入 Y/UV
     图案，验证 `uv_off`/stride 与实际 dma-buf 一致；
   - `vaExportSurfaceHandle` 分别用 SEPARATE/COMPOSED 导出，校验 fourcc、尺寸、
     objects/layers、fd target 为 `/dmabuf:*`、fstat 大小与描述一致、fd 带 CLOEXEC；
   - mmap 导出的 fd（独立映射）验证 Y/UV 字节逐字节等于写入图案；
   - VPP 1:1/缩放写入后导出 fd 读到 VPP 输出像素（证明写入直达 dma-buf）；
   - 负向：非法 surface/descriptor/mem_type/双 layer 标志的错误码；
   - `TVA_VA_DMABUF=0` 单独跑同一二进制，导出应返回 UNSUPPORTED_MEMORY_TYPE。
3. 真机回归：NDK 重编 daemon 并在 Termux 原生侧重启；串行跑 smoke 11 路解码 +
   H.264 编码 smoke、ffmpeg 帧数矩阵、H.264/VP9 纯解码 `luma MAD=0.00`、
   H.264 硬解→VPP→hwdownload MAD、mpv `vaapi-copy`。dma-buf 路径下 720p 的
   `uv_off = stride * 768` 与旧 `stride * 720` 不同，MAD=0.00 直接验证布局迁移正确。
4. 文档同步：`VAAPI-FULL-AND-VKVIDEO-DESIGN.md`、`HANDOFF.md`、`NEXT-AGENT.md`、
   `使用文档.md`（`TVA_VA_DMABUF`、`check-export`）、`doc/TERMUX-ACCEL.md` 状态注。

## 8. 实施结果（2026-12-31 真机实测）

环境：vivo V2352A / 高通 SM8635 / Android 14，容器 Debian 13 PRoot，原生 daemon 以
`HAVE_AHB` NDK 重建后重启（`accel_reply.caps` 带 `ACCEL_CAP_DMABUF`）。

| 验证 | 结果 |
|---|---|
| `make -C vaapi check-export`（1300×730，高度非 64 对齐） | **28 PASS, 0 FAIL** |
| 同上，`TVA_VA_DMABUF=0` | **1 PASS, 0 FAIL**（返回 `UNSUPPORTED_MEMORY_TYPE`） |
| `make -C vaapi check-coverage`（有 daemon） | **70 PASS, 0 FAIL, 0 UNIMPL, 1 UNSUPP**（仅 `vaAcquireBufferHandle`） |
| 无 daemon `check-coverage` | `69 PASS, 0 FAIL, 0 UNIMPL, 2 UNSUPP`（导出返回 `UNSUPPORTED_MEMORY_TYPE`） |
| 串行 ffmpeg 帧数（H.264 带 PS_FILE / HEVC 2K / HEVC 4K / AV1 2K / AV1 4K / VP8 / VP9） | 90 / 30 / 30 / 30 / 60 / 90 / 90，全部符合期望 |
| 无 env H.264 / HEVC | 0 帧（fail-closed 不变） |
| H.264 / VP9 纯解码 `hwdownload` vs 软解（90 帧，dma-buf 路径） | 整帧 **MAD = 0.0000，max = 0** |
| H.264 硬解 → `scale_vaapi=640:360` → `hwdownload` vs 软解双线性（90 帧） | **luma mean MAD = 0.4535**，max-frame 0.4712（与旧路径一致；720p `uv_off = stride * 768` 正确） |
| smoke 11 路解码 + H.264 编码 smoke | 全 PASS（编码 10/10） |
| mpv `--hwdec=vaapi-copy`（30 请求帧） | 报告 `Using hardware decoding (vaapi-copy)`，驱动侧 32 条 `stored frame` |
| `check-export` fd 检查 | fd target `/dmabuf:*`、`FD_CLOEXEC`、fstat 大小与描述符一致、独立 mmap 与 VPP 输出逐字节一致 |

实测布局：720p `stride=1280, uv_off=983040 (= 1280*768), size=1474560`；
4K `stride=3840, uv_off=8355840 (= 3840*2176), size=12533760`；1300×730
`stride=1344, uv_off=1344*768, size=1548288`。

**实现备注**：`AHardwareBuffer_allocate` 先尝试带 `GPU_SAMPLED_IMAGE` usage，失败时
回退 CPU-only usage；`lockPlanes` 报告的真实 plane offset/stride 由 daemon 回传，驱动校验
`uv_off >= stride*height` 且 `bytes <= fstat size` 后 `mmap`，并保留升级失败时的 malloc
后备。所有 NV12 平面偏移（解码落盘、DeriveImage/Get/PutImage、LockSurface、Copy、
VPP、PutSurface、编码帧 `uv_offset`）已改用 `s->uv_off`。

**尚未验证/未做**：真实 Chrome 播放（`VaapiVideoDecoder` 是否接受该线性 NV12 dma-buf）；
fence/sync_file；MediaCodec Surface/ImageReader 真零拷贝；`vaAcquireBufferHandle`。

## 9. 风险与后续

- 原生侧 AHB 分配每个 surface 一次，表面池创建时有一次控制往返（≤50ms 延迟/批）；
  surface 数量上限仍由驱动 256 个槽位约束。
- AHB dma-buf 由 Qualcomm system heap 分配，布局为线性 NV12（modifier 0）；
  是否被 Chrome 的渲染路径/gbm 接受需用真实 Chrome 播放验证（本轮至少验证导出 +
  独立 mmap 读取正确画面）。
- 真零拷贝需要 daemon 侧 MediaCodec 输出接 Surface/ImageReader 并把 AHB fd 直接
  作为 UBO 下发，属于后续阶段；fence 亦随之补齐。
