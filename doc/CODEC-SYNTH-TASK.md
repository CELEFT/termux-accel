# 任务：为非 H.264 编码补齐参数集合成

> **状态（2026-12-30）**：本文件是 2026-12-06 的历史任务简报，其中目标已全部完成
> （HEVC 合成器接入驱动、AV1 走 `TVA_VA_PS_FILE=<IVF>` 的整 TU 路径、VP8 帧前缀重建、
> VP9 免改动）。当前状态以 `HANDOFF.md` / `使用文档.md` 为准。
> 基线：`debug/ffmpeg-syncsurface-stall`，HEAD `ce8d99a`
> 目标：让 `ffmpeg + VA-API` 路径能解 HEVC / AV1 / VP8 / VP9，而不只是 smoke 工具能解。

---

## 1. 问题一句话

ffmpeg 的 VA-API 解码器**只转发 slice，不转发参数集**。MediaCodec 没有参数集就不出帧。
H.264 已用"从 `VAPictureParameterBufferH264` 重建 SPS/PPS"解决；其余编码没有对应的合成器。

## 2. 用真实视频测出的证据

本机真实视频：YouTube 下载，**AV1 4K 30fps**。

| 路径 | 结果 |
|---|---|
| smoke（参数集来自码流） | **PASS，60/60，luma 48,507,687**（真实像素） |
| ffmpeg + VA-API | `declared: codec=4 3840x2160 profile=32` → `SyncSurface(1)` 超时，1 入队 0 出帧 |

**同一段视频、同一 daemon、同一驱动。** 差别只在参数集有没有到达解码器。

**硬件全都能解** —— smoke 已证明 AV1 4K、HEVC 4K 都是通的。缺的只是参数集这一层。

## 3. 要写什么

| 编码 | 需要合成 | 可从哪里取字段 |
|---|---|---|
| **HEVC** | VPS + SPS + PPS | `VAPictureParameterBufferHEVC`（内嵌 SPS/PPS 等价字段）、`VASliceParameterBufferHEVC` |
| **AV1** | sequence header OBU + frame header | `VADecPictureParameterBufferAV1`、`VADecSliceParameterBufferAV1` |
| **VP8** | keyframe header（10 字节） | `VAPictureParameterBufferVP8` |
| **VP9** | uncompressed header | `VAPictureParameterBufferVP9` |

## 4. H.264 的前车之鉴（照做能省很多轮）

H.264 合成器从写出来到能用，踩过这些坑，每一条都值得照抄做法：

1. **`ffprobe` 读纯 SPS 报 `width=0` 是假象** —— 文件里没有 picture，`missing picture in access unit` 是必然的。验证参数集必须拼一个真实 slice 再交给软解。
2. **VUI 有无与内容都不影响本设备**（逐组正向实验排除：aspect/overscan/video_signal/chroma_loc/timing/pic_struct/bitstream_restriction）。
3. **`constraint_set_flags` 与 `level_idc` 也不影响**（单字节变体 R0–R3 全部 90/90）。
4. **真正致命的是 PPS 的 `num_ref_idx_l0_default_active_minus1`** —— 真实流是 2，ffmpeg 经 VA-API 报 0，VA-API 不提供 `num_ref_idx_active_override_flag` 因此无法区分"真 0"与"未知"。L0=0 → 3 帧后停滞；L0=2 → 90/90。
5. **验证方式**：拿合成参数集拼真实 slice，用**软件 ffmpeg** 解，比对帧数与尺寸；不要用 `ffprobe` 读孤立参数集。

**推论**：新编码的合成器很可能也会遇到"某个 PPS/slice 默认值 VA-API 不给"的同类问题。设计时就应该**把每个字段的来源标出来**，缺失时 fail-closed 而不是补零。

## 5. 现有基础设施（可直接复用）

| 文件 | 内容 |
|---|---|
| `vaapi/tva_h264_sps.c` | bit writer、Exp-Golomb、防竞争字节、NAL 封装；失败原子性（写临时缓冲，成功才拷出） |
| `vaapi/tva_va.c` | `ps_load_file()`：参数集文件校验（NAL 边界、SPS/PPS 齐备、ID 关联、按内容判重/冲突） |
| `vaapi/tva_h264_pps_test.c` | `make -C vaapi test-pps`：期望值由**码流运行时解析**，不硬编码 |
| `scripts/extract-ps.py` | 从码流切出参数集，供对照验证 |

`bit writer` / `Exp-Golomb` / `防竞争字节` 都是编码无关的，HEVC/AV1 可以直接用。

## 6. 建议的推进顺序

**先 AV1**，理由：手上有真实失败样本（`/tmp/real_av1.ivf`，611 KB，4K，60 帧），smoke 已证明 60/60 可解，验证闭环最短。

1. 从 `VADecPictureParameterBufferAV1` 提取 sequence header 需要的字段（profile、level、bit depth、mono_chrome、subsampling、color config、frame size）
2. 生成 OBU_SEQUENCE_HEADER（OBU 头 + leb128 长度 + payload）
3. 用 smoke 路径同一份 IVF 做对照：把合成的 sequence header 拼在第一帧前，看是否仍 60/60
4. 接入 ffmpeg 路径，验证 `stored frame` ≥ 60

HEVC 其次（字段更多，但结构规整）；VP8/VP9 最后（国内内容少见）。

## 7. 验收标准

**不看 ffmpeg exit code，不看 `frame=N`**（软解回落也给这两个值）。必须看：

1. 驱动 `stored frame` 计数 ≥ 该视频帧数
2. daemon 侧 `oi>=0 && size>0` 的次数
3. `luma sum` 非零（真实像素）
4. 至少两次独立运行一致

## 8. 硬约束

- 不修改 IPC ABI（`include/accel.h`）
- 不修改 MediaCodec CSD 时序、AU merge、daemon scheduling
- 不补零、不猜测：字段缺失就 fail-closed 并打明确 reason
- 不把诊断开关（`TVA_VA_PS_L0` 之类）当作生产来源
- 不把 PRoot 内的失败当作原生结论
- 新增的参数集也必须能被 `ps_load_file()` 之类的校验接受，且可从真实码流对照

## 9. 当前状态对照表

| 编码 | smoke | ffmpeg | 合成器 |
|---|---|---|---|
| H.264 | ✅ 90/90 | ✅ 90/90（需 `TVA_VA_PS_FILE`——可指向视频文件，参数集须在前 1 MiB——或 `TVA_VA_PS_L0`） | **已完成** |
| HEVC | ✅ 30/30 | ❌ | **已实现**（VPS/SPS/PPS 与真实流逐字节一致），未接入驱动 |
| AV1 | ✅ 30/30、**真实视频 60/60** | ❌ **真实视频 0 帧** | **sequence header 已实现**（17 字节一致），未接入驱动 |
| VP8 / VP9 | 未测 | ❌ | 未实现 |

## 10. 如何验证你的合成器

**结论先行**：验收只认两个计数 —— 驱动日志里 `stored frame` 的行数，以及 daemon
日志里 `oi>=0 && size>0` 的次数。**不看** ffmpeg 的 exit code，也**不看** `frame=`：
软解回退同样给出 `exit 0` 和 `frame=60`，只有这两个计数能区分"解码器真的出帧"与
"ffmpeg 自己解了"。

以 `samples/real_av1_4k_60f.ivf`（AV1 Main，3840×2160，60 帧，真实内容）为例：

```sh
# 1) Termux 原生侧起 daemon（必须在原生侧；仓库路径按本机环境）
pkill -f build-ndk/acceld; sleep 1
TVA_MC_TRACE=1 TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec \
  build-ndk/acceld -v -t \
  > /data/data/com.termux/files/usr/tmp/acceld.log 2>&1 &

# 2) 容器侧跑 ffmpeg（合成器接在哪条路径，就打开哪个开关）
cd /home/CELEFT/dsh/qq/termux-accel
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
export TVA_VA_SLOT_BYTES=13000000        # 4K 一帧 12,441,600 B，下行槽要放得下

TVA_VA_DEBUG=1 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f ivf -i samples/real_av1_4k_60f.ivf -an -f null - \
       2> /tmp/ff-av1.log

# 3) 数两个计数，都应为 ≥ 60
grep -c 'stored frame' /tmp/ff-av1.log
grep -cE 'mc-out\] oi=[0-9]+ size=[1-9][0-9]*' \
     /data/data/com.termux/files/usr/tmp/acceld.log
```

**判读**（HEVC / VP9 同理，换 `-f`、尺寸和输入文件）：

| 现象 | 含义 |
|---|---|
| 两个计数都 ≥ 60 | 合成器接对了；再补 smoke 的 `luma sum` 非零与两次独立运行一致 |
| 驱动计数 0，且 `[tva-va]` 出现 `..._REFUSED: reason=` | 驱动在递交前就拒绝了：参数集不合法或字段不可得，按 reason 排查 |
| daemon 有 `queued`、`mc-out` 里没有 `size>0` 的行 | 输入到了但解码器不出帧，回 §4 查"哪个字段没给对" |
| daemon 出帧、驱动 `stored frame` 少于帧数 | 驱动侧 surface / SyncSurface 配对问题，不是合成器问题 |
| ffmpeg 有 `frame=60`，但驱动没有任何 `[tva-va]` 日志 | ffmpeg 回落软解，这次运行与 VA-API 无关；查 `-hwaccel*` 与 `LIBVA_DRIVERS_PATH` |

同一份文件的 smoke 路径是**对照**，不是验收：它用码流自带的参数集，证明硬件能解
这段内容。

```sh
vaapi/tva_va_smoke samples/real_av1_4k_60f.ivf 3840 2160 av1
# 期望：result PASS、60/60、luma sum 非零
```

AV1 的 ffmpeg 路径当前应为 0 帧（§9）。先把这个"0 帧基线"跑出来再改代码，
免得把环境或尺寸变化当成合成器的效果。


---

## 11. 三个合成器的共同结论（2026-12-06）

H.264、AV1、HEVC 三个合成器都已写出，且都能**与真实编码器的输出逐字节一致**：

| 编码 | 验证方式 | 结果 |
|---|---|---|
| H.264 | 与码流 PPS 对比 | `68cb83cb20` 一致 |
| AV1 | 与真实 4K 样本 sequence header 对比 | 17 字节一致 |
| HEVC | 与 4 个 x265 码流 VPS/SPS/PPS 对比 | 24/43/7 字节全一致 |

**但它们都还不能自动工作**，卡在同一处：**VA-API 不提供一部分字段**。

| 编码 | VA-API 缺少的字段数 | 典型例子 |
|---|---|---|
| H.264 | 1 组 | PPS 的 `num_ref_idx_l0_default_active_minus1` |
| AV1 | 12 组 | `seq_level_idx`、`seq_tier`、`enable_superres`… |
| HEVC | 40+ 项 | 整个 profile_tier_level、整个 VUI、三个参数集 id |

**这是本项目的核心结论**：硬件能解、传输正确、合成器也正确，
缺的是「这些值从哪来」—— 一个**设计决策**，不是实现工作量。

三条可选路线：

1. **由用户配置**（环境变量/配置文件声明 level、VUI 等）—— 最简单，但难用
2. **驱动自己嗅探码流**（像 `ps_load_file()` 那样扫参数集）—— 对 ffmpeg 路径不可行，因为参数集根本没传给驱动
3. **放弃逐字节复现，改 permissive**（只保证解码器能接受，不保证与原始一致）—— level 仍需配置，且可能解错

在做出选择前，三个合成器默认不启用，驱动行为不变。


---

## 12. HEVC 的另一条路：TVA_VA_PS_FILE 直取真实参数集（2026-12-27）

合成器缺 extras 的阻塞点没有解开，但 HEVC 用「不合成」的方式先打通了：
`TVA_VA_PS_FILE=<HEVC 文件>` 时，驱动扫描该文件里的 VPS(32)/SPS(33)/PPS(34)，
校验 NAL header 与 emulation prevention，拼成 Annex-B，在首个 slice 前作为 CSD
提交给 daemon（`vaapi/tva_va.c`：`ps_load_hevc_file()`，`tva_EndPicture`）。

真机结果（ffmpeg 9.1，`-init_hw_device vaapi=va::0 -hwaccel vaapi`）：

| 流 | stored frame |
|---|---|
| testdata/hevc_2k.h265 | 30 |
| testdata/hevc_4k.h265 | 30 |
| testdata/h265_main.h265 | 90 |

无 PS 文件时仍旧 0 帧（fail-closed），H.264 的两条路径（PS 文件 / 合成 + L0=2）
回归仍为 90/90。PS 文件扫描器只认识 VPS/SPS/PPS 三个 NAL 类型，不解析参数集语法。

AV1 仍然走不通：ffmpeg 的 VA-API AV1 路径只交 per-tile 数据（不含 frame header），
需要完整 AV1 frame header 合成器才能接 MediaCodec，本轮未做。


---

## 13. 本轮（2026-12-27）的其它进展

- **VP9**：ffmpeg VA-API 路径本来就通（stored frame 90），此前从未测过；已实测并记录。
- **VP8**：`tva_vp8_frame.c` 从 `VAPictureParameterBufferVP8` /
  `VASliceParameterBufferVP8` 重建 frame tag、key-frame 起始码与宽高，接入驱动后
  ffmpeg VP8 从 0 帧变为 90 帧（前缀/整帧 90 帧逐字节一致）；smoke 的整帧透传路径不变。
- **HEVC 合成器接入**：`tva_hevc_parse.c` 从 `TVA_VA_PS_FILE` 解析出 extras，
  驱动改为 parse → `tva_hevc_build_ps` → 提交，并与 VA 报告的 picture 参数比对
  （三种真实流无差异，ffmpeg 仍 30/30/90 帧）。保留原始扫描作为合成器无法表达形状的兜底。
- **多 slice 参数冲突**：同一 picture 的两个 slice 参数 l0/l1 不一致时拒绝
  （`tva_va_conflict_test`，`make test-slice-conflict`）。
- **编码后端**：真机验证通过。`tva_va_enc_smoke 30 1280 720` → 30/30 帧、40118 B，
  独立 ffmpeg 解回 1280x720、frame=30。修复了 CODEC_CONFIG 结果被当成首帧、
  以及提前 drain 的 coded buffer 未被 SyncSurface 识别两个问题。
- **性能基准**：`scripts/bench-vaapi.sh`。
- **AV1**：frame header 合成器 176/176 帧逐字节一致，**但仍未接入驱动**（缺
  `refresh_frame_flags` 等）。实际让 ffmpeg AV1 出帧的是另一条路：
  `TVA_VA_PS_FILE=<正在解码的 IVF>`，驱动从 IVF 取整个 temporal unit 提交，
  按 show_existing 映射输出到表面（`tva_av1_stream.c`）——ffmpeg AV1 2K 30 帧、
  4K 真实视频 60 帧。

仍缺：dma-buf/DRM PRIME（需原生侧 AHardwareBuffer + fd 下发协议）、AV1 驱动集成、
VP8/VP9 参数集合成器（不需要：VA 路径直接通）。
