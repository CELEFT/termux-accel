# FFmpeg vaSyncSurface 第 4 帧超时：故障定位报告

## Git
- Branch: `debug/ffmpeg-syncsurface-stall`
- Base: `f5e1bce` (fix/vaapi-sps-deccfg-order)
- Worktree: 干净

## Reproduction
- Device: vivo V2352A / Qualcomm SM8635 / Android 14
- NDK: r30 (30.0.16248370) / Android clang 21.0.0 / API 36
- Daemon: `acceld` 原生 Termux，`TVA_MC_TRACE=1`
- Driver: `vaapi/tva_drv_video.so`，`TVA_VA_SPS_SYNTH=1 TVA_VA_DEBUG=1`
- Input: `testdata/h264_baseline.h264`，1280×720，90 帧
- 命令: `ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va -f h264 -i ... -f null -`

## Timeline（单次复现，seq 唯一且连续）

| 输入 seq | MediaCodec 输出 | 驱动 stored | 说明 |
|---|---|---|---|
| 1 | FORMAT | — | DECCFG 重建后的几何帧 |
| 2 | FORMAT | — | 合成 SPS/PPS 后的格式帧 |
| 3 | **VIDEO** | surface 1 ✅ | 首帧 IDR |
| 4 | **VIDEO** | surface 2 ✅ | |
| 5 | **VIDEO** | surface 3 ✅ | |
| 6–14 | **无** | — | 解码器此后只返回 TRY_AGAIN_LATER |
| — | — | `SyncSurface(4)` 超时 | 等待 surface 4 对应的 seq=6 |

```text
[tva-va] declared to daemon: codec=0 1280x720 profile=13
[tva-va] synthesised SPS+PPS (21 bytes) after DECCFG
[tva-va] sps inputs: profile=13 poc_type=2 log2fn=0 log2poc=12 nref=3 w_mbs=79 h_mbs=44 entropy=0
[tva-va] stored frame seq=3 -> surface 1 (1382400 bytes)
[tva-va] stored frame seq=4 -> surface 2
[tva-va] stored frame seq=5 -> surface 3
[tva-va] SyncSurface(4): no frame arrived
[daemon] session end: 5 results (4147504 B), 14 submissions
```

## Counters

| 计数 | 值 |
|---|---|
| ffmpeg `vaEndPicture` | 12 |
| uplink 入队 (`queued seq=`) | 12（seq 3–14） |
| daemon 总 results | 5（2 FORMAT + 3 VIDEO） |
| `dequeueOutputBuffer` 调用 | 219 |
| `TRY_AGAIN_LATER` | 214 |
| 真实 VIDEO 输出 | 3 |
| 驱动 `stored frame` | 3 |
| 未匹配/丢弃的 seq | 0 |

## 排除项（本轮实测）

| 假设 | 结论 | 证据 |
|---|---|---|
| `pump_drain` 被饿死 | ❌ 排除 | 源码为无条件调用，任务书 §2 已纠正；本次亦正常执行 |
| 合成 SPS 字段与真实 SPS 不符 | ❌ 排除 | 实测 `poc_type=2 log2fn=0 nref=3 w_mbs=79 h_mbs=44`，与真实 SPS 逐项一致（`log2poc=12` 是 `poc_type=2` 下语法中不存在的字段，builder 已正确跳过） |
| 参数集严重错误导致解码失败 | ❌ 排除 | **用同一套合成参数集 + 12 个真实 slice，软件 ffmpeg 输出 12 帧** |
| seq 映射错乱 / pending 失配 | ❌ 排除 | 入队 seq 3–14、出帧 seq 3/4/5、`stored` 与 daemon 出帧一一对应，无未匹配 seq |
| downlink 传递丢失 | ❌ 排除 | daemon results 5 = 2 FORMAT + 3 VIDEO，与驱动收到的一致 |
| 输入未到达（分类 A） | ❌ 排除 | 12 个 seq 全部 `queued`，`cap=8847360` 远大于 `in_len` |

## Root cause 分类

**分类 B：输入已提交，MediaCodec 不再输出。**

证据链完整：输入 12 → 队列接受 12 → 输出 3 → 之后 214 次 TRY_AGAIN_LATER → 客户端同步超时。

进一步收敛：参数集在软件侧可解 12 帧，故解码器**能**解这 12 帧；
硬件路径停在 3 帧，说明问题在**参数集喂给 MediaCodec 的方式**，而非参数集内容。

## 下一步待验证的假设（本轮未修改代码）

**H1：CSD 以独立单元递交，与首帧 IDR 不同一个 access unit。**

当前后端把合成的 SPS+PPS 作为**独立上行单元**累积进 CSD（`c->csd`），
再以 codec-config 方式提交；slice 单独入队。部分高通解码器只在
**参数集与首个 IDR 位于同一 access unit** 时进入正常解码状态，
否则可解出最初若干帧后停止产出，且不报错。

判定方法：把 SPS+PPS 与首个 IDR slice 拼成**一个**上行单元提交，
观察输出是否从 3 帧变为 12 帧以上。改动仅限驱动侧 `tva_EndPicture()`
的合成参数集分支，不触碰 backend、不触碰 IPC。

**H2：`mc_submit_csd()` 在 codec 已 start 后的提交方式不被该解码器接受。**

判定方法：阅读 `mc_submit_csd()`，确认是否使用
`AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG`，以及是否在 start 之前提交。

## Proposed fix（待验证后实施）

- Files: `vaapi/tva_va.c`（若 H1 成立）
- Functions: `tva_EndPicture()` 合成参数集分支
- Behavior: 首个 picture 的 SPS/PPS 与首个 slice 合并为一个上行单元
- ABI/IPC: 不涉及
- 对 H.264/HEVC/AV1 影响: 仅 H.264 + `TVA_VA_SPS_SYNTH=1` 路径

在 H1/H2 得到日志证实前**不实施**。

## Tests
- Build: PASS（daemon 0 诊断、驱动 0 诊断）
- H.264 FFmpeg: FAIL（3 帧后超时，本轮不修复）
- hwdownload: NOT RUN（依赖上一条）
- Seven regression: NOT RUN（本轮诊断分支未改变功能行为，下一轮复测）

## 诊断代码说明

两处日志，均默认关闭：

| 位置 | 开关 | 内容 |
|---|---|---|
| `src/backend_mediacodec.c` `mc_poll_output()` | `TVA_MC_TRACE=1` | 每次 dequeue 的 `oi/size/pts_us/flags` |
| `vaapi/tva_va.c` 合成参数集分支 | `TVA_VA_DEBUG=1` | 构建 SPS 所用的字段值 |

未改变任何调度、ring、MediaCodec 输入输出行为。
