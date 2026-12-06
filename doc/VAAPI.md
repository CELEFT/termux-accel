# VA-API 桥（容器侧）

> 让容器里的**标准应用**（ffmpeg / mpv / Chromium）用 `-hwaccel vaapi` 直接跑，
> 由 Termux 侧的 daemon 落到 Android 的 MediaCodec。

```
应用  →  libva  →  tva_drv_video.so  →  [unix socket + memfd 双环]  →  acceld  →  MediaCodec
        容器内     本目录 (容器代码)         协议 v2                       Termux 侧   硬件
```

---

## 1. 为什么是一个独立驱动，而不是塞进 Mesa

参考项目 `lfdevs/termux-va` 把 VA 桥放进 **fork 的 Mesa**（`test/add-va-bridge` 分支）。
那要拖进整个图形栈，而容器这一侧实际上只做三件事：拆 NAL、走共享内存、回填像素。
libva 的驱动 ABI 是公开且很小的，直接实现它就不需要任何人先构建 Mesa。
本驱动**零 Mesa 依赖**，只用 `libva` + `libva-x11`。

## 2. 关键约束：这台设备上 **`/dev/dri` 不可用**

VA-API 惯例是 `vaGetDisplayDRM(open("/dev/dri/renderD128"))`。实测（vivo V2352A /
Android 14 / SELinux `untrusted_app_25`）：

| 操作 | 结果 |
|---|---|
| `open("/dev/dri/renderD128", O_RDWR)` | **EACCES** |
| `open("/dev/dri/renderD128", O_RDONLY)` | **EACCES** |
| `stat("/dev/dri/renderD128")` | **EACCES** |
| `readdir("/dev/dri")` | **EACCES** |
| `open("/dev/kgsl-3d0")` | OK |
| `vaGetDisplayDRM(fd_of_/dev/null)` | **NULL**（libva 校验 fd，绕不过去）|

**所以走 X11**：`vaGetDisplay(XDisplay)` 不需要 DRM fd。实测在容器内
`DISPLAY=:0` 时 `XOpenDisplay()` 成功、`vaGetDisplay()` 返回非 NULL。

> ⚠️ 本机环境变量 `DISPLAY=:2` 是**失效的**（X 服务器在 `:0`，`/tmp/.X11-unix/X0`）。
> `vainfo`/`ffmpeg` 报 "can't connect to X server" 时先查这个，别怀疑驱动。

代价：缓冲区管理全在普通进程内存里，每帧多一次拷贝。换来的是**能跑起来**。

## 3. 构建与使用

```sh
make -C vaapi            # 产出 vaapi/tva_drv_video.so（宿主编译器，不是 NDK）
make -C vaapi check      # 校验入口符号 + 用 vainfo 实际加载一次
make -C vaapi smoke      # 构建验收工具 tva_va_smoke
make -C vaapi install    # 装到 $(libdir)/dri
```

消费侧环境（写进 shell profile 或桌面启动器）：

```sh
export LIBVA_DRIVER_NAME=tva
export LIBVA_DRIVERS_PATH=/path/to/tva/vaapi     # 若未 install
export DISPLAY=:0
# export TVA_VA_SOCKET=/tmp/termux-accel/termux-accel.sock   # 可选覆盖
# export TVA_VA_DEBUG=1                                       # 驱动 trace
# export TVA_VA_SLOT_BYTES=12533760                           # 4K 需要放大下环
```

自检：

```sh
vainfo
#   vainfo: Driver version: termux-accel VAAPI bridge (MediaCodec)
#   VAProfileH264High : VAEntrypointVLD        ← 7 个 profile
ffmpeg -hwaccel vaapi -hwaccel_output_format vaapi -i clip.mp4 -f null -
```

## 4. 验收工具：`tva_va_smoke`

用**公开的 libva API**、按 ffmpeg 的顺序驱动一次解码（config → context →
surfaces → 每个 NAL 一张图 → `vaSyncSurface` → `vaDeriveImage` + `vaMapBuffer`
读回像素并算 luma 校验和）。它同时是唯一能看到链路建立的工具 ——
**驱动是惰性连接的**，`vainfo` 不碰 socket。

```sh
make -C vaapi smoke
DISPLAY=:0 LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva \
  vaapi/tva_va_smoke testdata/h264_baseline.h264 1280 720 h264
```

**判定标准是「读到帧」，不是「调用成功」**：所有 VA-API 调用都返回成功而一帧
不出，是可能的（daemon 收下每条提交、环保持一致、像素永远不来）。那种情况判
**FAIL**。实测：

| 场景 | 结果 |
|---|---|
| 无 daemon | 97/97 张图**明确失败**（不是静默） |
| daemon + `null` 后端 | 97/97 提交成功、daemon 侧 `97 results / 97 submissions`，但**读不到帧 → FAIL**，并提示需要 `vdec.mediacodec` |
| daemon + `vdec.mediacodec`（Termux 侧） | 期望 PASS —— **未验证**（见下） |

编码侧同理：`make -C vaapi smoke` 会一并构建 `tva_va_enc_smoke`，它先**流水式提交**
全部帧再收集（这才是编码器真实的驱动方式，也是唯一能压到上行背压与跨帧配对的形态）。

```sh
DISPLAY=:0 LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva \
  vaapi/tva_va_enc_smoke 10 1280 720
```

## 5. 为什么真实解码还没在这里跑通

MediaCodec 在**第一次取 buffer** 时会走 gralloc mapper HAL，而该 HAL 在
`/vendor/lib64/hw`；本 proot 只挂了 `--mount=/system --mount=/apex`，**没有 `/vendor`**，
于是 `libui.so` 直接 `LOG_ALWAYS_FATAL("gralloc-mapper is missing")` → SIGABRT。
实测 `create`/`configure`/`start` **全部返回 AMEDIA_OK**，然后进程就死了。

→ **真实解码必须在 Termux 原生侧验收**（那也是本项目的设计意图）。步骤：

```sh
# Termux 侧
export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec ./build-ndk/acceld -v &
# 容器侧
DISPLAY=:0 LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva \
  vaapi/tva_va_smoke testdata/h264_baseline.h264 1280 720 h264
```

## 6. 已实现 / 未实现

| | 状态 |
|---|---|
| 驱动加载、profile 枚举（`vainfo`） | ✅ 已验证 |
| `vaGetDisplay(X11)` 路径 | ✅ 已验证 |
| config / context / surfaces / buffers / image 全套 | ✅ 已验证（smoke 跑完 97/97） |
| 解码提交：按 NAL 拆分 + 背压重试 | ✅ 已验证（daemon 侧 98/98 配对） |
| `seq` 精确配对（B 帧重排序不错配） | ✅ 已实现 —— daemon 把 `seq` 当 `pts` 传下去再回收 |
| **编码 `VAEntrypointEncSlice`**（H.264 / HEVC） | ✅ 已实现；配置+帧提交与 daemon 精确配对（7/7） |
| **声明真实分辨率**（`ACCEL_KIND_DECCFG`，即 P0.1） | ✅ 已验证 —— 修掉"810×1440 静默出 0 帧" |
| 硬件解码产出真实帧 | ⚠️ **未验证**（需 Termux 侧，见 §5） |
| 编码产出真实码流 | ⚠️ **未验证**（同上） |
| dma-buf / `vaExportSurfaceHandle` / DRM PRIME | ❌ 明确返回 `UNIMPLEMENTED`（`dma_heap` 写打开全被拒） |
| 子画面 / 显示属性 / VPP | ❌ 桩函数，返回 `UNIMPLEMENTED` |

## 7. 两个方向的线上单元

| kind | 方向 | 载荷 | 为什么需要 |
|---|---|---|---|
| `ACCEL_KIND_DECCFG` | 上行 | `accel_dec_cfg`（codec + 宽高 + profile） | **P0.1**。MediaCodec 的自适应播放上限在 `configure()` 时就定死为 `max(w,1920)×max(h,1088)`；不声明真实尺寸，810×1440 竖屏片会**出 0 帧且不报任何错** |
| `ACCEL_KIND_ENCCFG` | 上行 | `accel_enc_cfg`（codec/宽高/码率/帧率/GOP/profile/level/RC） | hello 里没有这些；VA-API 客户端要到 `vaCreateConfig` 才知道码率和 profile，那时会话已经建好了。幂等：再发一次就是重配 |
| `ACCEL_KIND_ENCFRAME` | 上行 | `accel_enc_frame` + NV12 像素 | 带 `stride`，因为 64 字节对齐的 VA surface 和 128 对齐的 MediaCodec stride 不是一回事 |
| `ACCEL_KIND_ENCBITS` | 下行 | 裸码流（Annex-B） | 用 `seq` 配回产生它的那一帧输入 |

三个 kind 都从 `ACCEL_KIND_BACKEND` 起算，属于后端而非传输层，所以**不需要协议版本升级**：
会话的 `device` 已经决定了哪个后端会看到它们。

## 8. 三个容易踩的坑

1. **libva 要求 vtable 每一项都非 NULL**，缺一项就打印
   `No valid vtable entry for X` 并让 `vaInitialize` 返回错误 20 —— 它**不跳过**缺失项。
   所以 `tva_va_stubs.c` 是**生成**的（`gen-vtable-stubs.py`），签名取自
   `<va/va_backend.h>`，libva 升级后重跑即可。手抄 57 个签名迟早抄错。
2. **一次提交只能放一个 NAL**。daemon 的 MediaCodec 后端靠「第一条 NAL」判断
   这个提交是不是参数集；把 SPS+PPS+slice 打包成一条，整包会被当成参数集吞进 CSD，
   **解码出 0 帧且不报任何错**。
3. **背压重试必须熬过 daemon 的一个轮询周期**。`acceld` 从不 `tva_notify()`，
   它在 `tva_wait(..., 50)` 上按 50 ms 超时醒来。排空一次就立刻重试的驱动会永远
   看到「上行满」，实测表现为会话在**恰好一个环深（8 条）**后停住。
