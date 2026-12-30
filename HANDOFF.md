# termux-accel 交接说明

> 重写于 2026-12-30 · 2026-12-31 更新 VA-API Phase 1/3 实测状态 · 分支 `debug/ffmpeg-syncsurface-stall`
> 旧版 HANDOFF（2026-09-30，协议 v2 刚完成时）的状态描述已全部过期，已由本文件取代。
> 完整历史与诊断过程见 `doc/TERMUX-ACCEL.md`；使用者操作手册见 `使用文档.md`。

---

## 0. 一句话状态

**解码（5 种编码）与编码（H.264）都已在真机跑通并实测；唯一实质阻塞是
dma-buf / DRM PRIME 导出——它让 Chrome 选得中 `VaapiVideoDecoder` 却无法真正
硬解播放，也让零拷贝渲染管线无法开始。**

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

注意：2K/4K 必须设 `TVA_VA_SLOT_BYTES=13000000`（默认槽 3.1 MB 装不下 4K 帧）；
`DISPLAY` 必须是实际存在 X server 的那个（本机 X0 可用）。

### 1.2 ffmpeg VA-API 解码路径（本次复跑，以 `TVA_VA_DEBUG=1` 的 `stored frame` 计数判定）

| 编码 | 环境变量 | stored 帧数 |
|---|---|---|
| H.264 720p | 仅 `TVA_VA_PS_FILE=testdata/h264_baseline.h264`（无需 `SPS_SYNTH`）；或仅 `TVA_VA_PS_L0=2` | 90 / 90 |
| H.264 720p 无 env | 无 | 0（fail-closed `l0_default_unavailable`，粘性 fail-fast） |
| HEVC 2K / 4K / 720p | 仅 `TVA_VA_PS_FILE=<对应 .h265>`；无 env 为 0（`reason=ps_unavailable` 立即拒） | 30 / 30 / 90 |
| AV1 2K / 4K 真实 | 仅 `TVA_VA_PS_FILE=<对应 ivf>`（AV1 无 env 为 0） | 30 / 60 |
| VP8 / VP9 | 无 | 90 / 90 |

**2026-12-31 其它实测补充**：
- `make -C vaapi check-coverage`（无需 daemon）：`69 PASS, 0 FAIL, 0 UNIMPL, 2 UNSUPP`
  （非 MF 入口不再返回 `UNIMPLEMENTED`；MF 按 `va.h` 规范保留 `UNIMPLEMENTED` 并验证通过；
  2 个 `UNSUPP` 是 `ExportSurfaceHandle`/`AcquireBufferHandle` 的 `UNSUPPORTED_MEMORY_TYPE`）。
- 最小 VPP（`VAProfileNone`/`VAEntrypointVideoProc`、NV12 缩放/裁剪/背景填充）像素级验证通过：
  纯 VPP `scale_vaapi=640:360` 30/30 帧（MAD 0.46–0.48）；H.264 硬解→VPP→下载 90/90 帧
  （mean MAD 0.453）。纯解码下载（`hwdownload`，`-hwaccel_output_format vaapi`）H.264 与 VP9
  各 90 帧与软解 `luma MAD = 0.00` 逐像素一致。
- 新增本地 API：`Lock/UnlockSurface`、`SyncSurface2`、`SyncBuffer`、`vaCopy`、`vaPutSurface`(X11)、
  `Get/PutImage` 修正、display/subpicture/CreateBuffer2/QueryProcessingRate 明确规范码。

判定纪律：**不看 ffmpeg exit code，不看 `frame=`**——软解回落也会给 0 帧。
AV1 输入不要再强制 `-f av1`，按 `使用文档.md` §7.2 的命令直接 `-i <ivf>`。

### 1.3 Chrome 路径（2026-12-27/30，见 `使用文档.md` §7.3）

- `scripts/chrome-tva.sh` + `tools/drm_shim_tva.c` 已能让 Chrome 加载 tva 驱动并
  选中 `VaapiVideoDecoder`（about:gpu 列出 9 个 profile）。
- `vaQueryConfigAttributes` 已返回 `VAConfigAttribRTFormat`（Chrome 否则丢弃全部 profile）。
- **播放仍然回退软解**：`VaapiVideoDecoder::CreateFrame()` 调用
  `vaExportSurfaceHandle`，`tva_ExportSurfaceHandle` 目前返回
  `VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE`（不再返回 `UNIMPLEMENTED`，但没有真实 dma-buf fd
  同样无法创建 NativePixmap）。接入真实 dma-buf fd 导出仍是下一步 P0（Phase 2）。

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

### P0 —— dma-buf / DRM PRIME 导出（唯一实质阻塞）

> 实验性脚手架已就位（2026-12-30）：`include/tva.h` 的 `tva_hw_frame_desc_t`、
> `include/accel.h` 的 `accel_mk_ops_t` 与 UMM API、`src/accel_umm.c` 的 UBO
> 注册表/引用计数/断连回收、`acceld --umm-stats`、`tests/accel_umm_test.c`
> （`make test-umm`）。详细边界见 `doc/MICROKERNEL-EXPERIMENT.md`。
> 尚未完成的是 fd 线上传输与 VDEC→AHardwareBuffer 的真实对接。

依赖顺序（详细见 `doc/VIDEOPIPE-DESIGN.md`）：

1. **D1 原生侧 AHB 探测**：`tools/ahbprobe.c` 已有并在 `build-ndk/ahbprobe` 编好，
   但**从未在原生侧跑过一次**。在 Termux 原生侧执行，确认
   `allocate → lock/unlock → sendHandleToUnixSocket → 收 fd → mmap` 成立。
2. **D2 fd 下发 ABI**：现有握手只传 memfd/eventfd 三个 fd。需拍板：扩 ABI
   （注意版本协商纪律，见 `include/accel.h` 的 `_Static_assert` 约束）还是另开
   socket。`dma_heap/*` 在容器内写打开被 SELinux 拒绝，所以只能由原生侧代分配。
3. **D3 驱动导出**：实现 `tva_ExportSurfaceHandle`（`vaapi/tva_va.c`），
   对 `VA_EXPORT_SURFACE_READ_ONLY` + `DRM_PRIME_2` 返回符合 libva 结构的
   `VADRMPRIMESurfaceDescriptor`（fd、fourcc、stride、offset、size）。
4. **D4 应用 import 验证**：mpv / ffmpeg `hwdownload` / Chrome 能读到非零画面。
5. 前提挑战：MediaCodec 当前是 ByteBuffer 输出 + daemon 写 memfd 环；
   真正零拷贝还需要输出改接 Surface/ImageReader。先决定 D4 的验收范围（"可导出 fd"
   还是"真零拷贝"）。

### P1 —— 正确性与覆盖边界

| 项 | 现状 |
|---|---|
| fence | `fence` 字段恒 0 占位；零拷贝后必须补，否则可能读到半帧 |
| 参数集/码流边界 | AV1：每 TU 恰显示一帧、不支持 hidden-only TU、一次 context 只解析一次 IVF；HEVC：tiles / SPS 级 RPS 表等合成器表达不了的流退回原始 PS 透传；VP8 的 ffmpeg 路径依赖重建帧前缀；不支持 4K 以上 |
| AV1 合成器 | `tva_av1_obu.c` / `tva_av1_frame.c` 已独立测试但未接入驱动（VA-API 不提供 `refresh_frame_flags` / `RefOrderHint` 等字段） |
| slice header parser | **已实现并接入驱动**：提供 `pps_id` 与 `override=1` 时的精确 L0/L1；`override=0` 且 VA l0=0 的 PPS 默认 L0 在 VA-API 下结构性不可得，仍 fail-closed |
| H.264/HEVC/AV1 无 env ffmpeg | H.264 默认自动恢复参数集（in-band SPS/PPS 直通）；`override=0` L0=0 未知、HEVC extras、AV1 序列字段仍按红线 fail-closed（见 `doc/VAAPI-FULL-AND-VKVIDEO-DESIGN.md` Phase 1） |
| VPP / 驱动 API 覆盖 | 最小 VPP（NV12 缩放/裁剪/背景填充）与本地 surface/copy/lock/sync/PutSurface 已实现；非 MF 入口 0 个 `UNIMPLEMENTED`；VPP 附加滤镜与 dma-buf 导出未实现 |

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
│   └── Makefile               all / smoke / check-vaapi / test-slice-conflict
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
