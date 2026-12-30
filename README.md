# termux-accel

让 Linux 容器（PRoot / chroot）里的标准 VA-API 应用（ffmpeg、mpv 等）透明使用
Android 的硬件编解码器（MediaCodec），不需要 root，容器侧也不打开任何设备节点。

```
[容器 · glibc]                           [Termux 原生 · Bionic]
ffmpeg / mpv / 任意 VA-API 应用
        │
   libva → tva_drv_video.so
        │  Unix socket + memfd 双环 + eventfd（SCM_RIGHTS 一次性握手）
        └───────────────────────────────→  acceld（NDK 交叉编译）
                                              └→ MediaCodec（NDK）
```

- **容器侧**：`vaapi/tva_drv_video.so` —— VA-API 驱动（解码 + 编码）。
- **原生侧**：`build-ndk/acceld` —— 守护进程，所有 MediaCodec 调用都在这里发生。
- **IPC**：`include/tva.h` / `include/accel.h`，双环（上行提交 / 下行结果）+
  `seq` 配对 + eventfd 唤醒。

## 当前状态（2026-12-30，分支 `debug/ffmpeg-syncsurface-stall`）

解码与编码主链路均已在真机（vivo V2352A / 高通 SM8635 / Android 14）验证：

| 能力 | 状态 |
|---|---|
| H.264 / HEVC / AV1 / VP8 / VP9 解码（smoke + ffmpeg VA-API） | ✅ 实测通过 |
| H.264 编码（`tva_va_enc_smoke` + 独立 ffmpeg 解码回读） | ✅ 实测通过 |
| 守护进程 / IPC / 版本协商 / 生命周期脚本 / harness | ✅ 已验证 |
| Chrome 加载 tva 驱动并选中 `VaapiVideoDecoder` | ✅ 已打通（`scripts/chrome-tva.sh`） |
| Chrome 真正硬解播放（`vaExportSurfaceHandle` / dma-buf 导出） | ❌ **未实现**，当前回退软解 |
| fence / 零拷贝渲染管线（videopipe） | ❌ 仅设计稿（`doc/VIDEOPIPE-DESIGN.md`） |
| 微内核实验性脚手架（UMM/UBO 注册表 + 断连回收 + 单测） | 🧪 已加入（`doc/MICROKERNEL-EXPERIMENT.md`） |

**唯一的实质阻塞是 dma-buf / DRM PRIME 导出**，其余是已登记的覆盖边界与性能项。
细节见 `HANDOFF.md`（现状交接）与 `NEXT-AGENT.md`（下一轮任务书）。

**先读 [使用文档.md](使用文档.md)**：构建、守护进程参数、每种编码的 ffmpeg 命令、
环境变量、故障排查、已知限制。

## 快速验证

```sh
# 驱动与离线单元测试（无需设备）
make -C vaapi all
make -C vaapi check-vaapi
make -C vaapi check-coverage   # VA-API 入口覆盖审计（需 DISPLAY，无需 daemon）

# 需要：acceld 在 Termux 原生侧运行，容器内 DISPLAY 可用
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva
export DISPLAY=:0 TVA_VA_SLOT_BYTES=13000000
vaapi/tva_va_smoke testdata/h264_baseline.h264 1280 720 h264
vaapi/tva_va_smoke samples/real_av1_4k_60f.ivf 3840 2160 av1
```

## 文档

| 文件 | 内容 |
|---|---|
| `使用文档.md` | 面向使用者的完整操作手册（能力矩阵、构建、命令、排障） |
| `HANDOFF.md` | 现状交接：已验证项、架构约束、剩余工作 |
| `NEXT-AGENT.md` | 给下一位接手者的任务书（dma-buf 导出等） |
| `doc/TERMUX-ACCEL.md` | 完整开发与诊断记录（第 8 章起为历史章节） |
| `doc/VIDEOPIPE-DESIGN.md` | 零拷贝渲染管线设想与依赖顺序 |
| `doc/MICROKERNEL-EXPERIMENT.md` | 微内核实验性功能：UMM/UBO 注册表与客户端断连回收 |
| `doc/CONFIG-DESIGN.md` | 启动简化与 `acceld.conf` 配置文件设计 |
| `doc/VAAPI-FULL-AND-VKVIDEO-DESIGN.md` | 完整 VA-API 模拟与 Vulkan Video 演进方案 |
| `doc/CODEC-SYNTH-TASK.md` | 参数集合成器的历史任务简报 |

## 目录

| 路径 | 内容 |
|---|---|
| `include/` | `tva.h`（双环 / fd 握手）、`accel.h`（后端抽象 / wire ABI） |
| `src/` | `acceld.c`、`backend_mediacodec.c`（解码）、`backend_mediacodec_enc.c`（编码）、`tva.c`、`accel.c`、`probe.c`、`client.c` |
| `vaapi/` | 容器侧驱动、参数集合成器、smoke 工具与 7 套离线单测 |
| `tools/` | `mcprobe.c`、`ahbprobe.c`、`drm_shim_tva.c` |
| `scripts/` | `build-ndk.sh`、`gen-test-streams.sh`、`bench-vaapi.sh`、`chrome-tva.sh`、生命周期脚本等 |
| `samples/` | 真实 AV1 4K 视频样本 |

License: MIT.
