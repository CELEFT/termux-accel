# P0 验收报告：H.264 SPS/PPS 与 DECCFG 提交顺序

日期：2026-12-06 12:25 (Asia/Shanghai)
分支：`fix/vaapi-sps-deccfg-order`
HEAD：`61f25fa8dd24c09557275546c87a4ce43f9ff216`
基线：`952160f9ee539347a0d154642d5e4d15096c5beb` (origin/main)

## 1. Git 状态核对

远端实际状态与任务书一致，均经 `git fetch` 后重新确认：

| 项 | 任务书声明 | 实测 |
|---|---|---|
| 分支存在 | 是 | 是 |
| HEAD SHA | `61f25fa` | `61f25fa8dd24c09557275546c87a4ce43f9ff216` ✅ |
| 相对 main | ahead 1 / behind 0 | ahead 1 / behind 0 ✅ |
| `git diff --check` | 无空白错误 | 无输出 ✅ |
| 修改范围 | 仅 `vaapi/tva_va.c` | +30 / −28，单文件 ✅ |

## 2. 代码审查结论

`61f25fa` 的三项要求全部满足：

1. **顺序**：`bs_len == 0` 的 EOS 分支仍在 DECCFG 之前；有效 picture 先
   `dec_submit_cfg()`，成功后才提交合成参数集，最后才 `submit_picture()`。
2. **范围**：合成参数集增加 `codec_of_profile(c->profile) == ACCEL_CODEC_H264`
   守卫，非 H.264 完全不受影响。
3. **置位条件**：`c->ps_sent = 1` 仅在 `n > 0` **且** `submit_unit()` 成功之后；
   builder 返回 0 只打日志、不置位。DECCFG 或 `submit_unit` 失败立即返回。

## 3. 生命周期审查（§2.4）

| 问题 | 结论 |
|---|---|
| `ps_sent` 是否在正确时机清零 | ✅ `id_alloc_ctx()` 在分配时 `memset`；`tva_DestroyContext()` 再 `memset` 一次 |
| `dec_cfg_sent` 与 decoder 实例一致 | ⚠️ 见风险 R1 |
| decoder 重建后是否需重发 CSD | ✅ 本次修复正是为此：PS 在 DECCFG 之后发 |
| EOS 后重开解码是否被污染 | ⚠️ 见风险 R2 |
| 清零过早/过晚 | 否；`tva_va_driver` 为 `calloc`，context 槽位在分配时清零 |

结论：**P0 路径上不存在生命周期缺陷**。以下两条是既有局限，与本修复无关，
按 §2.4「不扩展」的要求仅记录、未修改。

- **R1 多 context 交错**：daemon 会话按驱动实例建立，而 `dec_cfg_sent` 按 context。
  两个 context 交替使用时会各自触发 DECCFG 重建，后者的重建会清掉前者的 CSD。
  单 context（ffmpeg 的实际用法）不受影响。
- **R2 同一 context 内第二次 EOS**：`eos_sent` 置位后不再清零，第二次 flush 不会重发。
- **R3 链路不重连**：`link_of()` 用 `link_tried` 只打开一次。daemon 因
  `IDLE_END_MS`(30s) 结束会话后，驱动侧 `d->link.ch` 仍非 NULL，无法恢复。
  属既有设计限制。

## 4. 构建

| 项 | 值 |
|---|---|
| NDK | r30 / Pkg.Revision 30.0.16248370 |
| Clang | Android clang 21.0.0 (r574158c) |
| API | 36 |
| 命令 | `API=36 bash scripts/build-ndk.sh` / `make -C vaapi all` |
| daemon 诊断 | 0 |
| 驱动诊断 | 0 |
| 产物 | aarch64 ELF，`for Android 36`，PIE |
| 依赖 | libmediandk.so libdl.so libc.so |

## 5. 测试结果

| 测试 | 结果 | 证据 |
|---|---|---|
| Build (daemon + driver) | **PASS** | 双 0 诊断 |
| H.264 七项回归 (smoke) | **PASS** | 90/90 ×3、30/30 ×4 |
| ffmpeg 基础解码 | **PARTIAL** | 3 帧真实解出后卡死，见 §6 |
| hwdownload | **FAIL** | `Failed to sync surface 0x4`，见 §6 |
| VP8 / VP9 | **NOT RUN** | smoke 尚不支持该参数 |
| Encoder 真机 | **NOT RUN** | 本轮不做 |
| 性能基准 | **NOT RUN** | 本轮不做 |

七项回归明细（同一 daemon、同一构建）：

| 码流 | 尺寸 | stored | synced | 结果 | luma |
|---|---|---:|---:|---|---:|
| h264_baseline | 1280×720 | 90 | 90 | PASS | 7,181,037 |
| h264_portrait | 810×1440 | 90 | 90 | PASS | 9,302,071 |
| h264_odd | 1282×722 | 90 | 90 | PASS | 7,435,158 |
| hevc_2k | 2560×1440 | 30 | 30 | PASS | 28,913,909 |
| hevc_4k | 3840×2160 | 30 | 30 | PASS | 65,460,474 |
| av1_2k | 2560×1440 | 30 | 30 | PASS | 28,916,938 |
| av1_4k | 3840×2160 | 30 | 30 | PASS | 65,482,239 |

## 6. ffmpeg 路径：修复有效，但暴露下一处故障

**P0 修复本身确认有效** —— ffmpeg 首次真正从硬件路径解出帧：

```
[tva-va] declared to daemon: codec=0 1280x720 profile=13
[tva-va] synthesised SPS+PPS (21 bytes) after DECCFG
[tva-va] stored frame seq=3 -> surface 1 (1382400 bytes, 1280x720)
[tva-va] stored frame seq=4 -> surface 2
[tva-va] stored frame seq=5 -> surface 3
ffmpeg: 3 frames decoded; 0 decode errors
daemon: session end: 5 results (4147504 B), 14 submissions
```

顺序正确（DECCFG 先、SPS/PPS 后）、像素非零（1,382,400 B = 1280×720×1.5 整帧）。

**但第 4 帧卡住**：

```
[tva-va] SyncSurface(4): no frame arrived
[VAAPI] Failed to sync surface 0x4: 1 (operation failed)
ffmpeg exit 251
```

**输入 14 次、输出只有 5 次**（其中 3 帧是图像）。解码器在拿到 14 个输入后
只产出 3 帧就停了，客户端同步超时（驱动 2s + 8s 预算）后放弃。

这一现象与 `tva_va_smoke` 的表现不同：smoke 对同一 daemon 能跑满 90/90。
两者的差别在**喂入节奏** —— smoke 以 pipeline depth 4 提交后再同步，
ffmpeg 是提交 1 帧就同步 1 帧。

两个待验证假设（本轮不下结论）：

1. **daemon 服务循环饥饿**：`did = pump_uplink(...) > 0; if (!did) did = pump_drain(...) > 0;`
   —— 若 `pump_uplink` 持续返回 >0，`pump_drain` 不会执行，MediaCodec 输出
   buffer 只进不出，解码器随即停止产出。
2. **解码器需要更多输入才吐帧**：`low-latency` 键在 ffmpeg 的提交节奏下未生效，
   解码器按批输出，而客户端每帧同步一次，深度不足。

判定方法：daemon 侧统计 `pump_uplink` 与 `pump_drain` 的调用次数与返回值分布，
一次 ffmpeg 复现即可区分。**本轮未做，留待下一轮。**

## 7. 本轮修改

**无代码修改**。本轮只做验证，未提交任何 commit。工作区干净。

## 8. 结论

- P0 的提交顺序修复**正确且有效**：ffmpeg 的硬件解码路径已能产出真实帧。
- 七项既有回归**全部保持 PASS**，修复未引入回退。
- ffmpeg 端到端仍未打通，但失败点已经前移：从「零帧」推进到「3 帧后同步超时」，
  且新失败点的成因已缩小到两个可区分的方向。
- 在 §6 的假设被证实之前，**不宣称 ffmpeg 路径已完成**。
