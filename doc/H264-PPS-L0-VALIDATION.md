# H.264 PPS L0 默认值验证报告

日期：2026-12-06 15:45
分支：`debug/ffmpeg-syncsurface-stall`

## A. PPS 构造器：逐字节基线 PASS

用与生产代码相同的 `tva_h264_build_sps_pps()`，输入为真实流的已知字段：

```
pic: profile=ConstrainedBaseline, poc_type=2, nref=3, w_mbs=79, h_mbs=44,
     pic_init_qp_minus26=-3, pic_init_qs_minus26=0, chroma_qp_index_offset=-2,
     deblocking_filter_control_present_flag=1
l0_default_minus1=2, l1_default_minus1=0
```

输出：

```
expected: 68 cb 83 cb 20
actual:   68 cb 83 cb 20
result:   PASS   （逐字节一致，34 字节整包）
```

**构造器能从真实输入精确重建真实 PPS**，无需硬编码。

## B. L0 单变量实验：CONFIRMED

唯一变量：`num_ref_idx_l0_default_active_minus1`（0 vs 2）。
其余全部固定：同一 SPS、同一 PPS 其它字段、同一码流（sha256 `90ff48d9…f9c1`）、
同一 daemon、同一驱动、同一 FFmpeg 命令、同一 CSD 时序。

| L0 | PPS 字节 | queued | VIDEO | stored | exit |
|---|---|---|---|---|---|
| **0** | `68ce0f2c80` | 10 | 3 | **3** | 251 |
| **2** | `68cb83cb20` | 90 | 90 | **90** | **0** |

**L0=2 时 90/90 完整解码；L0=0 时 3 帧后停滞。**

## C. 根因

真实码流的 PPS 声明 `num_ref_idx_l0_default_active_minus1 = 2`。
运行时 FFmpeg 通过 `VASliceParameterBufferH264.num_ref_idx_l0_active_minus1`
提供的值是 **0**（新增 `pps inputs` 日志实测）。

驱动把这个 0 写进合成 PPS，于是 PPS 声明「默认 1 个参考帧」，
而码流的 P 片按 2 个参考帧编码 —— 参考列表长度不匹配，
解码器输出前 3 帧后停止产出。

其余 PPS 字段全部吻合：`qp26=-3` ✅、`qs26=0` ✅、`chroma_qp=-2` ✅、`deblock=1` ✅。

## D. VA-API 信息缺口

| 问题 | 结论 |
|---|---|
| `VASliceParameterBufferH264.num_ref_idx_l0_active_minus1` 语义 | 头文件注释：override=0 时应等于 PPS 默认值 |
| 本设备上 FFmpeg 实际填入 | **0**，与真实流的 2 不符 |
| `num_ref_idx_active_override_flag` 是否可从 VA-API 取得 | **否**，结构中无此字段 |
| 能否从 slice 反推 PPS 默认值 | override=1 时**不能**（只能得到当片有效值） |

**因此：当 FFmpeg 给出 0 时，驱动无法区分「真的为 0」与「未知」。**

## E. Fail-closed 设计建议（未实现）

按以下优先级决定 PPS 的 L0 默认值：

1. 可信来源（原始码流 PPS / 显式配置）→ 使用；
2. `VASliceParameterBufferH264` 值 **> 0** → 可使用（非零即为有效声明）；
3. 值为 0 → **无法区分真零与未知**，应：
   - 默认 **拒绝合成 PPS** 并返回 `VA_STATUS_ERROR_OPERATION_FAILED`，
     日志打印 `H264_PPS_REBUILD_REFUSED: reason=l0_default_unavailable`；
   - 仅当显式设置 `TVA_VA_PS_L0=<n>` 时才使用该值（受控实验/用户兜底）。

**禁止**：把 0 当默认值静默写入；把 slice 的有效值当 PPS 默认值回填。

**当前生产代码（`84a499b`/`f38afb0`）仍在做「为 0 就用 0」** —— 这是已知缺陷，
本轮未修复（上下文耗尽），已明确记录。

## F. 结论分级

| 项 | 状态 |
|---|---|
| PPS 构造器精确重建 `68cb83cb20` | **SUPPORTED** |
| L0=0 vs L0=2 造成可重复解码差异 | **SUPPORTED** |
| L0 是当前 ffmpeg 路径停滞的根因 | **SUPPORTED** |
| VA-API 能提供可信的 PPS 默认值 | **NOT SUPPORTED** |
| override flag 可从 VA-API 取得 | **NOT SUPPORTED** |
| fail-closed 已实现 | **NOT IMPLEMENTED** |
| slice header 解析器 | **NOT IMPLEMENTED** |
| 合成 SPS/PPS 路径达 90/90（生产代码，非实验开关） | **NOT SUPPORTED** |

## G. 复现

```sh
# 构造器自检（应输出 68cb83cb20）
/tmp/psgen 2 > /tmp/g2.bin ; /tmp/psgen 0 > /tmp/g0.bin

# L0=2
TVA_VA_SPS_SYNTH=1 TVA_VA_PS_FILE=/tmp/g2.bin TVA_VA_DEBUG=1 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f h264 -i testdata/h264_baseline.h264 -an -f null -
# → stored=90

# L0=0
TVA_VA_SPS_SYNTH=1 TVA_VA_PS_FILE=/tmp/g0.bin ...
# → stored=3
```
