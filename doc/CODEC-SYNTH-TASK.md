# 任务：为非 H.264 编码补齐参数集合成

> 基线：`debug/ffmpeg-syncsurface-stall`，HEAD `851cf40`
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
| H.264 | ✅ 90/90 | ✅ 90/90（需 `TVA_VA_PS_FILE` 或 `TVA_VA_PS_L0`） | **已完成** |
| HEVC | ✅ 30/30 | ❌ | 未实现 |
| AV1 | ✅ 30/30、**真实视频 60/60** | ❌ **真实视频 0 帧** | 未实现 |
| VP8 / VP9 | 未测 | ❌ | 未实现 |
