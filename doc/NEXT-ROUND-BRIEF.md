# 交给外部模型的任务简报（H.264 PPS 收尾）

> 基线：`CELEFT/termux-accel`，分支 `debug/ffmpeg-syncsurface-stall`，HEAD **`d1a9326`**
> 本轮目标：把 H.264 PPS 重建链路从「已定位根因」推进到「可证明、可回归、失败即拒绝」。
> **不要重新调查 L0 根因，不要重做 VUI / AU merge / CSD 时序 / pipeline depth 实验 —— 全部已有结论。**

---

## 1. 已确认事实（不要重复验证）

| 事实 | 证据 |
|---|---|
| ffmpeg → VA-API → acceld → MediaCodec → VA surface 全链路可用 | 原始参数集路径 90/90，exit 0 |
| 停滞根因是合成 PPS 的 `num_ref_idx_l0_default_active_minus1` | 单变量：L0=0 → 3 帧；L0=2 → 90/90 |
| 真实 PPS = `68 cb 83 cb 20` | 从 `testdata/h264_baseline.h264` 运行时提取 |
| 生产构造器能逐字节复现该 PPS | `make -C vaapi test-pps` → `PPS-BYTE-IDENTICAL` |
| VA-API 不提供 PPS 默认值 | ffmpeg 报 `num_ref_idx_l0_active_minus1=0`，真实流是 2；结构无 `num_ref_idx_active_override_flag` |
| 以下全部已排除 | VUI（逐组正向实验）、constraint flags、level_idc、AU 打包、CSD 时序、喂入深度 |

**当前行为**（实测 `d1a9326`）：

| 路径 | 结果 |
|---|---|
| `TVA_VA_PS_FILE=<stream>`（原始参数集） | 90/90，合成检查被跳过 |
| `TVA_VA_SPS_SYNTH=1 TVA_VA_PS_L0=2` | 90/90 |
| `TVA_VA_SPS_SYNTH=1`（无覆盖） | 拒绝，`reason=l0_default_unavailable`，0 帧 |
| `TVA_VA_PS_L0=abc` | 拒绝，`reason=bad_override` |

七项 smoke 基线（`TVA_VA_SPS_SYNTH` 关闭时）：H.264 90/90 ×3、HEVC 30/30 ×2、AV1 30/30 ×2。

---

## 2. 待完成项（按优先级）

### P1：原始参数集完整性校验

**文件**：`vaapi/tva_va.c`，`tva_EndPicture()` 中 `TVA_VA_PS_FILE` 的读取块。

**现状**：找到 SPS/PPS 就 `memcpy` 进 `ps[512]`，只要 `n_file > 0` 就当作有效参数集。
`n_file > 0` 目前只代表「提取到了一些字节」。

**必须校验**：
- 文件读取是否完整（`fread` 返回值 vs 文件大小）；
- SPS 与 PPS **都存在**；
- 每个 NAL 完整（起始码 + 载荷 + 下一个起始码边界）；
- PPS 的 `seq_parameter_set_id` 与已提取 SPS 的 `pic_parameter_set_id` 匹配；
- 多个 PPS 是否冲突（不是简单取第一个）；
- `ps[512]` 是否发生截断（当前只按 `n_file + 64 < sizeof(ps)` 保守判断）；
- PPS 能否被完整解析（`pic_parameter_set_id`/`sps_id`/`num_slice_groups_minus1` 起码要能读出）。

**失败时**：拒绝，不得退回合成路径，不得当作成功。日志要写明具体原因。

**验收**：构造以下输入并验证行为（可做成测试程序，不必上真机）：
完整 SPS+PPS / 只有 SPS / 只有 PPS / PPS 引用不存在的 SPS / 截断 SPS / 截断 PPS /
多个冲突 PPS / 3 字节与 4 字节起始码混用 / 文件末尾无起始码。

### P1：builder 入口安全与失败不污染输出

**文件**：`vaapi/tva_h264_sps.c`，`tva_h264_build_sps_pps()`。

**现状**：`pic`/`out` 未判空；SPS 先写入 `out`，PPS 校验失败时返回 0，
但 `out` 已被部分写入（调用方若误用长度就会提交半个参数集）。

**必须**：
- `pic`、`out` 判空，`cap == 0` 拒绝；
- 先写入内部临时缓冲，**全部成功后再 memcpy 到 `out`**；失败时 `out` 不被触碰；
- `bw_ue()` 的 `unsigned x = v + 1` 溢出保护（`v == UINT_MAX` 时）；
- `bw_se()` 的 `-2 * v` 有符号溢出保护；
- `emit_nal()` 逐字节容量保证，不用估算余量。

**验收**：新增 `pic == NULL`、`out == NULL`、`cap == 0`、`cap = 精确所需 - 1` 四类测试。

### P2：`have_pic` 生命周期测量与多 slice 冲突检测

**文件**：`vaapi/tva_va.c`，`tva_BeginPicture()` / `tva_RenderPicture()`。

**现状**：`have_slice` 已在 `BeginPicture` 重置（逐 picture 语义）；
`have_pic` **未重置**，因为不确定 ffmpeg 是否每帧都提交 `VAPictureParameterBufferH264`。

**必须先测量**：在 `TVA_VA_DEBUG=1` 下统计一次 ffmpeg 会话中
`VAPictureParameterBufferType` 与 `VASliceParameterBufferType` 的提交次数与 picture 数的比值。
用实测结果决定 `have_pic` 该在何处重置，**不要猜**。

**多 slice**：若一个 picture 有多个 slice 参数缓冲区，且它们的
`num_ref_idx_l0_active_minus1` 不一致，当前实现静默取最后一个。必须改为检测冲突并拒绝。

### P2：`make check` 聚合入口

根目录 Makefile 增加 VA-API PPS 测试入口。**注意**：普通构建环境可能没有 libva 头文件，
不能让基础构建无条件依赖它 —— 做成独立可选 target，并在文档写清依赖。

### P3：文档一致性

`doc/H264-PPS-L0-VALIDATION.md` 中「尚未完成」表已列明各状态，需随代码进展更新。
`doc/REMAINING-WORK.md`、`doc/DIAG-FFMPEG-STALL.md`、`doc/ACCEPT-P0.md` 中的
B1 状态需与当前代码一致（当前 P0 仍是 **PARTIAL**：合成路径需显式 `TVA_VA_PS_L0`，
不是自动恢复）。

### P3：slice header parser（最后做）

只有在上面几项完成后才动。目标是：`num_ref_idx_active_override_flag == 0` 时，
从 slice header 得不到 PPS 默认值（只能确认切片使用 PPS 默认值）；
`override == 1` 时只能得到当片覆盖值，**不能反推 PPS 默认值**。
因此 parser 的产出是「来源标记」，不是「PPS 默认值」。

若无法完整解析（截断、非法 Exp-Golomb、PPS ID 不匹配），必须失败并拒绝，不得猜测。
如果做不完整，标记 `NOT IMPLEMENTED`，不要接入生产路径。

---

## 3. 硬约束

1. 不得修改：VUI、SPS profile/level/constraint flags、AU merge、CSD 时序、
   IPC ABI（`include/accel.h`）、Surface sync、timeout、daemon scheduling、非 H.264 codec。
2. 不得把 VA-API 的 slice 有效值当作 PPS 默认值。
3. 不得把 UNKNOWN 写成 0。
4. 不得把诊断覆盖（`TVA_VA_PS_L0`）当作生产参数来源。
5. 未运行的真机测试必须标 `NOT RUN`，不得写成 PASS。
6. 不合并 main。

---

## 4. 本机构建与测试

```sh
cd /home/CELEFT/dsh/qq/termux-accel
make -C vaapi all            # 驱动，0 警告
make -C vaapi test-pps       # PPS 字节与非法输入测试
API=36 bash scripts/build-ndk.sh   # daemon（后端改动才需要）
```

真机验证需要**重启原生 Termux 里的 acceld**（驱动改动不需要，后端改动需要）。

```sh
# 容器内
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
export TVA_VA_SLOT_BYTES=13000000 TVA_VA_UP_SLOT_BYTES=8388608
TVA_VA_SPS_SYNTH=1 TVA_VA_PS_L0=2 TVA_VA_DEBUG=1 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f h264 -i testdata/h264_baseline.h264 -an -f null -
```

**判定一律看驱动 `stored frame` 计数与 daemon 的 `oi>=0 && size>0` 次数，
不看 ffmpeg exit code 或 `frame=`**（软解回落也会给 exit 0 和 frame=90）。

---

## 5. 提交前

```sh
git diff --check && git status --short && git diff --stat
```

每项独立提交；不要为了产出功能 commit 而修改未验证的代码。
