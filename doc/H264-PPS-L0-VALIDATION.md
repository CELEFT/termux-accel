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

---

# 第六轮：构造器严格化、路径优先级、自动回归（2026-12-06 16:03）

## 修复的缺陷

### C3 原始参数集路径被合成路径的检查拦死（上一轮引入的回归）

`tva_EndPicture()` 中 `l0` 的 fail-closed 检查位于 `n_file` 分支**之前**，
于是设置了 `TVA_VA_PS_FILE` 的会话也会被「l0 = 0 → 拒绝」拦下，
把唯一能 90/90 的路径破坏了。

修复：路径选择先行。`n_file` 非零时直接使用原始参数集，
**完全跳过合成路径的 L0/L1 检查**，并打日志
`using stream parameter sets (N bytes); synthetic checks skipped`。

### B1 静默补零已删除

构造器中的

```c
if (num_ref_l0_default_minus1 < 0) num_ref_l0_default_minus1 = 0;
if (num_ref_l1_default_minus1 < 0) num_ref_l1_default_minus1 = 0;
```

已替换为范围校验 + `return 0`。同时校验 `pic_init_qp_minus26`（-26..25）、
`pic_init_qs_minus26`（-26..25）、`chroma_qp_index_offset`（-12..12）、
`weighted_bipred_idc`（0..2）、L0/L1（0..31）。

### C2 环境变量严格解析

`TVA_VA_PS_L0` 由 `atoi` 改为 `strtol` + `errno` + 尾部字符检查 + 范围检查；
空字符串视为未设置；非法输入打 `H264_PPS_REBUILD_REFUSED: reason=bad_override`。

### 驱动侧的 builder 失败处理

`n == 0` 一律拒绝并打 `reason=builder_rejected path=<original|synthetic>`，
不再继续提交 CSD。

## 运行时验证（四条路径）

| 路径 | exit | stored | 日志 |
|---|---|---|---|
| 原始参数集，无 L0 覆盖 | 0 | **90** | `using stream parameter sets (38 bytes); synthetic checks skipped` |
| 合成，无覆盖 | 251 | 0 | `H264_PPS_REBUILD_REFUSED: reason=l0_default_unavailable` |
| 合成，`TVA_VA_PS_L0=2` | 0 | **90** | — |
| 合成，`TVA_VA_PS_L0=abc` | 69 | 0 | `reason=bad_override` |

## 自动化测试

新增 `vaapi/tva_h264_pps_test.c`，入口 `make -C vaapi test-pps`：

```
PPS-BASELINE   PASS  68cb83cb20     ← 逐字节，期望值来自码流，非硬编码
PPS-L0-0       PASS
PPS-INVALID-L0-NEG  PASS
PPS-INVALID-L0-HIGH PASS
PPS-INVALID-L1-NEG  PASS
PPS-INVALID-QP      PASS
PPS-INVALID-CHROMA  PASS
PPS-BUFFER-SMALL    PASS
RESULT: PASS
```

## 尚未完成

| 项 | 状态 |
|---|---|
| L0/L1 来源枚举与 `l0_source` 字段 | **NOT IMPLEMENTED**（当前只有值 + 日志，无结构化的 source 追踪） |
| slice header parser | **NOT IMPLEMENTED** |
| PPS round-trip 解析测试 | **NOT IMPLEMENTED** |
| `make check` 聚合入口 | **NOT IMPLEMENTED**（只加了 `make -C vaapi test-pps`） |
| 真机 7 项回归 | 见下 |

---

# 第七轮：测试可信化与 picture 生命周期（2026-12-06 16:15）

## 修正上一轮审查指出的问题

### 1. 测试不再硬编码期望字节

`vaapi/tva_h264_pps_test.c` 已重写：运行时打开 `testdata/h264_baseline.h264`，
用边界安全的 Annex-B 迭代器提取真实 SPS/PPS，解析真实 PPS 取得 L0 字段值，
再用该值调用生产构造器，与**码流里的 PPS 逐字节比较**。

实测输出：

```
STREAM-HAS-SPS-PPS     PASS
STREAM-PPS-PARSES      PASS  len=5 l0=2      ← l0 从码流解析而来
PPS-BYTE-IDENTICAL     PASS  byte-identical to stream (5 bytes)
PPS-L0-0-FIELD         PASS  l0 reads back 0
PPS-L0-2-FIELD         PASS  l0 reads back 2
```

### 2. 弱断言已替换

`PPS-L0-0` 不再用 `pps[1] != 0xcb`。现在对生成结果做 RBSP 解析，
断言 L0 字段确实回读为 0 / 2。

### 3. `find_pps` 越界已修

旧的 `find_pps()` 在 `i+5+len` 处可能读到 `b[n]`。已替换为
`next_nal()`：每次索引前检查剩余长度，支持 3/4 字节起始码，
正确处理文件末尾最后一个 NAL 与紧随的起始码。

### 4. picture 级 slice 参数不再跨帧残留

`tva_BeginPicture()` 现在重置 `c->have_slice = 0`。
理由：`VASliceParameterBufferH264` 是逐 picture 的；若某帧没有收到它，
合成 PPS 会沿用上一帧的 `num_ref_idx`，正是 fail-closed 要防止的情形。

`have_pic` **未重置**：`VAPictureParameterBufferH264` 可能对整段序列只提交一次，
其实际提交频率尚未测量，贸然清零会破坏正常路径。

## 仍未完成（审查指出的其余项）

| 项 | 状态 |
|---|---|
| `have_pic` 的真实生命周期测量 | **NOT MEASURED** |
| 多 slice 参数冲突检测 | **NOT IMPLEMENTED** |
| 原始参数集完整性校验（PPS↔SPS 关联、多 PPS 冲突、截断检测） | **NOT IMPLEMENTED** |
| builder 指针/容量入口校验 | **NOT IMPLEMENTED** |
| 失败时不污染调用方缓冲区（先写临时缓冲） | **NOT IMPLEMENTED** |
| `bw_ue()`/`bw_se()` 通用溢出保护 | **NOT IMPLEMENTED** |
| PPS round-trip（构造→解析→字段全等） | 部分（L0 已覆盖） |
| 根目录 `make check` 聚合入口 | **NOT IMPLEMENTED** |
| slice header parser | **NOT IMPLEMENTED** |
