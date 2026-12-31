# termux-accel 项目文档（合并版）

> 本文件由 `doc/` 下 11 份独立文档合并而成（2026-12-06）。原文按章节完整保留，
> 未删改；历史实验记录中的结论以其发生时的代码状态为准，可能与今天的实现不同。
> **第 8 章起是历史章节**（ffmpeg 停滞诊断、B1/AU 实验、P0 验收、AV1 4K 问题、评审记录），
> 反映的是其编写时的代码状态；与当前实现的差异以第 1 章为准。
> **阅读顺序建议**：先看第 1 章的当前状态摘要，再按需查阅后续章节。
>
> **2026-12-30 注**：第 1 章摘要写于 2026-12-06。此后已完成 VP8/VP9 的 ffmpeg 路径、
> HEVC 参数集合成器接入驱动、AV1 的 ffmpeg 路径（`TVA_VA_PS_FILE=<IVF>`）、
> H.264/HEVC 编码后端真机验证、Chrome 驱动适配（`scripts/chrome-tva.sh`）。
> **当前状态以根目录 `HANDOFF.md` 与 `使用文档.md` §2 为准**；剩余工作见 `NEXT-AGENT.md`。
> **2026-12-31 注**：H.264 参数集恢复已默认开启（不再需要 `TVA_VA_SPS_SYNTH`；`=0` 可关闭，
> `TVA_VA_PS_FILE` 单独即可生效），并接入 slice header parser（`pps_id`、`override=1` 的精确
> L0/L1）；`override=0` 且 l0=0 的流仍按红线 fail-closed。驱动已实现最小 VPP（`scale_vaapi`）
> 与本地 surface/copy/lock/sync/PutSurface，`check-coverage` 达 `69 PASS, 0 FAIL, 0 UNIMPL,
> 2 UNSUPP`（MF 按 `va.h` 规范返回 `UNIMPLEMENTED`）。本文第 8 章及以后的历史轮次文字保留原貌。
> **2026-12-31 Phase 2 更新**：`vaExportSurfaceHandle(DRM_PRIME_2)` 已返回真实 dma-buf fd
> （原生 daemon 以 `AHardwareBuffer` 分配并经会话 socket `SCM_RIGHTS` 下发，能力位
> `ACCEL_CAP_DMABUF`；surface 升级为 dma-buf 后备，UV 偏移显式化 `uv_off`）。
> `check-export` 28 PASS / 0 FAIL；有 daemon 时 `check-coverage` 70 PASS / 0 FAIL /
> 0 UNIMPL / 1 UNSUPP（仅 `vaAcquireBufferHandle`）；dma-buf 路径下纯解码 H.264/VP9 与软解
> 逐像素 MAD=0.0000。真实 Chrome 播放、fence 与端到端真零拷贝仍未做，详见
> `doc/DMABUF-EXPORT-DESIGN.md` 与 `HANDOFF.md`。

## 目录

1. 当前状态摘要（2026-12-06）
2. 使用说明（USAGE）
3. VA-API 驱动说明（VAAPI）
4. H.264 PPS / L0 验证（H264-PPS-L0-VALIDATION）
5. 下一轮任务简报（NEXT-ROUND-BRIEF）
6. 未完成项汇总（REMAINING-WORK）
7. 待解决问题（OPEN-ISSUES）
8. ffmpeg 停滞诊断（DIAG-FFMPEG-STALL）
9. B1 / AU 合并实验（B1-H264-AU-EXPERIMENT）
10. P0 验收（ACCEPT-P0）
11. AV1 4K 问题报告（AV1-4K-ISSUE）
12. 2026-12-06 评审记录（REVIEW-2026-12-06）

---

# 1. 当前状态摘要

## 1.1 已验证可用

链路：`VA-API 客户端 → tva_drv_video.so → Unix socket + memfd 双环 → acceld（Termux 原生）→ MediaCodec（NDK ByteBuffer）`

| 路径 | 状态 |
|---|---|
| smoke（码流自带参数集） | H.264 90/90 ×3、HEVC 30/30 ×2、AV1 30/30 ×2 |
| ffmpeg + 原始参数集（`TVA_VA_PS_FILE`） | **90/90** |
| ffmpeg + 合成参数集（`TVA_VA_SPS_SYNTH=1 TVA_VA_PS_L0=2`） | **90/90** |
| ffmpeg + 合成、无 L0 覆盖 | 拒绝（`reason=l0_default_unavailable`） |

## 1.2 已定位的根因

合成 PPS 的 `num_ref_idx_l0_default_active_minus1` 必须与码流一致。
真实流为 2，而 ffmpeg 通过 `VASliceParameterBufferH264` 报 0，
且 VA-API 不提供 `num_ref_idx_active_override_flag`，无法区分「真 0」与「未知」。

单变量实验：L0=0 → 3 帧后停滞；L0=2 → 90/90。

## 1.3 已排除的方向

VUI（逐组正向实验）、constraint_set_flags、level_idc、AU 打包、
MediaCodec CSD 提交时序、pipeline depth、参数集内容本身的正确性。

## 1.4 当前实现要点

- `vaapi/tva_h264_sps.c`：SPS/PPS 构造器，写入临时缓冲，成功才拷出；
  入口判空、Exp-Golomb 溢出保护、PPS 字段范围校验。
- `vaapi/tva_va.c`：`ps_load_file()` 校验参数集文件（1 MiB 窗口扫描 + 窗口边界
  NAL 截断检测、SPS/PPS 均需存在、PPS↔SPS ID 关联、按内容判定重复/冲突）；
  合成路径的 L0 fail-closed。
- `vaapi/tva_h264_pps_test.c`：`make -C vaapi test-pps`，期望 PPS 由**码流运行时解析**得到。

## 1.5 参数集提取

`TVA_VA_PS_FILE` 可以直接指向视频文件本身 —— 参数集通常在开头，驱动在
**前 1 MiB 读取窗口**内扫描；窗口内有一对完整、ID 匹配且无冲突定义的 SPS/PPS
即采用：

```sh
TVA_VA_SPS_SYNTH=1 TVA_VA_PS_FILE=testdata/h264_baseline.h264 ffmpeg ...
```

窗口边界上的 NAL 不会被当成完整 NAL：驱动先取文件真实大小，判断窗口是否覆盖
整个文件；覆盖不到时，扫描到被切断的 NAL 就停止 —— 此前已找到 SPS+PPS（且
PPS 引用的 SPS 与之一致）则采用（日志标注 `ps_validated_prefix_only`，不声称
校验了整个文件），未找齐则拒绝（`ps_nal_truncated`）。

若视频文件的参数集在第 1 MiB 之后，当前实现**不会继续往后读**：扫描只覆盖窗口，
找不到就拒绝 —— 窗口末尾有被切断的 NAL 时 reason 是 `ps_nal_truncated`；整个文件
本来就在窗口内、确实没有参数集时，报的是 `ps_missing_sps` / `ps_missing_pps`。
这时先用提取工具切出小文件：

```sh
scripts/extract-ps.py testdata/h264_baseline.h264 /tmp/ps.bin
TVA_VA_SPS_SYNTH=1 TVA_VA_PS_FILE=/tmp/ps.bin ffmpeg ...
```

输出仅含 SPS+PPS（本测试流 38 B），NAL payload 逐字节复制，不重写不合成；
缺 SPS、缺 PPS、两套不同定义、PPS 引用的 SPS 不存在，全部报错退出。
实测：提取结果与已知正确文件逐字节一致，用它跑 ffmpeg 得到 90/90。

## 1.6 B1 状态：PARTIAL

合成路径需要显式 `TVA_VA_PS_L0`，尚未自动恢复 PPS 默认值。

## 1.7 已知限制与未完成项

| 项 | 状态 |
|---|---|
| `TVA_VA_PS_FILE` 可直接指向视频文件（1 MiB 窗口内扫到完整参数集即采用） | IMPLEMENTED + DEVICE TESTED |
| 参数集提取工具 `scripts/extract-ps.py` | IMPLEMENTED + DEVICE TESTED |
| NAL 截断检测（窗口边界：跨边界 NAL 不当作完整 NAL） | IMPLEMENTED + DEVICE TESTED |
| 流式扫描（读整个文件） | IMPLEMENTED + AUTOMATED TESTED（64 KiB 分块，无 1 MiB 窗口；`ps_file_too_large` 已删除） |
| NAL 完整性（forbidden_zero_bit、EPB 合法性、NAL 真正结束） | IMPLEMENTED + DEVICE TESTED（流式扫描校验 header/EPB；参数集语法只读前置字段，边界见代码注释） |
| 多 PPS：仅支持单 SPS + 单 PPS | IMPLEMENTED（自动化用例未覆盖） |
| H.264 其余尺寸/特性的 ffmpeg 回归（PS_FILE 路径） | DEVICE TESTED：bframes 640x480、odd 1282x722、portrait 810x1440 各 90/90 |
| 不同 PPS ID 的自动化 fixture | AUTOMATED TESTED（PPS-ID-0/1/255、10 组往返、fixture 复现码流 PPS 逐字节一致；变异测试确认恒写 0 会被抓到。生产 builder 仍固定 pps_id=0/sps_id=0 —— VA-API 不提供 id） |
| FFmpeg 第 4 帧停滞定位（第 8 章） | LOCATED：根因是合成 PPS 的 `num_ref_idx_l0_default_active_minus1`（见第 8 章）；现由 fail-closed + `TVA_VA_PS_FILE` / `TVA_VA_PS_L0` 覆盖 |
| `have_pic` 生命周期实测 | MEASURED：ffmpeg H.264 每帧都 CreateBuffer + RenderPicture(picture)，90 帧各 90 次，不是只在首帧发一次 |
| 多 slice 参数冲突拒绝 | IMPLEMENTED + DEVICE TESTED（`tva_va_conflict_test` 的 conflict/same 两例 PASS，`make test-slice-conflict`） |
| `make check-vaapi` | IMPLEMENTED（聚合 `test-pps` / `test-av1` / `test-hevc` / `test-hevc-parse` / `test-vp8` 五个无需设备的测试） |
| HEVC 参数集合成器（VPS/SPS/PPS） | IMPLEMENTED + AUTOMATED TESTED（与 4 个真实 x265 码流逐字节一致）；**已接入驱动**：解析 `TVA_VA_PS_FILE` 得 extras 后合成并提交 |
| AV1 sequence header 合成器 | IMPLEMENTED + AUTOMATED TESTED（与真实 4K 样本 17 字节一致；**未接入驱动**） |
| AV1 frame header 合成器 | IMPLEMENTED + AUTOMATED TESTED（样本 62/62 编码帧、13 条生成流 176/176 帧逐字节一致）；**未接入驱动**：VA-API 不提供 `refresh_frame_flags` / `RefOrderHint[8]` |
| AV1 ffmpeg 路径（`TVA_VA_PS_FILE=<正在解码的 IVF>`） | **IMPLEMENTED + DEVICE TESTED**：ffmpeg AV1 2K stored=30、4K 真实视频 stored=60；H.264/HEVC/VP8/VP9 回归不变；smoke 全 PASS。驱动从 IVF 取整个 temporal unit 并按 show_existing 映射提交（`tva_av1_stream.c`） |
| HEVC 参数集直取（`TVA_VA_PS_FILE` 扫描 VPS/SPS/PPS 并在首帧前提交） | **IMPLEMENTED + DEVICE TESTED**：ffmpeg HEVC 2K 30/30、4K 30/30、720p 90/90；无 PS 文件时仍 0 帧（fail-closed） |
| 参数集合成器的 extras 来源 | IMPLEMENTED（`vaapi/tva_hevc_parse.c`：从流自身 VPS/SPS/PPS 解析出全部 extras，并用“重建必须逐字节一致”自校验；无 PS 文件时仍无来源） |
| VP9（VA-API，ffmpeg 路径） | DEVICE TESTED：ffmpeg stored=90；smoke 90/90（无需改驱动） |
| VP8 帧前缀重建（`tva_vp8_frame.c`） | IMPLEMENTED + DEVICE TESTED：ffmpeg VP8 stored=90（此前 0）；前缀与整帧对 90 帧逐字节一致；smoke 走整帧透传仍 90/90 |
| slice header parser | NOT IMPLEMENTED |
| 编码后端真机验证 | **IMPLEMENTED + DEVICE TESTED**：`tva_va_enc_smoke 30 1280 720` 30/30 帧、40118 B；独立 ffmpeg 解回 1280x720、frame=30（需 daemon 启动时设 `TERMUX_ACCEL_VENC_BACKEND=venc.mediacodec`） |
| dma-buf / DRM PRIME / fence | NOT IMPLEMENTED —— 可行性探测 `tools/ahbprobe.c`（需在 Termux 原生侧运行）；设计与依赖见 `doc/VIDEOPIPE-DESIGN.md` |
| 性能基准 | IMPLEMENTED（`scripts/bench-vaapi.sh`）：H.264 720p ~92 fps、HEVC 2K ~46 fps、HEVC 4K ~41 fps（单次）、AV1 4K 真实视频 ~46 fps、VP9 720p ~96 fps、VP8 640x480 ~209 fps（smoke 全帧 sync、含 IPC 往返） |

截断检测的实测依据（`ce8d99a` 提交记录，2026-12-06）：1.2 MB 的流（参数集在开头）
90/90；38 B 的提取文件 90/90；只有一条跨窗口边界 NAL 的 fixture 被
`ps_nal_truncated` 拒绝。此后流式扫描与 NAL header/EPB 校验已实现并提交
（`16c4035`），上表两行已同步更新。

---


---

> 原文件：`doc/USAGE.md`

## termux-accel 使用方法

**版本**：v1（IPC 骨架 + 守护进程）
**适用**：Termux（非 root）、proot 容器（`--shared-tmp`）、Android aarch64

---

## 1. 这是什么

`acceld` 是 Termux 侧的一个守护进程。容器里的程序通过一个 Unix socket 连上它，
拿到一块**双方都映射的共享内存**，然后零拷贝地读写结果。

```
   容器内 (proot)                                  Termux
┌──────────────────────────────┐            ┌──────────────────────────┐
│  应用 / bridge               │            │  acceld                  │
│   ├ 连 Unix socket           │  控制面    │   ├ 监听 socket          │
│   ├ 收 memfd + eventfd       │◄──────────►│   ├ 建池（memfd）        │
│   └ 映射后零拷贝读环          │  数据面    │   ├ 一次性 SCM_RIGHTS 传 fd│
│                              │  =========►│   └ backend 写入槽位      │
└──────────────────────────────┘   环        └──────────────────────────┘
        socket: /tmp/termux-accel/termux-accel.sock
                == Termux $TMPDIR/termux-accel/termux-accel.sock
```

**当前能力边界（务必先读）：**

| 项 | 状态 |
|---|---|
| 共享内存环、fd 一次性握手、eventfd 唤醒 | ✅ 已实现 |
| 守护进程：单实例、会话并发、优雅退出、端点自检 | ✅ 已实现 |
| 健康探针（真跑通链路、逐帧校验） | ✅ 已实现 |
| 启动 / 停止 / 看护 / 开机自启 / runit 服务 | ✅ 已实现 |
| **真实硬件后端（MediaCodec / QNN / Vulkan）** | ❌ **尚未接入** |

也就是说：**管道是通的，但管道里流的目前是合成帧，不是视频或推理结果。**
默认后端 `null` 会写出合法的帧头和可校验的载荷，专门用来验证链路。
接入真实后端见 §13。

> 维护者注：此包在创作时**未经端到端运行验证**。首次运行请按 §4 逐步走，
> 用 §10 的探针确认，不要假定它一次就通。

---

## 2. 依赖

| 依赖 | 说明 |
|---|---|
| 内核 | Linux ≥ 4.x（需要 `memfd_create`、`eventfd`、`SCM_RIGHTS`）|
| 编译器 | 任意 C11 编译器（Termux 内 `pkg install clang` 或用 NDK）|
| 运行时 | 不需要 root、不需要额外库；只用 libc |
| 可选 | `termux-services`（runit 守护）、Termux:Boot（开机自启）|

---

## 3. 构建与安装

```sh
cd tva

## 构建（产出 build/acceld 与 build/accel-probe）
make

## 冒烟检查：打印端点、后端注册表、探针用法
make check
```

安装到 Termux 的 `$PREFIX/bin`（同时装上三个生命周期脚本）：

```sh
make install
## 等价于
##   install -m700 build/acceld       $PREFIX/bin/acceld
##   install -m700 build/accel-probe  $PREFIX/bin/accel-probe
##   install -m700 scripts/termux-accel-{start,stop,watchdog}.sh $PREFIX/bin/
```

自定义前缀（例如交叉编译后拷到别处）：

```sh
make install PREFIX=/data/data/com.termux/files/usr
```

---

## 4. 快速开始

```sh
## 1) 启动（会自动 etcd 复用、清残留、等就绪、跑一次真探针）
termux-accel-start

## 2) 确认健康（退出码 0 = 真的解码出了帧，不只是"端口通"）
accel-probe
echo $?

## 3) 进入容器后访问
proot-distro login debian --shared-tmp
## 容器内路径与 Termux 侧同一个目录：
ls -l /tmp/termux-accel/termux-accel.sock
```

停止：

```sh
termux-accel-stop
```

---

## 5. `acceld` 命令参考

```
acceld [-v|-q] [-t] [--sock <路径|目录>] [--synthetic-frames N]
       [--list-backends] [--print-endpoint] [-h]
```

| 选项 | 说明 |
|---|---|
| `--sock <路径\|目录>` | 指定端点。**目录**会得到固定的 `termux-accel.sock`（推荐）；以 `.sock` 结尾的**文件**路径按单文件模式使用（重启会换 inode） |
| `--synthetic-frames N` | 每个会话产出 N 帧合成帧后结束（`0` = 直到对端离开；默认 `0`）|
| `--list-backends` | 打印后端注册表与每个设备的默认后端/环境变量名，然后退出 |
| `--print-endpoint` | 打印解析后的 socket 路径，然后退出 |
| `-v` | debug 级日志（逐帧）|
| `-q` | 仅错误 |
| `-t` | 每行日志加本地时间戳 |
| `-h` | 帮助 |

**为什么推荐传目录而不是文件**：`bind()` 只能创建新 inode，每次重启 socket 的
inode 都会变；而 bind mount 钉的是 inode。挂载**单个 socket 文件**意味着每次重启
容器侧都会 `ECONNREFUSED`，直到重新挂载。挂载**目录**没有这个问题——目录 inode
稳定，换掉里面的 socket 不影响挂载。守护进程会在应答里回报自己的 `dev/ino`，
客户端核对不上就报错，把这种极难排查的故障变成一条明确的错误。

---

## 6. 环境变量

### 端点

| 变量 | 含义 | 优先级 |
|---|---|---|
| `--sock` | 命令行覆盖 | 1（最高）|
| `TERMUX_ACCEL_SOCKET` | 完整 socket 文件路径 | 2 |
| `TERMUX_ACCEL_SOCKET_DIR` | 目录，自动拼接 `termux-accel.sock` | 3 |
| `TMPDIR` | 目录前缀 | 4 |

`TMPDIR` 回退链：`$TMPDIR` → `/tmp` → `/data/data/com.termux/files/usr/tmp`。
adb 注入的 `/data/local/tmp` **视为未设置**（那不是我们要的目录）。

### 后端选择

```
TERMUX_ACCEL_VDEC_BACKEND=<名字>
TERMUX_ACCEL_VENC_BACKEND=<名字>
TERMUX_ACCEL_NPU_BACKEND=<名字>
TERMUX_ACCEL_GPU_BACKEND=<名字>
TERMUX_ACCEL_CL_BACKEND=<名字>
```

取值是**后端注册表里的名字**。`acceld --list-backends` 会列出可用项。
**永不致命**：请求的后端不存在时会回落到软件兜底（当前是 `null`），
会话不会因为缺后端而失败——这是刻意的设计，可用性优先。

### 脚本

| 变量 | 用于 | 默认 |
|---|---|---|
| `TERMUX_ACCEL_LOG` | start / watchdog 日志 | socket 目录内 |
| `TERMUX_ACCEL_START_WAIT` | start 等待就绪秒数 | `10` |
| `TERMUX_ACCEL_ARGS` | 追加给 `acceld` 的参数 | 空 |
| `TERMUX_ACCEL_BIN` | `acceld` 路径 | `$PATH`，再回退 `build/` |
| `TERMUX_ACCEL_PROBE` | `accel-probe` 路径 | 同上 |
| `TERMUX_ACCEL_WD_INTERVAL` | 看护探针间隔秒 | `5` |
| `TERMUX_ACCEL_WD_MAX_FAILS` | 连续失败多少次后重启 | `5` |
| `TERMUX_ACCEL_WD_COOLDOWN` | 重启多少次后暂停 | `10` |
| `TERMUX_ACCEL_WD_GRACE` | 首次允许重启前的宽限秒数 | `45` |

---

## 7. 客户端协议（写 bridge 的人看）

**协议 v2**：**双向**。v1 只有一个环（守护进程产出、客户端消费），
所以推理和编码这类"**客户端必须先提供输入**"的场景在 v1 里**结构上不可能**。
v2 增加一条 uplink 环，一个会话可以既提交输入、又收取结果。

控制面走 socket，数据面走共享内存。字节序：**本机序**（同机双方，无需转换）。

### 7.0 两个环

| 环 | 方向 | 谁是生产者 | 用途 |
|---|---|---|---|
| `TVA_RING_DOWN` (0) | 守护进程 → 客户端 | 守护进程 | 解码结果、推理输出 |
| `TVA_RING_UP` (1) | 客户端 → 守护进程 | 客户端 | 码流、推理输入 |

两端各自只有一个方向可写，另一个方向只读。API 会**强制**这一点
（`tva_can_produce()` / `tva_can_consume()`）：方向搞反会得到一个干净的失败，
而不是两个写者抢同一个 `head`。

两个环各有**独立 eventfd**。共用一个会让每次通知都唤醒错误的一侧，
白白多一轮 poll。

### 7.1 请求（客户端 → 守护进程）

**先发 32 字节固定前缀**（v1 就是这个，永远不变）：

```c
struct accel_hello_v1 {
    uint32_t magic;           // 0x4143434C  ('ACCL')
    uint32_t version;         // 1 或 2
    uint32_t device;          // 0=VDEC 1=VENC 2=NPU 3=GPU 4=CL
    uint32_t want_slots;      // downlink 环深，2..32
    uint64_t want_slot_size;  // downlink 每槽字节数，4096..64MiB
    uint64_t token;           // 任意值，回传用于校验
};
```

**v2 客户端**在前缀之后再发 16 字节扩展：

```c
    uint64_t want_up_slots;      // uplink 环深；0 = 不要 uplink
    uint64_t want_up_slot_size;  // uplink 每槽字节数
```

> ⚠️ **守护进程必须先读前缀、看 `version`、再决定多读多少**。
> 无条件读完整 v2 结构是错的：真实 v1 客户端只发 32 字节，
> 守护进程会永远等那多出来的 16 字节——连接建立后毫无反应。

**版本协商是区间，不是相等**：守护进程接受 `[1 .. 2]` 并取较小值。
这样一端单独升级不会打断另一端。客户端版本高于守护进程时会被**钳到**守护进程的
版本，并据此降级自身行为。

### 7.2 应答（守护进程 → 客户端）

先发一个固定 64 字节应答，**然后**才传 fd：

```c
struct accel_reply {
    uint32_t magic;       // 0x41434C52 ('ACLR')
    uint32_t status;      // 0 = 通过
    uint32_t version;     // 协商结果（<= 客户端版本）
    uint32_t caps;        // 见下表
    uint32_t slots;       // 实际授予的 downlink 环深
    uint32_t up_slots;    // 实际授予的 uplink 环深；0 = 无
    uint32_t backend_len; // 紧随其后的后端名字节数
    uint32_t reasons_len; // 紧随其后的人类可读原因字节数
    uint64_t slot_size;
    uint64_t up_slot_size;
    uint64_t token;
    uint64_t _rsvd;
};
```

`status != 0` 时**不会**有 fd 传递，且 `reasons_len` 字节是文本原因，可打印。

| `status` | 含义 |
|---|---|
| 0 | 通过 |
| 1 | magic 错 |
| 2 | 版本低于最低支持 |
| 3 | device 未知 |
| 4 | 几何参数越界 / 后端需要 uplink 但没提供 |
| 5 | 没有可用后端 |
| 6 | 内部错误 |

`caps` 位：

| 位 | 名 | 含义 |
|---|---|---|
| 0 | `ACCEL_CAP_UPLINK` | 有 uplink 环可用 |
| 1 | `ACCEL_CAP_FENCE` | 遵守 fence |
| 2 | `ACCEL_CAP_MULTI_SLOT` | 允许一帧以上在途 |

**为什么应答要单独存在**：客户端在 `mmap` 之前就知道自己真正拿到了什么
（几何、版本、能力），而不是先映射再猜。后端名字也在这里返回，便于日志。

### 7.3 fd 传递

然后一条 `sendmsg`，携带 **3 个 fd**（memfd、downlink eventfd、uplink eventfd）
和元数据。没有 uplink 的会话只带 2 个：

```c
struct tva_handoff_meta {
    uint64_t slot_size;     // downlink 实际分配
    uint64_t map_size;      // 应 mmap 的总大小
    uint32_t nslots;        // downlink
    uint32_t version;       // TVA_VERSION = 2
    uint64_t token;         // 回传
    uint64_t ep_dev;        // 监听 socket 的 st_dev
    uint64_t ep_ino;        // 监听 socket 的 st_ino
    uint64_t up_slot_size;  // uplink；0 = 无
    uint32_t up_nslots;     // uplink；0 = 无
    uint32_t _rsvd;
};
```

**必须核对 `token`**；`ep_dev/ep_ino` 非 0 时**应当**与你 `stat()` 自己连的路径
结果比对——不一致说明该路径不指向应答你的那个端点（典型的 bind-mount 失效）。

### 7.4 内存布局

```
[控制块 4096 B][downlink 环 N 槽][uplink 环 M 槽]
                 ^ring[0].offset   ^ring[1].offset
每槽 = 64 B 头 + payload（64 B 对齐）
```

```c
struct tva_ctl {                 // 映射起始处
    uint32_t magic;              // 0x54564132 ('TVA2')
    uint32_t version;            // 2
    uint32_t nrings;
    uint32_t flags;
    uint64_t map_size;
    uint64_t total_produced;
    uint64_t total_consumed;
    struct tva_ring_desc ring[2];
};

struct tva_ring_desc {           // 每环一个，恰好 256 B
    uint32_t nslots, slot_stride;
    uint64_t slot_size, offset;  // offset 从映射起点算
    uint64_t produced, consumed;
    uint64_t starved_ns;         // 消费者等数据的耗时
    uint64_t blocked_ns;         // 生产者等空槽的耗时
    uint64_t head;               // 生产者所有（独立 cacheline）
    uint64_t tail;               // 消费者所有（独立 cacheline）
};
```

`starved_ns` / `blocked_ns` 是一对诊断量：**前者说明对端慢，后者说明自己快过头**，
两者都为 0 说明两侧速率匹配。排查性能问题先看这两个。

### 7.5 环的所有权语义（**不要改坏**）

每个环各自独立遵守：

```
slot[i].seq 初值 = i
生产者发布      : seq = p + 1      // p = 刚写入的位置
消费者归还      : seq = p + N      // N = 该环的 nslots
```

- 生产者等 `slot[p % N].seq == p`（槽空闲）才写；
- 消费者等 `slot[c % N].seq == c + 1`（槽就绪）才读。

**无锁，且慢消费者永远不会被覆写。** 消费者唯一的共享内存写入就是归还那一次
`seq` 存储——这就是一帧的全部成本。

### 7.6 帧头

每个 payload 起始处：

```c
struct accel_frame_hdr {
    uint32_t magic;   // 0x46524D32 ('FRM2')
    uint32_t kind;    // 0=合成帧；1=对某次提交的回显；真实后端自定义
    uint64_t seq;     // 提交序号，从 1 开始
    uint64_t len;     // 总字节数（含本头）
    uint64_t fence;   // dma-fence，0 = CPU 已完成
};
```

**`seq` 是最重要的字段**：**一次提交和它的结果用同一个 `seq`**。
它让消费者把结果和"哪次提交"对上，**完全不依赖后端的输出顺序**。
解码器会重排序、NPU 可能乱序完成，靠输出顺序配对迟早出错；
靠 `seq` 配对永远正确。

### 7.7 会话生命周期

1. 客户端 `connect`
2. 客户端发 hello（v1 32 B / v2 48 B）
3. 守护进程发 `accel_reply`（+ 后端名 / 拒绝原因）
4. 守护进程发 3 个 fd
5. 双向跑；客户端在 uplink 上提交、在 downlink 上收取
6. 客户端 `close()` → 守护进程把剩余结果让客户端排空后结束会话

客户端**提前关闭是正常行为**（拿够了就走），守护进程会把它归类为"对端离开"，
而不是故障。

---

## 8. 后台运行与守护

四种方式，按场景选。

| 方式 | 适用 | 存活能力 |
|---|---|---|
| A. `nohup` + start 脚本 | 手动临时起 | Termux 进程被杀即止 |
| B. **watchdog 看护** | 长期跑，要自愈 | 崩了自动拉起 |
| C. **termux-services (runit)** | 要系统级管理（`sv status`）| 崩了自动拉起，日志自动轮转 |
| D. **Termux:Boot** | 开机自启 | 重启设备后自动回来 |

可以组合：**C（守护）+ D（开机）** 或 **B（看护）+ D（开机）**。
不要同时用 B 和 C，两个守护会互相打架。

### A. 手动起

```sh
termux-accel-start          # 已在跑且健康则复用，不会重复启动
termux-accel-stop
```

`start` **不是**只看进程存活：它跑真探针。所以"进程在、但不干活"会被判为未就绪。

### B. 看护（推荐给非 runit 场景）

```sh
nohup termux-accel-watchdog >> $TMPDIR/termux-accel/watchdog.out 2>&1 &
```

行为：

- 每 `TERMUX_ACCEL_WD_INTERVAL` 秒跑一次真探针；
- 连续失败 `MAX_FAILS` 次 → 调 `termux-accel-start` 重启；
- 重启 `COOLDOWN` 次仍不见健康 → **暂停并等人处理**（防止崩溃循环把设备拖死）；
- 首次重启受 `GRACE` 保护（给守护进程启动时间）；
- 单实例：用原子 `mkdir` 加锁。锁放在 socket 目录内——Termux 回收 `$TMPDIR`
  时锁一起没了，无害。

**退出码 7（端点 inode 不一致）只告警、绝不重启**：那是挂载/配置问题，
重启只会增加无谓抖动。

看护日志：`$TMPDIR/termux-accel/termux-accel-watchdog.log`

### C. termux-services（runit）

```sh
pkg install termux-services

mkdir -p $PREFIX/var/service/termux-accel/log
cp scripts/termux-service/run $PREFIX/var/service/termux-accel/run
ln -sf $PREFIX/share/termux-services/svlogger $PREFIX/var/service/termux-accel/log/run
chmod +x $PREFIX/var/service/termux-accel/run

sv-enable termux-accel

## 管理
sv status termux-accel
sv down   termux-accel
sv up     termux-accel
tail -f $PREFIX/var/log/sv/termux-accel/current
```

`run` 脚本用 `exec acceld -t 2>&1`：runit 要求服务**前台运行、不 fork**，
`acceld` 本来就是（只有 `nohup` 才让它脱离）。stderr 合并进 stdout 是因为
runit 只捕获 stdout。

### D. 开机自启（Termux:Boot）

```sh
mkdir -p ~/.termux/boot
cp scripts/termux-accel-boot.sh ~/.termux/boot/
chmod +x ~/.termux/boot/termux-accel-boot.sh
```

需要先在设备上**手动打开一次 Termux:Boot 应用**，否则 Android 不会把开机
广播给它。脚本内含 20 秒沉降等待——开机瞬间 `$TMPDIR` 和共享目录可能还没就绪，
起太早会产出一个看起来像守护进程 bug 的假故障。

---

## 9. 日志

| 来源 | 位置 |
|---|---|
| `acceld`（手动/start 方式）| `$TMPDIR/termux-accel/termux-accel.log` |
| `termux-accel-watchdog` | `$TMPDIR/termux-accel/termux-accel-watchdog.log` |
| runit | `$PREFIX/var/log/sv/termux-accel/current` |

关键日志行（可用于脚本匹配）：

```
listening on /tmp/termux-accel/termux-accel.sock      <- 启动成功标记
listening endpoint: dev=... ino=...
[1] hello: device=VDEC slots=8 slot_size=65536 backend=null (...)
[1] handoff ok: 8 slots x 65536 B (map 528384 B), ep ...:...
[1] session end: produced=30 consumed=30 bytes=1966080
```

`-v` 打开逐帧级 debug；默认 info 级不产生逐帧输出（逐帧同步写盘会拖慢热路径）。

---

## 10. 探针与排障

```sh
accel-probe [端点] [帧数]
```

不传参数时按守护进程同样的优先级解析端点。`accel-probe --help` 看完整说明。

### 退出码表

| 码 | 含义 | 该怎么办 |
|---|---|---|
| `0` | 健康（≥1 帧且逐帧校验通过）| — |
| `1` | 端点不存在 / 连接失败 | 守护进程没起，或 socket 被删 |
| `2` | 连上了但握手或 fd 传递失败 | 守护进程或后端有问题，看日志 |
| `3` | 探针用法错误 | 参数写错了 |
| `4` | 帧到了但校验失败 | **真 bug**：环或后端写坏了数据 |
| `7` | 端点身份不一致 | **挂载 / 配置问题**，重启无用，修挂载 |
| `8` | 握手正常但一帧都没有 | "看着健康、啥也不干"，看 §9 日志 |

### 常见故障

| 现象 | 原因 | 处理 |
|---|---|---|
| 容器内 `ECONNREFUSED` | 挂了单个 socket 文件而守护进程重启过 | 改为挂载**目录**；或重挂 |
| 探针退出 7 | 路径指向的不是应答的端点 | 修 bind mount，让两端 stat 到同一个 socket |
| 探针退出 8 | 后端没产出 / 环没起来 | `acceld -v` 看 `handoff ok` 与 `session end` 行 |
| 容器侧无权限连接 | 目录缺 search 权限 | 守护进程已把目录设为 `01777`；若被外部改动需恢复 |
| `another instance already serves ...` | 已有实例（flock 生效）| 正常。先 `termux-accel-stop` |

---

## 11. 目录布局

| 路径 | 内容 |
|---|---|
| `$TMPDIR/termux-accel/termux-accel.sock` | 控制 socket |
| `$TMPDIR/termux-accel/termux-accel.sock.lock` | 单实例锁（flock）|
| `$TMPDIR/termux-accel/termux-accel.log` | 守护进程日志 |
| `$TMPDIR/termux-accel/termux-accel-watchdog.log` | 看护日志 |
| `$TMPDIR/termux-accel/watchdog.lock/` | 看护单实例锁（目录）|

容器内视角（`proot-distro --shared-tmp`）：`/tmp/termux-accel/` 下同样一份。
**一条路径，两端通用。**

---

## 12. 权限模型

| 对象 | 模式 | 原因 |
|---|---|---|
| socket 文件 | `0666` | PRoot 容器与 Termux 同 uid，本无障碍；chroot/LXC 可能以 root 运行，需能连上 |
| socket 所在目录 | `01777` | 文件模式不够——容器进程还需要**目录的 search 权限**；sticky 位防止他人替换/删除 socket |

真实部署可收紧到特定 gid。

---

## 13. 接入真实后端

在后端抽象里加一个实现并注册即可，其余（内存池、调度、同步、协议）完全复用。

```c
#include "accel.h"

static int vdec_execute(void *ctx, accel_task_t *t) {
    /* 解码结果直接写进 t->out —— 零拷贝，不要中间 buffer */
    struct accel_frame_hdr *h = t->out;
    h->magic = ACCEL_FRAME_MAGIC;
    h->kind  = 1;                 /* 你自己的类型标记 */
    h->seq   = t->seq;
    h->len   = t->out_cap;
    h->fence = 0;

    /* ... 让 MediaCodec 把 NV12 写进 h 之后 ... */
    t->out_len = t->out_cap;
    return 0;
}

static const accel_backend_ops_t backend_vdec = {
    .name = "vdec.mediacodec",
    .device = ACCEL_VDEC,
    .init = my_init,
    .context_create = my_ctx_create,
    .execute = vdec_execute,
    .sync = my_sync,
    .context_destroy = my_ctx_destroy,
    .health = my_health,
};

/* 启动时 */
accel_backend_register(&backend_vdec);
```

启用：

```sh
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec acceld -v -t
```

约定：

- `execute()` 必须把结果写进 `task->out`，**不要另开缓冲再拷**（那会把零拷贝设计废掉）；
- `execute()` 应设 `task->out_len`；
- 异步实现设 `fence`（非 0），消费者据此等待；
- 图编译慢的后端（QNN）应把耗时放在 `context_create()` / `init()`，别放在 `execute()`；
- 永远**同时注册一个软件兜底**。

---

## 14. 已知边界与红线

### 边界

1. **没有真实后端**。这是当前最大的空白，`TERMUX_ACCEL_*_BACKEND` 全部解析到 `null`。
2. **共享内存是 `memfd`（匿名 shmem），不是 dma-buf。** 在非 root 的 `untrusted_app`
   域下，`/dev/dma_heap/*` 的**写打开被 SELinux 拒绝**（`system` 堆允许只读打开，
   其余连 `stat` 都 `EACCES`）。若某后端（NPU）需要物理连续内存，必须先解决
   dma-buf 获取路径——建议由 Termux 侧代分配后经 `SCM_RIGHTS` 下发，
   这样容器侧仍不需要任何权限。
3. **协议只定义了单向**（守护进程产出 → 客户端消费）。双向（客户端投递推理输入）
   尚未定义，需要时扩展 `accel_hello` 与环的方向位。
4. **张量描述符是占位**（`struct tva_tensor`），环本身不使用它。

### 红线

1. **容器侧不得出现任何带路径的 syscall 热路径。** 实测：已打开 fd 上的
   `write` 约 0.23 µs，而 `open`/`stat` 一类需路径翻译的调用约 **110 µs**——
   相差约 600 倍。4K60 的预算是 16.7 ms/帧，**每帧 150 次路径调用就能吃光全部预算**。
   所有路径必须在建连阶段解析一次，之后只用 fd 和共享内存。
2. **容器侧不得 `ioctl` 任何设备节点。** 驱动操作全部下沉 Termux 侧。
3. **缓存一致性**：任何跨设备交接都必须显式 sync。缺 sync 表现为花屏或错值——
   正确性优先于性能。
4. **不要改环的 `seq` 语义**（§7.4）。改错会静默丢帧或覆写。
5. **不要为"省一次 eventfd"改成纯自旋。** 实测 eventfd 机制本身仅约 0.43 µs，
   而跨进程唤醒约 25–35 µs 是调度器成本；自旋省不掉它，反而烧 CPU。

---

> 原文件：`doc/VAAPI.md`

## VA-API 桥（容器侧）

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
## export TVA_VA_SOCKET=/tmp/termux-accel/termux-accel.sock   # 可选覆盖
## export TVA_VA_DEBUG=1                                       # 驱动 trace
## export TVA_VA_SLOT_BYTES=12533760                           # 4K 需要放大下环
```

自检：

```sh
vainfo
##   vainfo: Driver version: termux-accel VAAPI bridge (MediaCodec)
##   VAProfileH264High : VAEntrypointVLD        ← 7 个 profile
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
## Termux 侧
export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec ./build-ndk/acceld -v &
## 容器侧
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

---

> 原文件：`doc/H264-PPS-L0-VALIDATION.md`

## H.264 PPS L0 默认值验证报告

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
## 构造器自检（应输出 68cb83cb20）
/tmp/psgen 2 > /tmp/g2.bin ; /tmp/psgen 0 > /tmp/g0.bin

## L0=2
TVA_VA_SPS_SYNTH=1 TVA_VA_PS_FILE=/tmp/g2.bin TVA_VA_DEBUG=1 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f h264 -i testdata/h264_baseline.h264 -an -f null -
## → stored=90

## L0=0
TVA_VA_SPS_SYNTH=1 TVA_VA_PS_FILE=/tmp/g0.bin ...
## → stored=3
```

---

## 第六轮：构造器严格化、路径优先级、自动回归（2026-12-06 16:03）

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

## 第七轮：测试可信化与 picture 生命周期（2026-12-06 16:15）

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

---

> 原文件：`doc/NEXT-ROUND-BRIEF.md`

## 交给外部模型的任务简报（H.264 PPS 收尾）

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
## 容器内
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

---

> 原文件：`doc/REMAINING-WORK.md`

## termux-accel 未完成、欠缺与待修改项汇总

> 生成：2026-12-06 12:50 (Asia/Shanghai)
> 基线：分支 `debug/ffmpeg-syncsurface-stall`，HEAD `94910a9`
> 用途：交给外部模型分析。文档只描述**尚未完成**的部分。

---

## A. 已完成并实测通过（不要重做，也不要质疑）

链路：`VA-API 客户端 → tva_drv_video.so → Unix socket + memfd 双环 → acceld（Termux 原生）→ MediaCodec（NDK ByteBuffer 模式）`

**smoke 测试路径**（码流自带参数集，驱动按 NAL 拆分提交）全部实测通过，
帧数 `stored == synced == VCL 单元数`：

| 编码 | 分辨率 | 帧数 |
|---|---|---|
| H.264 | 1280×720 / 810×1440 / 1282×722 | 各 90/90 |
| HEVC | 2560×1440 / 3840×2160 | 各 30/30 |
| AV1 | 2560×1440 / 3840×2160 | 各 30/30 |

**已成型的组件**：

- `vaapi/tva_va.c`：完整 `VADriverVTable`（33 个真实实现 + 生成的空桩），`vaCreateSurfaces2`、`vaDeriveImage`、`vaMapBuffer2`、`vaSyncSurface` 均可用。
- `vaapi/tva_h264_sps.c`：H.264 SPS/PPS 合成器（bit writer + Exp-Golomb + 防竞争字节），**已验证正确**：用其输出拼真实 IDR slice，软件 ffmpeg 能解出 1280×720。
- `src/backend_mediacodec.c`：`vdec.mediacodec` 解码后端，seq 当 PTS 往返，帧-面精确配对。
- `vaapi/tva_va_smoke.c`：解码验收工具（h264/hevc/av1）。
- `src/backend_mediacodec_enc.c`：`venc.mediacodec` 编码后端（**从未产出过码流**，见 C2）。

---

## B. 阻塞性问题（P0）

### B1. ffmpeg 的 VA-API 解码路径：H.264 只解出 3 帧后停滞

**现象**（实测，单次复现，可重复）

```text
[tva-va] declared to daemon: codec=0 1280x720 profile=13
[tva-va] synthesised SPS+PPS (21 bytes) after DECCFG
[tva-va] stored frame seq=3 -> surface 1 (1382400 bytes)
[tva-va] stored frame seq=4 -> surface 2
[tva-va] stored frame seq=5 -> surface 3
[tva-va] SyncSurface(4): no frame arrived
ffmpeg exit 251
```

daemon 侧计数：

```text
入队 12 (seq 3..14) · dequeueOutputBuffer 219 次
TRY_AGAIN_LATER 214 次 · 真实 VIDEO 输出 3 帧 · results 5 (2 FORMAT + 3 VIDEO)
```

**已排除（均有实测证据，勿重复排查）**

| 假设 | 排除依据 |
|---|---|
| `pump_drain` 被 `pump_uplink` 饿死 | `src/acceld.c` 服务循环中 `pump_drain` 是**无条件**调用 |
| 合成 SPS 字段与真实 SPS 不符 | 实测 `poc_type=2 log2fn=0 nref=3 w_mbs=79 h_mbs=44`，与真实 SPS 逐项一致（`log2poc=12` 是 `poc_type=2` 下语法中不存在的字段，builder 已正确跳过） |
| 参数集内容有误 | 同一套合成参数集 + 12 个真实 slice，**软件 ffmpeg 解出 12 帧** |
| seq 映射错乱 | 入队 seq 3–14、出帧 seq 3/4/5、stored 与 daemon 输出一一对应，零未匹配 |
| downlink 丢失 | daemon results 5 == 驱动收到 5 |
| 输入未到达 | 12 个 seq 全部 `queued`，`cap=8847360` 远大于输入长度 |

**结论**：分类 **B**（输入已提交，MediaCodec 停止输出）。且已收敛为
「参数集内容够用，失败在**递交方式**」。

**待验证的主假设 H1**：合成的 SPS/PPS 作为**独立上行单元**递交并被后端累积进 CSD，
与首个 IDR slice 不在同一个 access unit。部分高通解码器只在
「参数集 + 首个 IDR 同属一个 access unit」时进入正常解码状态，否则解出最初几帧后静默停止。

**建议的最小改动**：`vaapi/tva_va.c` 的 `tva_EndPicture()` 合成参数集分支 ——
首个 picture 时，把 SPS/PPS 与当前 slice 拼成**一个**上行单元提交。
不触碰 backend、不触碰 IPC、仅 `TVA_VA_SPS_SYNTH=1` 路径生效。

**次假设 H2**：`mc_submit_csd()` 在 codec 已 start 后的提交方式不被该解码器接受
（需确认是否使用 `AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG`，以及是否在 start 之前提交）。

**验收标准**：`TVA_VA_DEBUG=1` 日志中 `stored frame` ≥ 90，且 `ffmpeg` 解出 90 帧。
**不得**以 exit code 或 `frame=90` 单独判定（软解回落也给这两个值）。

### B2. ffmpeg 路径对所有非 H.264 编码完全不可用（参数集根本没转发）

**现象**（实测）

HEVC 2560×1440：

```text
[tva-va] declared to daemon: codec=1 2560x1440 profile=17
[tva-va] EndPicture: 67461 bitstream bytes, first=2801af08
[tva-va] SyncSurface(1): no frame arrived
daemon: 入队 3 · 真实出帧 0 · session end: 0 results (0 B)
```

`0x28 >> 1 & 0x3f = 20` = `IDR_N_LP`，`0x02 >> 1 = 1` = `TRAIL_R`。
**首批就是 VCL NAL，前面没有 VPS(32)/SPS(33)/PPS(34)。**

**根因**：ffmpeg 的 VA-API 解码路径**不转发任何参数集**；本项目的合成器只实现了 H.264，
因此 HEVC/AV1/VP8/VP9 拿到的是无参数集的裸 slice。MediaCodec 连 FORMAT 帧都不吐。

**对照关系（重要）**

| 编码 | 参数集 | MediaCodec 输出 |
|---|---|---|
| H.264 | 有（合成） | 3 帧后停滞 |
| HEVC | 完全没有 | 0 帧，连格式帧都没有 |

**待完成**：为 AV1（sequence header OBU）、VP8/VP9（keyframe header）实现参数集合成，
**或**找到让 ffmpeg 转发参数集的途径。

**2026-12-27 更新：HEVC 已通过另一条路径打通。** 驱动在
`TVA_VA_PS_FILE=<含 VPS/SPS/PPS 的 HEVC 文件>` 时扫描并取用真实参数集
（不做合成，避免 VA-API 缺失字段的问题），在首个 slice 前作为 CSD 提交：
ffmpeg HEVC 2K/4K 各 30/30、720p 90/90。无该环境变量时行为不变（fail-closed，0 帧）。
AV1（2026-12-27 更新）：frame header 合成器已实现（`tva_av1_frame.c`，样本/生成流
176/176 帧逐字节一致），但它仍未接入驱动——VA-API 的 picture buffer 不提供
`refresh_frame_flags`、`RefOrderHint[8]`、`tile_size_bytes_minus_1`、`tg_start/tg_end`。

实际采用另一条路让 ffmpeg AV1 通了：`TVA_VA_PS_FILE=<AV1 IVF>`，驱动从 IVF 读
**整个 temporal unit**（sequence header + frame header + tile data）提交，并按
show_existing 语义把 MediaCodec 输出路由到被显示帧的 VA surface
（`vaapi/tva_av1_stream.c`，`av1_decode_picture`）。ffmpeg AV1 实测 stored=30（2K）、
stored=60（4K 真实视频）。前提是 IVF 必须与 ffmpeg 正在解的流一致（逐帧交叉校验会拒绝）。

限制：每个 TU 恰好显示一帧；不支持 hidden-only TU / TU 中间先显示再 hidden 的形状；
`TVA_VA_PS_FILE` 未设置时 fail-closed；合成器仍保持独立未用。

`VAPictureParameterBufferHEVC` 内嵌了 SPS/PPS 等价字段，技术上可行；
AV1 可从 `VADecPictureParameterBufferAV1` 重建 sequence header。

**验收标准**：各编码在 ffmpeg 路径下 `stored frame` > 0，且与 B1 修复后一致达到满帧。

> **顺序建议**：先验证 B1 的 H1（H.264 就能从 3 帧变 90 帧），再按同一模式扩 B2。
> 否则 B2 做完大概率也是「3 帧后停」，等于在未验证的假设上叠加工作量。

---

## C. 欠缺的功能（P1）

### C1. VA-API 能力公布是硬编码，未与实测对齐

 的静态表 `k_prof_entries[]` 公布 **8 个 VLD + 4 个 EncSlice**：

```
VLD : H264 ConstrainedBaseline / H264 Main / H264 High
      HEVC Main / HEVC Main10
      VP8 Version0_3 / VP9 Profile0
      AV1 Profile0
EncSlice: H264 ConstrainedBaseline / H264 Main / H264 High / HEVC Main
```

实测支撑情况：

| profile | 实测状态 |
|---|---|
| H264 ConstrBaseline / Main / High | ✅ smoke 通过（ConstrainedBaseline 实际用的就是这个流） |
| HEVC Main | ✅ smoke 通过 |
| **HEVC Main10** | ❌ **从未测过 10-bit 码流** |
| **VP8 / VP9** | ❌ 从未测过（见 C3） |
| **AV1 Profile0** | ✅ 2K/4K smoke 通过 |
| **EncSlice ×4** | ❌ 从未产出过码流（见 C2） |

**需要修改**：对外公布集合必须等于实测通过集合。未验证的先移除或显式标注。
`vaQueryConfigProfiles` / `vaQueryConfigEntrypoints` / `vaGetConfigAttributes` / `vaCreateConfig` 的
一致性与拒绝路径也需要一并梳理。

### C2. 编码后端从未在真机产出码流

`src/backend_mediacodec_enc.c`（471 行）已注册为 `venc.mediacodec`，
`--list-backends` 可见，协议级验证过（7 units 与 daemon 精确配对），
**但从未产出过一个字节的码流**。`vaapi/tva_va_enc_smoke` 已存在但从未在真机上跑通。

已知风险点（全部未经真机确认）：

- `AMEDIAFORMAT_KEY_PROFILE` 的映射值是否被该设备接受
- 字面键 `"prepend-sps-pps-to-idr-frames"`
- `AMEDIACODEC_CONFIGURE_FLAG_ENCODE` 下 NV12（color-format 21）输入颜色格式是否被接受
- 编码器实际选择（硬编 vs 软编）
- PTS 单调性与 EOS 处理

**验收标准**：产出 ≥ 30 帧、文件非空、能被独立 ffmpeg 解码回原始分辨率。

### C3. VP8 / VP9 从未端到端测过

- `vaapi/tva_va_smoke.c` 只接受 `h264|hevc|av1` 三个参数（第 106–107 行）。
- 仓库已有 `testdata/vp9_720p.ivf`，从未跑过。
- AV1 修复时引入的「非 NAL 编码整包提交」路径同样覆盖 VP8/VP9，所以**可能已经能用，但没有证据**。

**需要修改**：smoke 支持 `vp8|vp9`，按 IVF 拆帧（文件头 32 B 后每帧 12 B 头 + payload），
不得把 IVF 文件头直接送进 MediaCodec，不得给 VP8/VP9 payload 加 Annex-B 起始码。

### C4. `sniff_codec()` 无法识别 AV1/VP8/VP9

`src/backend_mediacodec.c` 的 `sniff_codec()` 只能从 Annex-B 起始码读 NAL 头，
因此只能识别 H.264 与 HEVC。客户端若发 `ACCEL_CODEC_UNKNOWN` 并推 AV1，
sniff 返回 -1，解码器停在默认的 H.264。

当前不是故障（驱动总是先发显式 DECCFG，且已修复为「显式声明优先于 sniff」），
但这是**协议层的静默错误路径**。

**需要修改**：要么能识别 AV1 OBU 头与 VP8/VP9 关键帧头，要么在
`ACCEL_CODEC_UNKNOWN` + 非 NAL 数据时明确拒绝并返回错误。

### C5. `accel-client --file` 未实现，harness 的 real decode 仍 SKIP

`scripts/harness.sh` 中 real decode 依赖 `accel-client --file`，该参数从未实现。
这是一条**与 VA-API 路径完全独立的入口**（内置参考客户端），当前为空。

**验收标准**：能读文件、按编码拆分（H.264/HEVC 按 Annex-B、IVF 按帧）、发 DECCFG、
带 PTS、发 EOS、处理 ACCEPTED/PRODUCED 与背压、统计输出帧数；harness 该项不再 SKIP。

---

## D. 需要修改的既有设计（P2）

### D1. 每个会话多一次无用的 decoder 创建

`mc_context_create()` 先以猜测的 H.264 / 1920×1080 配置一次 decoder，
随后 DECCFG 到达再 stop/delete 重建。日志可见：

```text
[mc] configure#1 caller=context_create codec=0 mime=video/avc 1920x1080 declared=0x0
[mc] configure#2 caller=deccfg         codec=4 mime=video/av01 3840x2160 declared=3840x2160
```

**历史教训**：曾尝试「完全不猜、首次使用时才配置」（提交 `8f3076b`），
**导致四种格式全部零帧并已 revert**（`aac1c05`）。原因是删掉 `mc_context_create` 的配置后，
「首次使用时建 codec」的路径没有被走到 —— **不是思路错，是实现错**。

**若要重做**：必须先在 `mc_context_create`、DECCFG 分支、首个数据单元三处
各加一条无条件日志，确认路径被走到，再改逻辑。

### D2. 多 context 交错会互相冲掉 CSD

daemon 会话按**驱动实例**建立，而 `dec_cfg_sent` / `ps_sent` 按 **context**。
两个 context 交替使用时会各自触发 DECCFG 重建，后者的重建清掉前者的 CSD。
单 context（ffmpeg 的实际用法）不受影响。

### D3. 同一 context 内第二次 EOS 不会重发

`eos_sent` 置位后不再清零，第二次 flush 不会发送。EOS 后重开解码的场景未覆盖。

### D4. 链路不重连

`vaapi/tva_va.c` 的 `link_of()` 用 `link_tried` 只打开一次。
daemon 因 `IDLE_END_MS`(30 s) 结束会话后，驱动侧 `d->link.ch` 仍非 NULL，
后续提交全部失败且无法恢复。

### D5. dma-buf / DRM PRIME / fence 全部缺失

- `vaAcquireBufferHandle` / `vaReleaseBufferHandle` / `vaExportSurfaceHandle` 返回
  `VA_STATUS_ERROR_UNIMPLEMENTED`（`tva_va.c` 第 1788 / 1794 / 1802 行）。
- 原因：`/dev/dma_heap/*` 的写打开在 `untrusted_app_25` 域下被 SELinux 拒绝（实测 9 个 heap 全部拒绝）。
- 帧传输是 **memcpy 到 memfd**，每帧一次拷贝。
- `accel_frame_hdr.fence` 恒为 0。

**待确认**：ffmpeg 的 `-hwaccel_output_format vaapi` + `hwdownload` 是否需要
`vaExportSurfaceHandle`。当前 hwdownload 测试因 B1 未通过，**该依赖关系尚未验证**。

### D6. 完全没有性能数据

无一帧 FPS / 延迟 / CPU / RSS / 丢帧数据。文档要求至少 720p / 2K / 4K 各三次，
取 min / median / max。

---

## E. 复现环境与命令

**必须在 Termux 原生侧运行的 daemon**（PRoot 内 MediaCodec 首次取 buffer 会撞
gralloc-mapper 并 SIGABRT 134）：

```sh
pkill -f build-ndk/acceld; sleep 1
TVA_MC_TRACE=1 TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec \
  <rootfs>/home/CELEFT/dsh/qq/termux-accel/build-ndk/acceld -v -t \
  > /data/data/com.termux/files/usr/tmp/acceld.log 2>&1 &
```

**容器侧**（libva / ffmpeg / 驱动都在这里）：

```sh
cd /home/CELEFT/dsh/qq/termux-accel
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
export TVA_VA_SLOT_BYTES=13000000 TVA_VA_UP_SLOT_BYTES=8388608

## FFmpeg（必须显式走 X11 设备，-hwaccel vaapi 默认只找 DRM）
TVA_VA_SPS_SYNTH=1 TVA_VA_DEBUG=1 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f h264 -i testdata/h264_baseline.h264 -an -f null -

## smoke（自变量：码流 宽 高 编码）
vaapi/tva_va_smoke testdata/av1_4k.ivf 3840 2160 av1
```

**调试开关**

| 变量 | 作用 | 默认 |
|---|---|---|
| `TVA_VA_DEBUG=1` | 驱动侧 trace（geometry、stored frame、sps inputs） | 关 |
| `TVA_MC_TRACE=1` | daemon 侧每次入队与每次 dequeueOutputBuffer | 关 |
| `TVA_VA_SPS_SYNTH=0` | 关闭 H.264 SPS/PPS 自动恢复（默认已开启，`SPS_SYNTH=1` 兼容空操作） | 默认自动恢复 |
| `TVA_VA_SLOT_BYTES` | 下行槽，4K 需 ≥ 12,441,600 | 默认值 |
| `DMD_NO_LOW_LATENCY` / `DMD_NO_PICTURE_ORDER` | 关闭两个高通私有键 | 不设 |

**环境**：vivo V2352A / SM8635 / Android 14 / 内核 6.1.57-android14 /
TMOE Debian PRoot / NDK r30 (30.0.16248370) API 36 / libva 1.23 / `untrusted_app_25`。

---

## F. 硬约束（不要违反）

1. **不得伪造能力**：`vaQueryConfigProfiles` 公布的集合必须等于实测通过的集合。
2. **不得以 exit code / `frame=N` 判定成功**：必须看 `stored frame` 或 daemon 的
   `results` 中 VIDEO 的条数，并确认像素非零。
3. **不得修改 IPC wire ABI**（`include/accel.h`）而不先评估协议版本与双端同步升级。
4. **不得把 Null backend 的结果当作真机结果。**
5. **不得用延长超时掩盖停滞**（`vaSyncSurface` 当前预算 2 s + 8 s）。
6. **未实测的项必须标 NOT RUN / SKIP，不得写成 PASS。**
7. PRoot 内的失败不得直接当作原生侧结论（vendor/gralloc 依赖差异）。

---

> 原文件：`doc/OPEN-ISSUES.md`

## termux-accel 未解决问题清单

> 生成时间：2026-12-06 11:50 (Asia/Shanghai)
> 基线提交：`4950291`（AV1 4K 结案）
> 用途：交给外部模型分析。**本文只描述尚未解决的问题**；已解决的部分见
> `doc/REVIEW-2026-12-06.md` 与 `doc/AV1-4K-ISSUE.md`。

---

## 0. 当前已经确认可用的部分（不要重复排查）

同一 daemon、同一构建，设备实测，帧数 `stored == synced == VCL 单元数`：

| 编码 | 分辨率 | 帧数 |
|---|---|---|
| H.264 | 1280×720 / 810×1440 / 1282×722 | 各 90/90 |
| HEVC | 2560×1440 / 3840×2160 | 各 30/30 |
| AV1 | 2560×1440 / 3840×2160 | 各 30/30 |

链路：`VA-API 客户端 → tva_drv_video.so → Unix socket + memfd 双环 → acceld（Termux 原生）→ MediaCodec（NDK ByteBuffer 模式）`。

环境：vivo V2352A / SM8635 / Android 14 / 内核 6.1.57-android14 / TMOE Debian PRoot /
NDK r30 API 36 / libva 1.23 / `untrusted_app_25` / `/dev/dri` 存在但 EACCES（一律走 X11）。

---

## 问题 1（P0）：ffmpeg 端到端跑不通 —— SPS/PPS 到不了 MediaCodec

### 1.1 现象

```
[VAAPI] Opened VA display via X11 display :0.
[VAAPI] libva: Trying to open .../vaapi/tva_drv_video.so
[VAAPI] libva: Found init function __vaDriverInit_1_23
[VAAPI] VAAPI driver: termux-accel VAAPI bridge (MediaCodec).
[h264 @ ...] Failed setup for format vaapi: hwaccel initialisation returned error.

ffmpeg: 0 frames decoded   （exit 251）
```

命令（注意：`-hwaccel vaapi` 默认只找 DRM 节点，**必须**显式指定 X11 设备）：

```sh
TVA_VA_SPPS_SYNTH=1 TVA_VA_DEBUG=1 \
LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 \
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -f h264 -i testdata/h264_baseline.h264 -an -f null -
```

（上例中 `TVA_VA_SPPS_SYNTH` 为笔误，正确变量名是 `TVA_VA_SPS_SYNTH`。）

### 1.2 根因链条（两段，均已定位）

**第一段：ffmpeg 不转发参数集。** `vaRenderPicture` 实际收到：

```
buf[0] type=0  (VAPictureParameterBufferH264) size=672
buf[1] type=1  (VAIQMatrixBuffer)
buf[0] type=4  (VASliceParameterBuffer)
buf[1] type=5  (VASliceData) size=26999  first=65 88 84 27   ← 裸 IDR slice
```

`0x65` 是 H.264 IDR 的 NAL 头，**前面没有起始码，也没有 SPS/PPS**。
源文件里是有的 —— ffmpeg 解析后只把 slice 交给驱动。

**第二段（当前真正卡住的地方）：参数集下发顺序错了。**

`vaapi/tva_va.c` 当前的行序是：

```
1640:  if (!c->ps_sent && c->have_pic && getenv("TVA_VA_SPS_SYNTH")) {  ← 先发 SPS/PPS
1679:      if (!c->dec_cfg_sent) { dec_submit_cfg(d, c); }              ← 后发 DECCFG
1688:  if (submit_picture(d, c) < 0)                                     ← 最后发 slice
```

而 daemon 侧处理 `ACCEL_KIND_DECCFG` 时会 **stop + delete + 重建 codec**，重建会执行
`c->csd_len = 0; c->csd_submitted = 0;` —— 把刚收到的 SPS/PPS **清空**。于是 slice 到达时
解码器没有任何参数集，MediaCodec 不出帧、不报错。

日志顺序直接印证：

```
[tva-va] synthesised SPS/PPS (21 bytes, split at 13)
[tva-va] declared to daemon: codec=0 1280x720 profile=13
[tva-va] EndPicture: 26999 bitstream bytes, first=65888427
[tva-va] SyncSurface(1): no frame arrived
```

**修法**：把 1640 那段 `if (!c->ps_sent …)` 整块移到 DECCFG 调用之后、`submit_picture` 之前。

### 1.3 已被证明正确的部分（不要重做）

SPS/PPS 生成器 `vaapi/tva_h264_sps.c`（225 行：bit writer + Exp-Golomb + 防竞争字节）
**语法是对的**，判定方式可重复：

```sh
/tmp/sps2 > /tmp/synth_ps.bin                 # 用匹配的参数生成
cat /tmp/synth_ps.bin /tmp/slice.h264 > /tmp/try.h264
ffmpeg -f h264 -i /tmp/try.h264 -f null -     # 软解
## → Stream #0:0: Video: yuv420p(progressive), 1280x720 ; frame=1
```

生成的字节与真实 SPS 几乎一致：

```
合成: 00 00 00 01 67 42 00 28 d9 00 50 05 b9 00 00 00 01 68 ce 3c 80
真实:            67 42 c0 1f d9 00 50 05 bb 01 10 …
```

**注意一个曾经导致误判的坑**：把纯 SPS/PPS 文件喂 `ffprobe` 会得到 `width=0 height=0`，
那是「文件里没有 picture」的必然结果（`missing picture in access unit`），
**不能据此判定生成器错误**。验证 SPS 必须带一个真实 slice。

### 1.4 已知但不确认的点

- `vaExportSurfaceHandle` 当前返回 `VA_STATUS_ERROR_UNIMPLEMENTED`（`tva_va.c:1772/1778/1786`）。
  `-hwaccel_output_format vaapi` 是否会需要它（DRM PRIME 导出）**未验证**。若需要，
  则必须补一个基于 `vaDeriveImage` 的降级路径，或改用 `hwdownload`。
- `vaSyncSurface` 的超时预算是 2s + 8s。ffmpeg 侧报 `Failed to sync surface 0x1: 1`，
  说明它等到了超时；参数集修好后这个超时是否还该保留，未评估。
- 驱动的 `TVA_VA_SPS_SYNTH` 开关默认关闭。修顺序时若直接打开，会影响所有 H.264 解码路径
  （当前 H.264 走的是「源文件自带 SPS/PPS」的路径，合成器不该介入）。

### 1.5 验收标准

1. `ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va -f h264 -i testdata/h264_baseline.h264 -f null -`
   的 `TVA_VA_DEBUG=1` 日志里出现 `stored frame` 计数 > 0；
   **不能用 exit code 或 `frame=` 判定**（软解回落也会给 `frame=90` 且 exit 0）。
2. `vainfo` 与解码路径不回退：现有七项矩阵仍全绿。
3. `-vf hwdownload,format=nv12` 一并能跑。

---

## 问题 2（P1）：VA-API 能力公布是硬编码，不是真实查询

`vaapi/tva_va.c` 的 `k_prof_entries[]` 是写死的 11 个入口点（7 VLD + 4 EncSlice）。
真实 MediaCodec 能力从未查询过（`AMediaCodecList` 不在该 NDK 头的导出符号里，
`AMediaCodec_createDecoderByType` 可用但只能判存在，不能取最大分辨率/对齐）。

文档要求「只公布已实现并实测支持的 Profile/Entrypoint」。当前状态是「公布了，但部分未实测」
（EncSlice 的四个入口点从未产出过码流，见问题 3）。

**验收**：公布的集合 == 实测通过的集合；未实测的必须从公布列表移除或标注。

---

## 问题 3（P1）：编码后端从未在真机产出过码流

`src/backend_mediacodec_enc.c`（471 行）已注册为 `venc.mediacodec`，
`--list-backends` 可见，协议级验证过（7 units 与 daemon 精确配对）。
但**从未产出过一个字节的码流**：只在 null 后端下验证过管道。

`vaapi/tva_va_enc_smoke` 可以做验收，但需要 `TERMUX_ACCEL_VENC_BACKEND=venc.mediacodec`。

**已知风险点**：`AMEDIAFORMAT_KEY_PROFILE` 的映射值、`"prepend-sps-pps-to-idr-frames"`
字面串、`AMEDIACODEC_CONFIGURE_FLAG_ENCODE` 下的 color-format 21 是否被接受，全部未经真机确认。

---

## 问题 4（P2）：VP8 / VP9 从未端到端测过

驱动公布了 `VAProfileVP8Version0_3` 与 `VAProfileVP9Profile0` 的 VLD 入口点，
但测试工具 `vaapi/tva_va_smoke.c` 只接受 `h264|hevc|av1` 三个参数，
`testdata/vp9_720p.ivf` 存在却从未被跑过。

AV1 那次修复（A3：非 NAL 编码器整包提交）同时覆盖 VP8/VP9，
所以它们**很可能**已经能工作，但没有证据。

**验收**：smoke 支持 `vp8|vp9`，`testdata/vp9_720p.ivf` 跑出非零帧。

---

## 问题 5（P2）：`sniff_codec()` 无法识别 AV1 / VP8 / VP9

`src/backend_mediacodec.c` 的 `sniff_codec()` 只能从 Annex-B 起始码读 NAL 头，
因此只能识别 H.264 与 HEVC。若客户端发 `ACCEL_CODEC_UNKNOWN` 并推 AV1，
sniff 返回 -1，解码器会停在默认的 H.264。

当前不是故障（驱动总会先发显式 DECCFG），但这是一个**协议层的静默错误路径**。

**验收**：要么让 sniff 能识别 AV1 OBU 头（`0x12/0x1a` 等）与 VP8/VP9 关键帧头，
要么在 `ACCEL_CODEC_UNKNOWN` + 非 NAL 数据时明确拒绝并回一个错误状态。

---

## 问题 6（P2）：每会话多一次无用的 codec 创建

`mc_context_create()` 仍以猜测的 H.264 / 1920×1080 配置一次 decoder，
随后 DECCFG 到达再 stop/delete 重建。每次会话多一次
create/configure/start/stop/delete 的完整生命周期。

曾经尝试「完全不猜、首次使用时才配置」（提交 `8f3076b`），**导致四种格式全部零帧并已 revert**
（`aac1c05`）。原因是删掉 `mc_context_create` 的配置后，「首次使用时建 codec」的路径没有被走到 ——
不是思路错，是实现错。

**若要重做**：必须先在 `mc_context_create`、DECCFG 分支、以及首个数据单元三处
各加一条无条件日志，确认路径被走到，再改逻辑。

---

## 问题 7（P2）：dma-buf / DRM PRIME / fence 全缺，且无任何性能数据

- `vaAcquireBufferHandle` / `vaReleaseBufferHandle` / `vaExportSurfaceHandle` 返回 UNIMPLEMENTED。
  原因：`/dev/dma_heap/*` 的写打开在 `untrusted_app_25` 域下被 SELinux 拒绝（实测 9 个 heap 全部拒绝）。
- 帧传输是 **memcpy 到 memfd**，每帧一次拷贝。
- `accel_frame_hdr.fence` 恒为 0。
- 没有任何 FPS / 延迟 / CPU / 内存数据。

文档明确说当前阶段不以零拷贝为验收条件，所以这不算缺陷；但**性能数据缺失**是。

**验收**：给出 720p/2K/4K 的解码 FPS、每帧端到端延迟、daemon CPU、RSS、丢帧数。

---

## 问题 8（P3）：harness 的 `real decode` 检查仍为 SKIP

`scripts/harness.sh` 的 `real decode` 依赖 `accel-client --file`，而该参数从未实现。
它检查的是「容器侧参考客户端」这条路径，与 VA-API 路径是两条独立的入口。

**验收**：`accel-client --file <stream> --codec <c>` 实现，harness 该项不再 SKIP。

---

## 附：一份可复现的操作流程（供分析者理解上下文）

```sh
## ① Termux 原生侧起 daemon（必须在原生侧：PRoot 内 MediaCodec 首次取 buffer 会撞 gralloc）
pkill -f build-ndk/acceld; sleep 1
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec \
  <rootfs>/home/CELEFT/dsh/qq/termux-accel/build-ndk/acceld -v -t \
  > /data/data/com.termux/files/usr/tmp/acceld.log 2>&1 &

## ② 容器内跑验收
cd /home/CELEFT/dsh/qq/termux-accel
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
export TVA_VA_SLOT_BYTES=13000000 TVA_VA_UP_SLOT_BYTES=8388608
vaapi/tva_va_smoke testdata/av1_4k.ivf 3840 2160 av1
```

关键调试开关：

| 变量 | 作用 |
|---|---|
| `TVA_VA_DEBUG=1` | 驱动侧 trace（含 geometry、stored frame） |
| `TVA_MC_TRACE=1` | daemon 侧每次入队与空 poll |
| `TVA_VA_SPS_SYNTH=1` | 打开 SPS/PPS 合成（默认关） |
| `TVA_VA_SLOT_BYTES` | 下行槽大小，4K 需 ≥ 12,441,600 |

daemon 日志里的 `[mc] configure#N caller=...` 是判断「是否发生了多余重建」的唯一可靠依据。

---

> 原文件：`doc/DIAG-FFMPEG-STALL.md`

## FFmpeg vaSyncSurface 第 4 帧超时：故障定位报告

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

---

> 原文件：`doc/B1-H264-AU-EXPERIMENT.md`

## B1：H.264 合成 SPS/PPS 与首个 IDR 合并提交 —— A/B 实验结果

## 1. Git 与工作区

| 项 | 值 |
|---|---|
| Branch | `debug/ffmpeg-syncsurface-stall` |
| HEAD（实验前） | `1e668da` |
| 工作区 | 干净 |
| 注意 | 任务书标注的基线是 `94910a9`；实际已推进到 `1e668da`（其上是**仅文档**提交，代码差异为零） |

## 2. 环境

| 项 | 值 |
|---|---|
| 设备 / SoC | vivo V2352A / Qualcomm SM8635 |
| Android / Kernel | 14 (SDK 34) / 6.1.57-android14 |
| 容器 | TMOE Debian，PRoot |
| NDK / API | r30 (30.0.16248370) / API 36 |
| libva | 1.23.0 |
| Daemon | `acceld`，原生 Termux，`TVA_MC_TRACE=1`，日志 `/tmp/acceld.log` |
| 驱动 | `vaapi/tva_drv_video.so`（本轮重新构建，0 诊断） |
| FFmpeg | 容器内系统 ffmpeg |

输入：

```
testdata/h264_baseline.h264
sha256 = 90ff48d9db826054c5f0c2d4429351ab8ce5c1888ae4fa95afc14e363637f9c1
size   = 1,213,969 B   编码 = H.264 ConstrainedBaseline 1280×720，90 帧
```

## 3. 实验设计

**同一二进制**跑两臂，靠环境变量切换，保证只变一个变量。

| 组 | 环境 | 行为 |
|---|---|---|
| A | `TVA_VA_SPS_SYNTH=1` | 合成 SPS/PPS 作为**独立**上行单元（当前实现） |
| B | `TVA_VA_SPS_SYNTH=1 TVA_VA_AU_MERGE=1` | 合成 SPS/PPS 与首个 IDR **合并**为一个上行单元 |

B 臂实现要点（`vaapi/tva_va.c`，`tva_EndPicture()`）：

- 是否 IDR **由其自身 NAL 头判定**（`nal_ref_idc != 0 && nal_unit_type == 5`），
  不是「第一个 picture 必然是 IDR」的假设。非 IDR 时该臂不生效，走正常路径。
- 合并缓冲区做溢出检查（`total < n || total > 8 MiB` 则拒绝），分配失败/超限/提交失败
  均返回错误且**不置 `ps_sent`**。
- 合并成功后跳过 `submit_picture()`，避免 slice 被提交两次。
- `TVA_VA_AU_MERGE` 未设置时，代码路径与实验前**逐字节相同**。

## 4. 结果

| 组 | 运行 | ffmpeg exit | 驱动 stored | daemon VIDEO 出帧 | daemon 入队 | 合并日志 |
|---|---|---|---|---|---|---|
| A | A1 | 251 | **3** | 3 | 12 | 0 |
| A | A2 | 251 | **3** | 3 | 12 | 0 |
| B | B1 | 251 | **0** | **0** | **0** | 1 |
| B | B2 | 251 | **0** | **0** | **0** | 1 |

A 组稳定复现「3 帧后停滞」，与已记录现象一致。

B 组驱动侧确认执行了合并：

```
[tva-va] merged AU: sps+pps=21 slice=26999 total=27024 idr=1
[tva-va] merged SPS+PPS with first IDR into one unit
[tva-va] SyncSurface(1): no frame arrived
```

但 daemon 侧：

```
[6] session end: 0 results (0 B), 2 submissions
```

**只有 2 个提交**（DECCFG + 合并单元），且 **`queued` 为 0** ——
`mc_execute()` 从未把合并单元送进 MediaCodec。

## 5. 原因：合并单元被后端当作纯参数集吞掉

`src/backend_mediacodec.c` 第 698 行：

```c
if (is_param_set(c->codec_id, in, in_len)) {
```

而 `is_param_set()` 第 160 行对 H.264 的判定是：

```c
int t = b[off] & 0x1f;
return (t == 7 || t == 8);          /* 只看第一个 NAL */
```

合并单元以 **SPS（type 7）** 开头，因此被判定为「纯参数集」，
整包 27,024 B（含 IDR slice）被累积进 CSD，slice 从未进入解码器。

**这不是 H1 被证伪，而是 H1 没有被执行到。** 实验变量在到达解码器之前就被拦截了。

## 6. H1 结论：**INCONCLUSIVE**

判定依据（任务书 §7.2）：

- B 组没有输出 90 帧 → 不能写 SUPPORTED。
- 但 B 组也**没有把合并后的 access unit 交给解码器** → 不能写 NOT SUPPORTED。

要真正检验 H1，必须先让合并单元以**帧数据**的方式进入 MediaCodec，
而不是被 `is_param_set()` 拦成 CSD。这需要改动 backend 的分类规则 ——
本轮任务书明确禁止，故到此为止。

## 7. H2 观察（只记录，不与 H1 混谈）

读 `mc_submit_csd()` 与 `mc_configure()` 后确认：

| 问题 | 实测 |
|---|---|
| CSD 走 `AMediaFormat` 的 `csd-0` 还是输入 buffer | **输入 buffer** |
| 是否设置 codec-config 标志 | 是：`AMEDIADECODEC_BUFFER_FLAG_CODEC_CONFIG` |
| PTS / size | `queueInputBuffer(idx, 0, csd_len, 0, FLAG_CODEC_CONFIG)`，PTS=0 |
| 发生在 configure 前 / start 前 / start 后 | **start 之后**（`mc_execute` 收到参数集单元时才提交） |
| configure/start 的返回值 | 日志 `[mc] configure: started ok`，无失败 |

**未验证**（本轮不测）：该设备是否接受「codec 已 start 后」的 codec-config 缓冲区。
若要验，需单独实验，不能与 H1 混在同一轮。

## 8. 回归（默认开关下，`TVA_VA_SPS_SYNTH` 与 `TVA_VA_AU_MERGE` 均未设置）

| 用例 | 结果 | 证据 |
|---|---|---|
| H.264 1280×720 | **PASS** | 90/90 |
| H.264 810×1440 | **PASS** | 90/90 |
| H.264 1282×722 | **PASS** | 90/90 |
| HEVC 2560×1440 | **PASS** | 30/30 |
| HEVC 3840×2160 | **PASS** | 30/30 |
| AV1 2560×1440 | **PASS** | 30/30 |
| AV1 3840×2160 | **PASS** | 30/30 |
| 构建（驱动 / daemon） | **PASS** | 各 0 诊断 |
| `git diff` 是否触及 backend / IPC ABI | 否 | 仅 `vaapi/tva_va.c` |

## 9. 修改文件

| 文件 | 修改 | 理由 |
|---|---|---|
| `vaapi/tva_va.c` | 新增 `TVA_VA_AU_MERGE` 实验臂：IDR 判定、合并缓冲区、溢出与失败处理、跳过重复提交 | 检验 H1 |
| `doc/B1-H264-AU-EXPERIMENT.md` | 本报告 | — |

未修改 `include/accel.h`、`src/backend_mediacodec.c`、`src/acceld.c`。

## 10. 下一步建议

H1 要变得可检验，必须解决「分类器把合并单元当 CSD」这一前置问题。三条路线：

1. **后端按「是否含 VCL NAL」分类，而不是只看首个 NAL**
   —— 一个单元里既有参数集又有 slice 时，把参数集并入 CSD，同时把 slice 喂给解码器。
   这是最贴近语义的修法，但需要改 backend（本轮禁止）。
2. **驱动侧不改，改由后端识别「参数集 + 首个 VCL」这一形态**，等价于 1。
3. 先验 H2：确认「start 之后提交 codec-config」是否被该设备接受。
   若 H2 不成立，A 组的 3 帧现象可能另有解释，H1 的优先级要重排。

**建议顺序：先 H2（只读代码 + 一次可控实验，不碰 backend），再决定 H1 是否需要改 backend。**

## 11. 未验证项（NOT VERIFIED）

- 合并 access unit 进入解码器后的行为（被拦截，未到达）。
- 像素有效性（本组无输出）。
- hwdownload（依赖 B1 通过）。
- 编码器、VP8/VP9、能力公布、`accel-client --file`（本轮范围外，NOT RUN）。

---

## 第二轮：H2 否决与 H1 的有效检验（2026-12-06 13:26）

## 状态变化

| 项 | 上一轮 | 本轮 |
|---|---|---|
| H1 | INCONCLUSIVE（未到达解码器） | **NOT SUPPORTED**（已到达，仍 3 帧） |
| H2 | 未验证 | **NOT SUPPORTED**（被既有证据否决） |
| backend 分类器 | 只看首个 NAL | 扫描全部 NAL |

## H2：被既有工作路径否决

H2 假设「MediaCodec 已 start 后用 `BUFFER_FLAG_CODEC_CONFIG` 提交 CSD 不被接受」。

**否证**：smoke 测试走的正是这条路径，且 90/90 通过。

实测（`TVA_MC_TRACE=1`，`testdata/h264_baseline.h264`，1280×720）：

```
[mc] queued seq=4 codec=0 in_len=612 ...     ← 入队 seq 从 4 开始
入队总数: 91 · VIDEO 出帧: 90
[mc] configure#27 caller=context_create ... started ok
[mc] configure#28 caller=deccfg ... started ok   ← CSD 在 start 之后提交
```

seq 1–3 未出现在 queued 列表 → 它们被 `is_param_set()` 收进 CSD，
经 `mc_submit_csd()` 以 `AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG` 在 **start 之后**提交，
随后 90 帧全部解出。

**结论：该设备接受「start 之后提交 codec-config」，H2 的前提不成立。**
无需再做替代交付方式的 A/B —— 替代方案要解决的问题不存在。

（注：这不排除 CSD 内容有别的缺陷，但「start 之后」这一时序因素已被排除。）

## H1：分类器修复后可被真正检验

### 修复内容

`src/backend_mediacodec.c`：新增 `nal_kinds()` 遍历全部 Annex-B NAL
（识别 3/4 字节起始码），`is_param_set()` 改为：

```c
return ps && !vcl;      /* 只有不含 VCL 的单元才是 CSD */
```

含 VCL 的混合单元走解码路径，解码器自行解析带内参数集。

### A/B 结果（分类器修复后，同一二进制）

| 组 | 运行 | exit | stored | VIDEO | queued | class(data) | class(csd) |
|---|---|---|---|---|---|---|---|
| A | A1 | 251 | 3 | 3 | 12 | 12 | 1 |
| A | A2 | 251 | 3 | 3 | 12 | 12 | 1 |
| B | B1 | 251 | **3** | **3** | **12** | **12** | **0** |
| B | B2 | 251 | **3** | **3** | 10 | 10 | 0 |

B 组的合并单元**确实被分类为 data 并进入解码器**（`class(csd)=0`、`queued=12`），
这是 H1 的第一次有效检验。

**结果：仍然只有 3 帧。H1 = NOT SUPPORTED。**

即使 SPS+PPS+IDR 位于同一个输入 buffer，MediaCodec 依旧在输出 3 帧后停止。

## 由此确立的事实

1. 停滞与 **AU 打包方式无关**（打包与未打包同为 3 帧）。
2. 停滞与 **CSD 提交时序无关**（该时序在 smoke 路径上工作正常）。
3. 停滞发生在 **输入已被解码器接受之后** —— 12 个单元全部 `queued`，
   解码器输出前 3 帧后不再输出，客户端同步超时。

因此故障分类确定为 **B 类**，且范围已收窄到：
**媒体解码器在这条输入上，解码到第 4 个 picture 时停止产出。**

## 尚未验证的下一批假设

- **H3**：ffmpeg 的 slice 数据缺少解码器所需的某个元素（例如 slice 头之后的
  `slice_type`/`frame_num` 与 SPS 的 `log2_max_frame_num_minus4` 不匹配），
  导致第 4 帧起解码失败且不报错。
- **H4**：ffmpeg 每帧一次 `vaSyncSurface` 造成输入饥饿 —— 客户端阻塞等待输出，
  而解码器需要更多输入才继续产出，形成死锁。
  判别方法：把 driver 的同步预算临时改小（只用于实验）观察是否提交更多输入，
  或统计「客户端阻塞期间 uplink 是否有待处理单元」。
- **H5**：`low-latency` / `vendor.qti-ext-dec-picture-order.enable` 两个私有键在
  ffmpeg 这类「每次一帧」的喂入节奏下改变了解码器的输出策略。
  注意：上一轮曾用 `DMD_NO_*` 关闭它们测试 AV1 4K，**未针对本故障测试过**。

## 本轮回归

| 用例 | 结果 | 证据 |
|---|---|---|
| H.264 1280×720 | PASS | 90/90，luma 7,181,037 |
| H.264 810×1440 | PASS | 90/90，luma 9,302,071 |
| H.264 1282×722 | PASS | 90/90，luma 7,435,158 |
| HEVC 2560×1440 | PASS | 30/30 |
| HEVC 3840×2160 | PASS | 30/30 |
| AV1 2560×1440 | PASS | 30/30 |
| AV1 3840×2160 | PASS | 30/30 |

（首轮回归曾因漏设 `TVA_VA_DEBUG=1` 得到 stored=0，那是日志未开，非回归；已重跑取真实计数。）

---

## 第三轮：根因锁定为**合成参数集的保真度**（2026-12-06 13:35）

## 决定性对照

同一二进制、同一码流、同一 daemon，**只改变参数集来源**：

| 参数集来源 | ffmpeg exit | 驱动 stored | daemon VIDEO | 入队 |
|---|---|---|---|---|
| 合成（`TVA_VA_SPS_SYNTH=1`） | 251 | **3** | 3 | 10–12 |
| **文件里的真实 SPS/PPS**（`TVA_VA_PS_FILE=<stream>`） | **0** | **90** | **90** | **90** |

```
[tva-va] using parameter sets from .../testdata/h264_baseline.h264 (114 bytes)
[tva-va] synthesised SPS+PPS (114 bytes) after DECCFG
→ stored=90  VIDEO=90  入队=90  exit=0
```

**结论：整条 ffmpeg → VA-API → MediaCodec 链路是通的。**
唯一的缺陷是合成器产出的 SPS/PPS 与该设备解码器所要求的不完全一致。

## 本轮排除的假设

| 假设 | 结果 | 证据 |
|---|---|---|
| AU 打包方式（H1） | **否决** | 合并与不合并同为 3 帧，且合并单元已正确分类为 data |
| CSD 提交时序（H2） | **否决** | smoke 路径同样在 start 之后以 CODEC_CONFIG 提交，90/90 |
| 喂入节奏 / 输入饥饿（H4） | **否决** | smoke 在 `TVA_VA_DEPTH=1`（每帧同步）下仍 90/90 |
| PPS 内容 | **已修正，非根因** | 修正后 PPS 与真实流逐字节一致（`68cb83cb20`），仍 3 帧 |
| VUI 缺失 | **已加，非根因** | 加入最小 VUI 后仍 3 帧 |

## 已修正的内容（保留）

1. **PPS 使用真实字段**，不再写死 0：
   - `num_ref_idx_l0_default_active_minus1` ← `VASliceParameterBufferH264`
   - `pic_init_qp_minus26` / `pic_init_qs_minus26` / `chroma_qp_index_offset`
     ← `VAPictureParameterBufferH264`
   - 修正后合成 PPS 与真实 PPS **逐字节一致**。
2. **SPS 加入最小 VUI**（timing_info）。
3. **`TVA_VA_DEPTH`**：smoke 的流水深度可配置，用于隔离喂入节奏。
4. **`TVA_VA_PS_FILE`**：实验开关，从基本码流读取真实 SPS/PPS 替代合成。

## 仍未定位：合成 SPS 与真实 SPS 的剩余差异

已知差异（合成 vs 真实）：

| 字段 | 合成 | 真实 | 说明 |
|---|---|---|---|
| `constraint_set_flags` | 0x00 | 0xC0 | VA-API **不提供**该字段 |
| `level_idc` | 40 (写死) | 31 | VA-API **不提供**该字段 |
| VUI 内容 | 最小（仅 timing） | 完整 | 已加最小版，非根因 |
| SPS 尾部 | `…05 b9` | `…05 bb 01 10 …` | 受上述字段影响 |

`VAPictureParameterBufferH264` **不携带** `level_idc` 与 constraint flags
（已用 `grep` 确认结构体无该成员），因此无法直接保真。

## 下一步（最小实验建议）

用二分法定位：把真实 SPS 的字段逐个替换为合成值，每步只改一个：

1. 真实 SPS + 合成 PPS → 若 90 帧，问题在 SPS；若 3 帧，问题在 PPS。
2. 在 1 的结论上，逐个替换 `constraint flags`（0xC0→0x00）、`level_idc`（31→40）、VUI。
3. 定位到具体字段后，再决定修法：
   - 若 `level_idc` 是关键 → 从 `VAConfigAttrib` 或驱动配置里取，或按分辨率推导合规值。
   - 若 constraint flags 是关键 → 按 profile 按惯例写入（Baseline/Main 写 0xC0）。
   - 若 VUI 是关键 → 按 `VAPictureParameterBufferH264` 可用信息补全。

## 本轮回归

七项 smoke 在分类器改动后全部通过（90/90 ×3、30/30 ×4，luma 非零）。
`TVA_VA_DEPTH` 与 `TVA_VA_PS_FILE` 均为默认关闭的实验开关。

---

## 第四轮：SPS 字段隔离（2026-12-06 15:17）

## 方法

不写解析器，直接**正向构造变体参数集文件**，用 `TVA_VA_PS_FILE` 注入，
其余一切不变（同一二进制、同一码流、同一 daemon、同一 PPS）。

真实 SPS 头部 `67 42 c0 1f …`：字节 2 = constraint_set_flags，字节 3 = level_idc，
单字节即可改，不引入 emulation-prevention 复杂度。

## 结果

| 实验 | flags | level | VUI | stored | VIDEO | exit |
|---|---|---|---:|---:|---:|
| R0 | 0xC0 | 31 | 真实 | **90** | 90 | 0 |
| R1 | 0x00 | 31 | 真实 | **90** | 90 | 0 |
| R2 | 0xC0 | 40 | 真实 | **90** | 90 | 0 |
| R3 | 0x00 | 40 | 真实 | **90** | 90 | 0 |

**constraint_set_flags 与 level_idc 均被排除。** R3 的这两个字段
（`0x00` / `40`）与合成 SPS 完全相同，仍然 90/90。

## 字段级 diff（合成 vs R3）

解析两者 RBSP，以下字段**全部一致**：

`profile_idc=66`、`constraint_set_flags=0x00`、`level_idc=40`、`sps_id=0`、
`log2_max_frame_num_minus4=0`、`pic_order_cnt_type=2`、`max_num_ref_frames=3`、
`gaps=0`、`pic_width_in_mbs_minus1=79`、`pic_height_in_map_units_minus1=44`、
`frame_mbs_only=1`、`direct_8x8_inference=1`、`frame_cropping=0`、`vui_present=1`。

**唯一差异在 VUI 的比特内容**：

```
合成: 67 42 00 28 d9 00 50 05 ba 10 00 00 03 00 10 00 00 03 03 28 40
R3  : 67 42 00 28 d9 00 50 05 bb 01 10 00 00 03 00 10 00 00 03 03 c0 f1 83 24 80
                                                             └──────────── 多出的字段
```

## 三种 VUI 状态的对照（同一路径）

| VUI | 结果 |
|---|---|
| 无 VUI | **3 帧** |
| 我们的最小 timing VUI | **3 帧** |
| 真实 VUI | **90 帧** |

**结论：决定因素是 VUI 的内容**，而当前手写的最小 VUI 不被该解码器接受。
注意「无 VUI」同样失败，所以不能简单地靠省略 VUI 绕开。

## 尚未完成

- 未解码真实 VUI 的完整字段（`aspect_ratio` / `video_signal_type` /
  `chroma_loc` / `bitstream_restriction` 等），因此不知道哪个字段是必需的。
- 未实现 §6 要求的 level 推导与 constraint flags 按 profile 生成
  （本轮已证明这两项不影响本用例，优先级应下调）。
- 合成 SPS 路径**仍未达到 90/90**。

## 下一步

解码真实的 VUI 字段，逐项对照我们的最小 VUI，找出必需字段后按语义补全。
若某些字段无法从 VA-API 获得，应按 H.264 语义省略而不是编造，
并明确记录「该字段信息不足，无法恢复」。

**参考**：真实 VUI 的尾部 `03 c0 f1 83 24 80` 形似 `bitstream_restriction` 段；
`bb` 与我们的 `ba` 仅最低位不同，说明 VUI 起始标志之后立刻出现分歧。

---

## 第五轮：真实 VUI 解析与运行时参数（2026-12-06 15:24）

## 已完成的解析（可靠结论）

真实 SPS，EPB 移除后 RBSP 23 B，VUI 在 bit 63–168 结束、剩余 8 bit 为 trailing，
**解析干净无错位**：

| VUI 字段 | 真实值 |
|---|---|
| aspect_ratio_info_present_flag | 1 |
| aspect_ratio_idc | 1（1:1 方形像素） |
| overscan_info | 0 |
| video_signal_type | 0 |
| chroma_loc_info | 0 |
| timing_info_present_flag | 1 |
| num_units_in_tick | 1 |
| time_scale | **60** |
| fixed_frame_rate_flag | **0** |
| nal_hrd / vcl_hrd | 0 / 0 |
| pic_struct_present_flag | 0 |
| bitstream_restriction_flag | 1 |
| motion_vectors_over_pic_boundaries | 1 |
| max_bytes_per_pic_denom | 0 |
| max_bits_per_mb_denom | 0 |
| log2_max_mv_length_h/v | 11 / 11 |
| max_num_reorder_frames | 0 |
| max_dec_frame_buffering | 3 |

## VUI 逐字段正向实验：**全部 90/90，VUI 不是根因**

以 Python 从零构造 SPS（非 patch 字节），逐组添加：

| 变体 | VUI 内容 | stored |
|---|---|---|
| R0_min | 仅 timing(1/60/0) | **90** |
| R1_ar | + aspect_ratio | **90** |
| R7_br | + bitstream_restriction | **90** |
| R9_ar_br | + 两者 | **90** |
| T50_F1 | timing(1/**50**/**1**) — 与 C 合成器同值 | **90** |
| T60_F1 / T50_F0 / T60_F0 | timing 其余组合 | **90** |

**结论：VUI 的任何字段与任何取值组合都不影响本用例。** 任务书假设的
aspect/overscan/video_signal/chroma_loc/timing/pic_struct/bitstream_restriction
**全部排除**。HRD 在真实流中不存在（NOT APPLICABLE）。

## C 合成器写出的 SPS 字节也是正确的

把 `/tmp/sps4`（直接调用 `tva_h264_build_sps_pps`）生成的 SPS 通过
`TVA_VA_PS_FILE` 喂回去：**90/90**。

所以合成器的**比特级输出没有问题**。

## 真正的差异在运行时参数

驱动在真实 FFmpeg 会话中收到的值（新增 `pps inputs` 日志）：

```
sps inputs: profile=13 poc_type=2 log2fn=0 log2poc=12 nref=3 w_mbs=79 h_mbs=44 entropy=0
pps inputs: qp26=-3 qs26=0 chroma_qp=-2 second_qp=-2 l0=0 l1=0 wpred=0 wbip=0 deblock=1
```

对比真实 PPS 解析结果：

| 字段 | 真实 PPS | 运行时 FFmpeg 给的值 |
|---|---|---|
| num_ref_idx_l0_default_active_minus1 | **2** | **0** |
| pic_init_qp_minus26 | -3 | -3 ✅ |
| chroma_qp_index_offset | -2 | -2 ✅ |

**`num_ref_idx_l0` 是唯一不吻合的字段**，且它决定 P 片参考列表长度。

## 未完成：单变量验证失败

试图只改 PPS 的 l0（真实 SPS + l0=0 / l0=2 两个 PPS）验证，结果：

| 变体 | stored |
|---|---|
| l0=0 | 3 |
| l0=2 | **0** |

`l0=2` 的 PPS 字节是 `68cb831240`，而真实 PPS 是 `68cb83cb20` —— **字节不同**，
说明本轮临时 Python PPS 构造器有 bug，该实验**无效**（INCONCLUSIVE），
不能据此证明 l0 是根因，也不能据此否定。

## 下一步（明确）

1. 修正 PPS 构造器，使其对真实值（l0=2, l1=0, qp26=-3, qs26=0, cqp=-2,
   deblock=1）产出**逐字节等于** `68cb83cb20` 的输出；在此之前任何 PPS 实验都不可信。
2. 用该构造器做 l0=0 vs l0=2 的单变量实验。
3. 若 l0 确为根因：`VASliceParameterBufferH264.num_ref_idx_l0_active_minus1`
   在 ffmpeg 路径下给的是 0，而流的 PPS 默认是 2 —— **VA-API 不提供该信息**。
   需要设计 fail-closed 策略或改用其他来源（例如从 slice 头的
   `num_ref_idx_active_override_flag` 推断）。

---

> 原文件：`doc/ACCEPT-P0.md`

## P0 验收报告：H.264 SPS/PPS 与 DECCFG 提交顺序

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

---

> 原文件：`doc/AV1-4K-ISSUE.md`

## AV1 4K fails to decode through a VA-API → MediaCodec bridge (2K works, device supports 4K)

> **RESOLVED 2026-12-06 11:38.** Root cause confirmed and fixed; see
> "Resolution" at the end of this file. The report below is kept as the
> evidence trail, exactly as it was written before the cause was known.

Self-contained issue report. Everything below was measured; nothing is inferred
unless it is under "Hypotheses".

## 1. What the system is

Two processes on two sides of a PRoot boundary on an Android phone:

```
Debian/PRoot (aarch64)                    Termux native (Android)
ffmpeg / test client
  → libva
    → tva_drv_video.so   (custom libva driver)
       → AF_UNIX socket + memfd with two SPSC rings + 2 eventfds
                                    →  acceld  (daemon)
                                       → MediaCodec (NDK, C API)
                                          → hardware/software decoder
```

* The libva driver is custom and speaks a private protocol. It is not Mesa.
* The daemon is a normal Android NDK binary running in Termux.
* MediaCodec is driven through the NDK C API (`AMediaCodec_*`,
  `AMediaFormat_*`) in **ByteBuffer mode** (no Surface, no ImageReader).
* Communication: the client submits "units" on an uplink ring; the daemon feeds
  them to MediaCodec and returns finished frames on a downlink ring. Each
  submission carries a `seq` that the daemon passes to MediaCodec as
  `presentationTimeUs` and reads back from the output buffer, so frames can be
  paired with the exact submission that produced them.

## 2. Environment (measured)

| Item | Value |
|---|---|
| Device | vivo V2352A, Qualcomm SM8635 ("pineapple"), Android 14, SDK 34 |
| Kernel | 6.1.57-android14-11-maybe-dirty, aarch64 |
| Container | TMOE Debian (forky/sid) under PRoot, glibc 2.43 |
| NDK | r30 (30.0.16248370), target aarch64-linux-android, API 36 |
| libva | 1.23.0 |
| SELinux | untrusted_app_25 |
| /dev/dri | present but EACCES on open; **not used** |
| Display path | X11 `DISPLAY=:0` (vaGetDisplay), because DRM is denied |

## 3. What works and what does not (same binary, same daemon)

| Stream | Size | Result |
|---|---|---|
| H.264 baseline | 1280×720 | 90/90 frames, PASS |
| H.264 portrait | 810×1440 | 90/90, PASS |
| H.264 odd | 1282×722 | 90/90, PASS |
| HEVC Main | 2560×1440 | 30/30, PASS |
| HEVC Main | 3840×2160 | 30/30, PASS |
| **AV1** | **2560×1440** | **27/30, PASS** |
| **AV1** | **3840×2160** | **0 frames, FAIL** |

So: not "4K is too big" (HEVC 4K works), not "AV1 unsupported" (AV1 2K works).
It is specifically **AV1 + 3840×2160**.

## 4. The device itself CAN decode AV1 4K

A standalone NDK probe (run natively in Termux, no bridge involved) decodes the
exact same IVF file:

```
create: OK
configure: 0
start: 0
fed: 30 frames
out width 3840
out height 2160
out color-format 21          # COLOR_FormatYUV420SemiPlanar (NV12)
output: 30 buffer(s), largest 12441600 B     # 3840*2160*1.5 exactly
```

The probe's format contains ONLY:
`mime=video/av01`, `width`, `height`, `max-input-size=2MB`.
It calls `AMediaCodec_configure` **exactly once**, then `start`.

## 5. Reproducible difference: the failing path configures the codec 3 times

Daemon log, AV1 2560×1440 (**works**), 2 configurations:

```
[mc] configure: codec=0 mime=video/avc 1920x1080 declared=0x0
[mc] configure: started ok
[mc] context ready
[mc] configure: codec=4 mime=video/av01 2560x1440 declared=2560x1440
[mc] configure: started ok
[mc] reconfigured for declared 2560x1440
started ok count: 2
```

Daemon log, AV1 3840×2160 (**produces nothing**), 3 configurations:

```
[mc] configure: codec=0 mime=video/avc 1920x1080 declared=0x0
[mc] configure: started ok
[mc] context ready
[mc] configure: codec=4 mime=video/av01 3840x2160 declared=3840x2160
[mc] configure: started ok
[mc] reconfigured for declared 3840x2160
[mc] configure: codec=4 mime=video/av01 3840x2160 declared=3840x2160
[mc] configure: started ok
started ok count: 3
[4] session end: 0 results (0 B), 25 submissions
```

The third `configure` has **identical** `codec`, `mime`, `w`/`h` and
`declared` values as the second. The rebuild predicate is

```c
changed = (dcfg.width  != (uint32_t)c->declared_w) ||
          (dcfg.height != (uint32_t)c->declared_h) ||
          (new_codec   != c->codec_id);
```

and `c->declared_w/h` and `c->codec_id` were already updated to exactly those
values before the check on the previous DECCFG, so `changed` should be false.
The origin of the third configure has not been located yet.

## 6. Failure mode (measured)

* 19–25 uplink units are submitted and **accepted** by the daemon.
* Trace line per queued unit shows the input fits: `in_len=179865 cap=8847360`.
* MediaCodec emits **no output at all** — not even an
  `INFO_OUTPUT_FORMAT_CHANGED`, so the client never receives a geometry frame.
* No error anywhere: the daemon logs no `execute failed`, no `dequeueOutputBuffer`
  error, no `frame exceeds slot`; the session simply ends when the client times out.
* Forcing queue depth / pipeline depth changes nothing.

## 7. The current configure code (verbatim)

`mc_configure()` — builds the codec from `c->w`, `c->h`, `c->codec_id`:

```c
static int mc_configure(struct mc_ctx *c, const struct accel_hello *hello)
{
    AMediaFormat *fmt = AMediaFormat_new();
    if (!fmt) {
        snprintf(c->why, sizeof(c->why), "AMediaFormat_new failed");
        return -1;
    }

    /* Take the codec from the client when it said so; otherwise start with
     * H.264 and re-derive from the first unit.  A wrong guess fails at the
     * first parameter set, not silently. */
    c->codec_id = (c->declared_codec >= 0) ? c->declared_codec : MC_H264;

    /* The declared size, or a 1080p guess.
     *
     * This is the P0.1 fix.  MediaCodec's adaptive-playback ceiling is
     * max(w,1920) x max(h,1088) of what is configured HERE, and a stream
     * above it decodes to zero frames with no error at all.  Guessing 1080p
     * is what silently killed an 810x1440 portrait clip. */
    if (c->declared_w > 0 && c->declared_h > 0) {
        c->w = c->declared_w;
        c->h = c->declared_h;
    } else {
        c->w = 1920;
        c->h = 1080;
        if (hello && hello->v1.want_slot_size >= 1920ull * 1088ull * 3 / 2) {
            /* keep the defaults; the client's slot size suggests 1080p-class */
        }
    }

    /* Unconditional, and deliberately so: "no codec was ever configured" and
     * "a codec was configured and produced nothing" are indistinguishable in
     * the daemon log without this, and that ambiguity cost two debugging
     * rounds.  It fires once or twice per session. */
    fprintf(stderr, "[mc] configure: codec=%d mime=%s %dx%d declared=%dx%d\n",
            c->codec_id, mc_mime(c->codec_id) ? mc_mime(c->codec_id) : "?",
            c->w, c->h, c->declared_w, c->declared_h);

    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mc_mime(c->codec_id));
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, c->w);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, c->h);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024);

    /* adaptive playback: declare the largest size that may appear later, so
     * the codec pre-allocates its output pool and a mid-stream resolution
     * change does not need a reconfigure.  Smaller wastes memory; smaller
     * than the stream forces a reconfigure. */
    /* Adaptive playback is a property of the NAL-based codecs: their SPS can
     * announce a new size mid-stream and the decoder must already own a big
     * enough pool.  AV1, VP8 and VP9 carry no such thing, and constraining
     * those decoders with an exactly-sized ceiling is at best ignored and at
     * worst rejects the stream.  Measured: AV1 2560x1440 decodes, AV1
     * 3840x2160 produces nothing at all, and the only config difference
     * between them is these numbers. */
    if (c->codec_id == MC_H264 || c->codec_id == MC_HEVC) {
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH,
                              c->w > 1920 ? c->w : 1920);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT,
                              c->h > 1088 ? c->h : 1088);
    }

    /* "low-latency" as a literal string, not AMEDIAFORMAT_KEY_LOW_LATENCY:
     * that symbol is introduced in API 30 while this builds against 29.  The
     * key is just a string; writing it avoids raising the build API and
     * avoids weak-symbol checks.  Older devices ignore unknown keys, which is
     * the pre-existing behaviour and never an error.
     *
     * Why it matters: MediaCodec normally holds 2-3 inputs back, so a
     * consumer that keeps only 3 frames in flight deadlocks against it -
     * each side waits for the other.  DMD_NO_LOW_LATENCY=1 disables the key
     * for decoder diagnostics. */
    if (!getenv("DMD_NO_LOW_LATENCY"))
        AMediaFormat_setInt32(fmt, "low-latency", 1);

    /* Decode order instead of display order.  With B-frames and display
     * order the first frame only emerges after the 4th input, which is the
     * same mutual wait in a different costume.  Forcing this cuts the lag
     * from 4 to 1, so no drain/rebuild is needed.  Vendor extension: absent
     * from NDK headers, ignored elsewhere. */
    if (!getenv("DMD_NO_PICTURE_ORDER"))
        AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-picture-order.enable", 1);

    c->codec = AMediaCodec_createDecoderByType(mc_mime(c->codec_id));
    if (!c->codec) {
        snprintf(c->why, sizeof(c->why), "no decoder for %s",
                 mc_mime(c->codec_id));
        fprintf(stderr, "[mc] configure FAILED: createDecoderByType\n");
        AMediaFormat_delete(fmt);
        return -1;
    }

    media_status_t st = AMediaCodec_configure(c->codec, fmt, NULL, NULL, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) {
        /* CRITICAL: once createDecoderByType succeeds, Codec2 has already
         * started its callback thread.  Deleting the codec without stopping
         * it destroys a mutex that thread is using, and the process dies with
         * SIGABRT inside Codec2's own thread.  The blast radius is the whole
         * device: the watchdog restarts into the same failure and hardware
         * decoding is dead everywhere, including codecs that were fine.
         *
         * stop() on a codec that never started is safe - the NDK allows it in
         * the Configured state and returns an error code without crashing.
         * The return value is deliberately ignored: the only goal is letting
         * Codec2 reap its callback thread. */
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
        c->codec = NULL;
        snprintf(c->why, sizeof(c->why), "configure failed (%d)", (int)st);
        fprintf(stderr, "[mc] configure FAILED: AMediaCodec_configure=%d\n", (int)st);
        return -1;
    }

    st = AMediaCodec_start(c->codec);
    if (st != AMEDIA_OK) {
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
        c->codec = NULL;
        snprintf(c->why, sizeof(c->why), "start failed (%d)", (int)st);
        fprintf(stderr, "[mc] configure FAILED: AMediaCodec_start=%d\n", (int)st);
        return -1;
    }
    fprintf(stderr, "[mc] configure: started ok\n");
    return 0;
}
```

The DECCFG branch inside `mc_execute()` — the only place that rebuilds the codec:

```c
        if (dh.magic == ACCEL_FRAME_MAGIC && dh.kind == ACCEL_KIND_DECCFG) {
            if (in_len < sizeof(dh) + sizeof(struct accel_dec_cfg)) {
                snprintf(c->why, sizeof(c->why), "short DECCFG (%zu)", in_len);
                c->failed = 1;
                return -1;
            }
            struct accel_dec_cfg dcfg;
            memcpy(&dcfg, in + sizeof(dh), sizeof(dcfg));
            int new_codec = (dcfg.codec == ACCEL_CODEC_UNKNOWN)
                                ? c->codec_id : mc_from_wire(dcfg.codec);
            if (new_codec < 0)
                new_codec = c->codec_id;
            int changed = (dcfg.width  != (uint32_t)c->declared_w) ||
                          (dcfg.height != (uint32_t)c->declared_h) ||
                          (new_codec   != c->codec_id);
            c->declared_w = (int)dcfg.width;
            c->declared_h = (int)dcfg.height;
            c->declared_codec = new_codec;
            c->cfg_seen = 1;
            if (changed && c->codec) {
                /* configure() again is not a thing: the ceiling is baked in,
                 * so the codec is rebuilt.  stop() first - deleting a started
                 * codec races Codec2's callback thread (see mc_configure). */
                AMediaCodec_stop(c->codec);
                AMediaCodec_delete(c->codec);
                c->codec = NULL;
                c->csd_len = 0;
                c->csd_submitted = 0;
                c->fmt_dirty = 1;
                c->codec_id = new_codec;
                if (mc_configure(c, NULL) < 0) {
                    c->failed = 1;
                    return -1;
                }
                fprintf(stderr, "[mc] reconfigured for declared %ux%u\n",
                        c->declared_w, c->declared_h);
            }
            t->flags |= ACCEL_TF_ACCEPTED;
            return 0;
        }
```

`mc_context_create()` — the first configuration, made with a GUESS before the
client has declared anything:

```c
static int mc_context_create(void **ctx_out, const struct accel_hello *hello)
{
    struct mc_ctx *c = calloc(1, sizeof(*c));
    if (!c)
        return -1;
    c->layout = -1;
    c->color_format = -1;
    c->declared_codec = -1;

    if (mc_configure(c, hello) < 0) {
        fprintf(stderr, "[mc] context creation FAILED (configure)\n");
        free(c);
        return -1;
    }
    fprintf(stderr, "[mc] context ready\n");
    *ctx_out = c;
    return 0;
}
```

## 8. What has already been ruled out (each with evidence)

| Hypothesis | Evidence it is wrong |
|---|---|
| Device cannot decode AV1 4K | native probe: 30 buffers, 12,441,600 B each |
| 4K is too large for the transport | HEVC 4K passes 30/30 through the same path |
| Downlink slot too small | slot granted = 13,000,000 B, 4K NV12 = 12,441,600 B |
| Input buffer too small | trace shows `cap=8847360` for `in_len=179865` |
| DECCFG not delivered / not applied | log shows `mime=video/av01 3840x2160 declared=3840x2160` |
| `MAX_WIDTH`/`MAX_HEIGHT` keys | already restricted to H.264/HEVC; AV1 4K still fails |
| Vendor keys `low-latency` / `vendor.qti-ext-dec-picture-order.enable` | restarted the daemon with `DMD_NO_LOW_LATENCY=1 DMD_NO_PICTURE_ORDER=1`; AV1 4K still fails |
| Daemon crash / OOM | process alive throughout, same inode, 3.7 GB free |
| Extra 32-byte transport header fed to the decoder | already stripped before the decoder sees any byte; AV1 2K was fixed by exactly this, AV1 4K unaffected |
| Configure exactly once (build for 4K directly) | **attempted and reverted** — the implementation left the session with no codec at all (all four formats zero frames, daemon logged one hello and no session end). Reverted to the state described above. The idea itself is untested. |

## 9. Hypotheses still open

1. **The third rebuild destroys the decoder.** A 4K AV1 decoder is built, then
   immediately torn down and rebuilt; the second instance accepts input and
   never produces output. If so the fix is to find and remove the redundant
   rebuild, or to skip rebuild when nothing changed.
2. **Two instances of the codec compete for a limited resource** (e.g.
   Codec2/HW decoder instances or secure buffers) at 4K only, and the survivor
   is in a broken state.
3. **The DECCFG-driven rebuild is itself the problem at 4K** regardless of the
   third one — i.e. configure-once may still be the right fix, but it must be
   implemented so that a codec always exists (the earlier attempt failed at
   that, not at the idea).

## 10. What would settle it

1. Locate the source of the third `configure` call (it is logged between
   `[mc] reconfigured for declared 3840x2160` and the end of the session, with
   no other log line in between).
2. Print a stack/identity at each `mc_configure` entry (e.g. a caller tag:
   `context_create` / `deccfg` / `first-unit`) — that alone would name it.
3. Compare `AMediaCodec` behaviour when the decoder is built once for 4K versus
   built-then-rebuilt, on the same device.

## 11. Files

| Path | Role |
|---|---|
| `src/backend_mediacodec.c` | daemon-side MediaCodec decode backend (the file in question) |
| `vaapi/tva_va.c` | the libva driver (client side) |
| `include/accel.h` | wire protocol: `ACCEL_KIND_DECCFG`, `struct accel_dec_cfg` |
| `doc/REVIEW-2026-12-06.md` | running log of measurements and corrections |


---

## Resolution (2026-12-06)

The third configure came from the `sniff_codec()` branch, as suspected. It
looked for an Annex-B start code inside the AV1 OBU payload; a 4K frame has
more bytes than a 2K one, so it was more likely to contain `00 00 01`, and the
byte after it then read as an H.264 or HEVC NAL type. That produced a
"different codec" verdict and rebuilt the freshly configured AV1 decoder.
`mc_configure()` restored `codec_id` from `declared_codec`, which is why the
rebuild showed up as a third configure with identical parameters.

Fix (`a554e7e`):

* **A1** — sniff runs only when no DECCFG arrived, or when it declared
  `ACCEL_CODEC_UNKNOWN`. An explicit declaration is authoritative.
* **A2** — `mc_configure()` logs a caller tag and a sequence number, so a
  rebuild names itself.
* **A3** — AV1 / VP8 / VP9 payloads are submitted whole; they are no longer
  scanned for start codes, which was also splitting OBUs into bogus units.
* **A4** — the rebuild path stops and deletes only a non-NULL codec.

Measured after the fix, all seven cases PASS with frames stored == synced ==
VCL units:

| Case | Frames |
|---|---|
| H.264 1280×720 / 810×1440 / 1282×722 | 90/90 each |
| HEVC 2560×1440 / 3840×2160 | 30/30 each |
| AV1 2560×1440 | **30/30** (was 27/30) |
| AV1 3840×2160 | **30/30** (was 0) |

AV1 2K improved as well: A3 stopped splitting its OBUs.

---

> 原文件：`doc/REVIEW-2026-12-06.md`

## 现状审查报告（阶段 A）

> 依据：`termux-accel-mediacodec-vaapi-plan.md` §3 阶段 A / §8。
> 生成时间：2026-12-06 09:24 (Asia/Shanghai)
> 审查范围：`/home/CELEFT/dsh/qq/tva` 当前 checkout。
> **本文件只报告现状与计划，本轮未修改任何代码。**

---

## 1. 环境（实测）

| 项 | 值 |
|---|---|
| 内核 / 架构 | `6.1.57-android14-11-maybe-dirty` / `aarch64` |
| 用户空间 | Debian forky/sid，`TMOE_PROOT=true`（PRoot 容器） |
| 真实 uid | 10460（Termux app uid）；容器内伪造为 1000 |
| 可见 Android 路径 | `/system` ✅、`/apex` ✅、`/media/termux`（= `/data/data/com.termux/files`）✅ |
| **不可见** | **`/vendor` ❌**（gralloc mapper HAL 所在） |
| DRM | `/dev/dri/renderD128` 存在但 `open()` **EACCES**；`/dev/kgsl-3d0` 可打开 |
| X | `termux-x11 :0` 存活；`DISPLAY=:0`，`xdpyinfo` 通 |
| NDK | `android-ndk-r30`，`Pkg.Revision 30.0.16248370`，clang API 34–37 |
| 目标 | `aarch64-linux-android`；`build-ndk.sh` 默认 `API=29`，可 `API=36` 覆盖 |
| 容器工具 | libva 1.23、`vainfo`、`ffmpeg 8.x`（含 vaapi）、gcc 15.2 |

**目标 ABI**：aarch64；**Android API**：构建默认 29，实测评测用 36。

---

## 2. 状态表（按要求的六类）

### 2.1 已实现且代码可确认

| 模块 | 位置 | 证据 |
|---|---|---|
| IPC v2：memfd + 双环 + eventfd + SCM_RIGHTS | `src/tva.c`（672 行） | 代码 + 主机测试 |
| 守护进程：握手 / 版本协商 / 后端选择 / 服务循环 | `src/acceld.c`（1056 行），`pump_uplink:233`、`pump_drain:322`、`pump_synthetic:363` | 代码 + harness |
| 后端注册表 / 设备选择 | `src/accel.c`（303 行） | `--list-backends` 实测 6 项 |
| VA-API 驱动：libva 驱动 ABI | `vaapi/tva_va.c`（1677 行） | `vainfo` 实测 11 入口点 |
| VA-API → IPC 传输 | `vaapi/tva_link.c`（318 行） | 协议级实测 |
| 编码后端 `venc.mediacodec` | `src/backend_mediacodec_enc.c`（471 行） | NDK 构建 + 注册实测 |

### 2.2 已编译但未验证

| 模块 | 说明 |
|---|---|
| `src/backend_mediacodec.c`（819 行） | 解码后端。NDK 交叉构建 0 警告；`--list-backends` 可见 `vdec.mediacodec`；**从未产出过一帧真帧** |
| `src/backend_mediacodec_enc.c`（471 行） | 编码后端。同上，**从未产出过码流** |

### 2.3 已通过合成 / 主机测试

| 项 | 结果 |
|---|---|
| harness 全集（L1） | **26 PASS / 0 FAIL / 3 SKIP**，exit 0 |
| v2 双环往返 | `results 20, submitted 20, corrupt 0, mispaired 0` |
| v1 短包兼容 | 正确降级、不挂起 |
| fd 泄漏 / 客户端崩溃容错 / 单实例 / 优雅退出 | 全 PASS |
| `vainfo` profile 枚举 | 11 入口点（7×VLD + 4×EncSlice），driver 名可读 |
| VA-API 解码桥（协议级，null 后端） | daemon 侧 **98 units 提交与结果精确配对**（1 DECCFG + 97 NAL） |
| VA-API 编码桥（协议级，null 后端） | daemon 侧 **7 units 配对**（1 ENCCFG + 6 帧） |

### 2.4 已通过真实 Android MediaCodec 测试

**无。一条都没有。**

实测证据（2026-12-06，PRoot 内，用仓库自带 `tools/mcprobe.c`）：

```
stream      testdata/h264_baseline.h264 (1213969 bytes, 97 NAL units)
declared    1280x720   mime video/avc
codec       by type video/avc -> 0xb4000070c960c1f0
calling     AMediaCodec_configure(1280x720)
configure   status 0
calling     AMediaCodec_start()
start       status 0
gralloc-mapper is missing
            → SIGABRT, exit 134
```

`create` / `configure` / `start` 全部成功，**第一次取 buffer 就死**。与文档 §1.2 / §6.2 完全一致。

### 2.5 已通过 PRoot + FFmpeg 端到端

**无。**

### 2.6 尚未实现

| 项 | 位置 / 说明 |
|---|---|
| **`vaRenderPicture` 对未知 `VABuffer` 类型静默忽略** | `vaapi/tva_va.c` `tva_RenderPicture` 的 `default: break;`。**违反文档 §2 阶段 C「不支持的 Buffer 类型必须返回正确错误，不可静默忽略」** |
| **EOS / flush 路径** | VA-API 驱动从不发 `ACCEL_KIND_EOS`；解码路径无 flush 入口（文档 P0 要求） |
| `vaExportSurfaceHandle` / `vaAcquireBufferHandle` | 返回 `VA_STATUS_ERROR_UNIMPLEMENTED`（与「不用 DMA-BUF」一致，但需确认 Stage E 是否依赖它） |
| 子画面 / 显示属性 / VPP / 多帧上下文 | 27 个 vtable 项仍为桩（`vaPutSurface`、`vaLockSurface`、`vaCreateSubpicture` 等） |
| SPS 解析（非 VA-API 路径） | VA-API 路径依赖 ffmpeg 的 `vaCreateContext(w,h)`，已由 `ACCEL_KIND_DECCFG` 传给 daemon；`accel-client --file` 路径仍缺 SPS 解析 |
| GPU fence | `fence` 恒 0 —— 文档 §6.4 允许，但不得声称已实现 |
| 性能数据 | 无（无法在无 L2 的情况下测得） |

---

## 3. 真实调用链（含代码位置）

```
ffmpeg (PRoot)
  │  ①
  ▼
libva 1.23  ── dlopen(LIBVA_DRIVER_NAME=tva) ──► vaapi/tva_drv_video.so
  │  ②                                               __vaDriverInit_1_23
  ▼                                                  → tva_InitContext
vaapi/tva_va.c                                       → tva_va_fill_vtable (60 桩)
  │  ③  vaCreateConfig/Context/Surfaces              → 33 项真实实现覆盖
  │      vaBeginPicture → vaRenderPicture(分类) → vaEndPicture(提交)
  ▼
vaapi/tva_link.c   tva_va_link_open() / tva_va_link_submit_iov()
  │  ④  AF_UNIX connect + accel_hello(device=VDEC) + reply + tva_recv_handoff
  ▼
src/tva.c   tva_attach / tva_produce_* / tva_peek / tva_release
  │  ⑤  memfd 双环 + 2×eventfd + SCM_RIGHTS
  ▼
src/acceld.c   pump_uplink(233) / pump_drain(322)
  │  ⑥  按 hello.device 选后端（accel.c 注册表）
  ▼
src/backend_mediacodec.c   mc_execute(499) / mc_poll_output(666)
  │  ⑦  ACCEL_TF_ACCEPTED / ACCEL_TF_PRODUCED 两个独立事实
  ▼
Android MediaCodec ──✗ ⑧ 在这里断：gralloc-mapper is missing
  │
  ▼（设计上应如此，但本机做不到）
memfd 下行槽 → vaapi/tva_va.c drain_once → surf_store_frame（stride/slice 重排）
  │  ⑨
  ▼
VA surface → ffmpeg 经 vaDeriveImage + vaMapBuffer 读回
```

**断点位置：⑧。** 不是 IPC、不是驱动、不是协议，而是 **MediaCodec 无法在 PRoot 内取 buffer**。

---

## 4. 最早断点与复现

**断点**：没有任何一个进程能在「能看到 `/vendor` 的 Android 原生环境」里运行 `acceld`。

两个方向都堵死：

1. **PRoot 内**：MediaCodec 首次取 buffer → `gralloc-mapper is missing` → SIGABRT。
   复现命令（已跑，见 §2.4）：
   ```sh
   LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 /tmp/mcprobe_now \
       testdata/h264_baseline.h264 1280 720
   ```

2. **Termux 原生侧**：本会话没有可用的原生执行通道。
   - `runsv sshd` 曾存在，但 **`/etc/ssh` 不存在（无主机密钥）→ 从未监听**；8022/22 均 NOT listening。
   - `runsvdir` 探测时（2026-12-06 09:23）被本 agent 的 `kill -HUP` 误伤，监督树已消失。
     **`termux-x11`（pid 5783）仍存活，X 正常**；损失的是服务监督能力（sshd/ssh-agent/svlogd）。
     恢复方法见 §7。

因此在**当前状态下 L2 无法开始**，这决定了后续全部 P0 任务的可行性。

---

## 5. 与文档要求的差距（按优先级）

| # | 差距 | 文档条目 | 严重度 |
|---|---|---|---|
| 1 | 原生执行通道不可用 → L2 无法开始 | §2.1 P0、§5.1 L2 | **阻塞** |
| 2 | `vaRenderPicture` 静默忽略未知 Buffer 类型 | §2 阶段 C | 高（明确禁止） |
| 3 | 无 EOS / flush | §2.1 P0「输入输出闭环」 | 高 |
| 4 | `vaExportSurfaceHandle` 未实现，Stage E 可能需要 | §3 阶段 E | 待验证 |
| 5 | 真机能力查询（codec 列表/profile/对齐）未实现，能力表是硬编码 | §4.1 | 中 |
| 6 | 无任何性能数据 | §3 阶段 F | 中（依赖 L2） |
| 7 | `tva/` 在 git 里**零提交**（仓库根是 `$HOME`） | §7.4 | 中（交付风险） |

---

## 6. 修改计划（待确认后执行）

**P0（阻塞项，必须先解）**

1. **建立原生执行通道** —— 三选一：
   - a) 用户在 Termux 会话里直接启动 acceld（最简，见 §7 命令）；
   - b) 修复 sshd：原生执行 `ssh-keygen -A` + 生成密钥对 + 写 `authorized_keys`；
   - c) 恢复 runsvdir 后，用 runit 服务托管 acceld。
2. **L2 真机验证**：`build-ndk/acceld` 原生运行 + 真实 H.264，核对帧数、`stride/slice-height/crop/color-format`。
3. **810×1440 竖屏用例**：验证 `ACCEL_KIND_DECCFG` 传递真实尺寸（当前协议已实现，未在真机验证）。

**P1（代码补齐，可与 P0 并行设计）**

4. `vaRenderPicture` 严格按 Buffer 类型分类，未知类型返回明确错误码（+ harness 用例）。
5. EOS / flush：定义 VA-API 侧的 EOS 触发点，驱动发 `ACCEL_KIND_EOS`，后端处理。
6. 能力查询改为运行时来自 MediaCodec（`AMediaCodecList` / `AMediaCodecInfo`），只公布交集。

**P2（L2 之后）**

7. FFmpeg 端到端（`-hwaccel vaapi` 与 `hwdownload` 两条），确认是否需要 `vaExportSurfaceHandle`。
8. 性能基准（FPS / P50 / P95 / CPU / RSS / 丢帧 / 背压）。

---

## 7. 需要用户执行的一件事

在原生的 Termux 会话（不是这个 PRoot）里运行：

```sh
## 恢复 termux-services 监督树（本 agent 误伤，见 §4）
runsvdir -P $PREFIX/var/service &

## 传真实码流到 Termux 侧
cp /home/CELEFT/dsh/qq/tva/build-ndk/acceld  $PREFIX/bin/
cp /home/CELEFT/dsh/qq/tva/testdata/*.h264   $PREFIX/tmp/

## 启动 daemon（原生侧）
export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec $PREFIX/bin/acceld -v &
```

之后回到容器内跑协议级验收 `vaapi/tva_va_smoke`，即可得到 L2/L3 证据。

---

## 8. 本轮未做的事（按文档要求）

- 未修改任何代码。
- 未把「构建成功」「能力枚举」当作硬件功能已验证。
- 未编造任何性能数据。

---

## 阶段 B/C 执行结果（2026-12-06 09:30–09:36）

> 追加于审查报告之后。**L2 已通过**，L3 定位到明确缺口。

## 9.1 前提：原生 daemon 已跑起来

用户侧在 Termux 原生会话启动：

```sh
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec \
  <rootfs>/home/CELEFT/dsh/qq/tva/build-ndk/acceld -v -t &
```

容器内经 `/tmp/termux-accel/termux-accel.sock` 可见（`--mount` 已共享 usr/tmp）。

## 9.2 L2：真实 MediaCodec 解码 —— **通过**

`vaapi/tva_va_smoke` 三种尺寸，全部 exit 0：

| 码流 | 尺寸 | stored | 输出 pitch | luma 校验和 | 结果 |
|---|---|---|---|---|---|
| h264_baseline.h264 | 1280×720 | 82 帧 | 1280 | 7,177,034 | PASS |
| **h264_portrait.h264** | **810×1440** | **82 帧** | **832** | 9,294,677 | **PASS** |
| h264_odd.h264 | 1282×722 | 74 帧 | 1344 | 7,428,812 | PASS |

- `geometry 1280x720 ... stride 1280 slice 720 crop 0,0,1279,719`（daemon 上报的真实几何）
- `no-surface=0`、`too-short=0`：`seq` 配对与 stride 重排均正确
- `vaSyncSurface` / `vaDeriveImage` / `vaMapBuffer` 全 success，`fourcc=0x3231564e`(NV12)
- **810×1440 是文档 §6.3 点名的静默零帧场景，此处确认已被 `ACCEL_KIND_DECCFG` 堵住**

## 9.3 本轮修掉的三个真 bug

| # | bug | 症状 | 修法 |
|---|---|---|---|
| 1 | `vaBufferInfo` 是生成桩 | `vaMapBuffer` 返回 UNIMPLEMENTED，**根本进不到驱动**；解码成功了却读不出帧 | 实现 `vaBufferInfo` + `vaMapBuffer2` |
| 2 | `vaCreateSurfaces2` 把 `VASurfaceAttribPixelFormat`(FOURCC) 当成 RT format 覆盖 | ffmpeg `Failed to create surface: 22` → **静默回落软解**（exit 0 + frame=90 的假象） | 只校验 fourcc，不覆盖 RT format |
| 3 | 冒烟测试取回路径静默失败 | 不打印任何东西就判 FAIL，掩盖了 bug 1 | 每步都打印状态 |

## 9.4 L3：FFmpeg 端到端 —— **未通过，缺口已精确定位**

ffmpeg 确认加载了我们的驱动：

```
[VAAPI] Opened VA display via X11 display :0.
[VAAPI] libva: Trying to open .../vaapi/tva_drv_video.so
[VAAPI] libva: Found init function __vaDriverInit_1_23
[VAAPI] VAAPI driver: termux-accel VAAPI bridge (MediaCodec).
```

注意：`-hwaccel vaapi` 默认只找 DRM render node，**必须显式** `-init_hw_device vaapi=va::0` 才会走 X11。

`vaRenderPicture` 实际收到的：

```
buf[0] type=0  (VAPictureParameterBufferH264) size=672
buf[1] type=1  (VAIQMatrixBuffer)
buf[0] type=4  (VASliceParameterBuffer)
buf[1] type=5  (VASliceData) size=26999  first=65 88 84 27
```

**`VASliceData` 是裸 slice NAL：无起始码、无 SPS/PPS。** 后端因此没有 CSD，MediaCodec 无法解码 → `vaSyncSurface` 超时 → ffmpeg 报 `Failed to sync surface`。

**责任划分（阶段 C 的核心问题）**：与 Mesa 的做法一致，**驱动必须从 `VAPictureParameterBufferH264` / `VASliceParameterBufferH264` 重建 SPS/PPS**（VAAPI 已经提供了构造 SPS 所需的全部字段：level_idc、pic_width_in_mbs、pic_height_in_mbs、frame_num、log2_max_frame_num、pic_order_cnt_type、chroma_format_idc、entropy_coding_mode 等），再按 Annex B 与 slice 一起下发。

这是下一步唯一的主要工作量，且**必须实现**，不能靠改协议绕过 —— 因为 daemon 不可能凭空知道 SPS。

## 9.5 下一步（优先级）

1. **实现 H.264 SPS/PPS 合成器**（bit writer + Exp-Golomb），从 VAAPI 参数结构体生成 SPS/PPS。
2. 在 `vaEndPicture` 里：首帧/参数变化时，先下发合成的 SPS/PPS，再下发 slice NAL。
3. 重跑 `ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi` 两条命令，用 `TVA_VA_DEBUG=1` 确认 `stored frame` 计数 > 0（**不得以 exit code 0 为准**）。
4. 通过后补 harness 用例，并把 `-hwaccel_output_format vaapi` + `hwdownload` 一起验。

---

## 阶段 B 追加：多格式 / 多分辨率矩阵（2026-12-06 09:40–10:00）

## 设备真实解码器（`AMediaCodec_createDecoderByType`，PRoot 内查询即可）
`video/avc` ✅　`video/hevc` ✅　`video/av01` ✅　`video/x-vnd.on2.vp9` ✅

## 实测矩阵（daemon 在 Termux 原生，驱动在 PRoot）

| 码流 | 尺寸 | 提交 | 同步 | 读回 | 结论 |
|---|---|---|---|---|---|
| h264_baseline | 1280×720 | 97/0 | 87 ok / 3 尾差 | ✅ luma 7,186,950 | **PASS** |
| h264_portrait | 810×1440 | 97/0 | 87 ok / 3 尾差 | ✅ 9,305,113 | **PASS** |
| h264_odd | 1282×722 | 97/0 | 87 ok / 3 尾差 | ✅ 7,438,899 | **PASS** |
| **hevc_2k** | **2560×1440** | 34/0 | 28 ok / 2 尾差 | ✅ 28,915,201 | **PASS** |
| **hevc_4k** | **3840×2160** | 34/0 | 28 ok / 2 尾差 | ✅ 65,443,718 | **PASS** |
| **av1_2k** | 2560×1440 | 提交正常 | 0 | ❌ 无帧 | **FAIL** |
| av1_4k | 3840×2160 | 超时未完成 | — | — | **未测** |

4K 需要 `TVA_VA_SLOT_BYTES=13000000`（下行槽按 3840×2160×1.5 算），否则放不下一帧。

## 本轮修复

| # | bug | 影响 |
|---|---|---|
| 1 | 非 NAL 编码器（VP8/VP9/AV1）也被**前置 4 字节起始码** | OBU 被破坏，MediaCodec 静默无输出 |
| 2 | `mc_codec` 与线上 `ACCEL_CODEC_*` 编号不一致（VP8=2/VP9=3 相反） | 强转会让 VP8 被当成 VP9 配置 |
| 3 | 冒烟测试全程不排空下行环 | 环满后 daemon 停摆，帧数记账失真（4K 只记到 6 帧） |
| 4 | 判定过严：尾部帧未刷出即算失败 | 增加 `depth` 容差并单独报告 |

## 未解决：AV1

提交链路完全正常（`declared to daemon: codec=4 2560x1440 profile=32`，
每帧一个 OBU 单元、无起始码），但 daemon 侧 **一帧不出、连 FORMAT 帧都没有**。
在 PRoot 内跑的隔离探针会被 gralloc 打断，**无法判定原生侧 AV1 是否可用**。

需要在原生侧跑一次隔离探针（见下方命令），才能区分「设备 AV1 解码器不支持该码流」
与「后端 AV1 路径有 bug」。**在此之前不得声称 AV1 可用。**

## 未解决：尾部帧需要 EOS

驱动尚未发送 `ACCEL_KIND_EOS`，MediaCodec 会扣住最后几帧不吐。所有配置都因此
少 2–3 帧。这是文档 P0「输入输出闭环」的一部分，下一步补。


---

## 阶段 B 收尾：EOS 与帧数对齐（2026-12-06 10:06–10:10）

## 结果：所有配置的帧数与 VCL 单元数**完全一致**，零失败

| 码流 | 尺寸 | stored | submitted | synced |
|---|---|---|---|---|
| h264_baseline | 1280×720 | 90 | 97 ok / 0 failed | **90 ok / 0 failed** |
| h264_portrait | 810×1440 | 90 | 97 ok / 0 failed | **90 ok / 0 failed** |
| h264_odd | 1282×722 | 90 | 97 ok / 0 failed | **90 ok / 0 failed** |
| hevc_2k | 2560×1440 | 30 | 34 ok / 0 failed | **30 ok / 0 failed** |
| hevc_4k | 3840×2160 | 30 | 34 ok / 0 failed | **30 ok / 0 failed** |

对比 EOS 之前：720p 只存到 82 帧、4K 只存到 6 帧。**EOS 让尾部帧真正吐出来了。**

## 两个 bug

| # | bug | 症状 |
|---|---|---|
| 1 | 后端没有接收 `ACCEL_KIND_EOS` 的通路 | MediaCodec 扣住最后 2–3 帧，帧数永远对不上 |
| 2 | `vaSyncSurface` 只等"新帧"，不看 surface 是否已有帧 | 为 A surface 排空时把 B 的帧也收下了，随后同步 B 会一直等到超时：`stored 90` 但 `synced 87` |

第 2 条尤其隐蔽：帧全到了，报错却说"没帧到"。

## EOS 的定义（协议里原本没有）

**空 picture = flush**：`vaBeginPicture` 后直接 `vaEndPicture`、不调 `vaRenderPicture`。
ffmpeg 排空解码器就是这个动作，所以不是发明，是识别。


---

## SPS/PPS 合成器：已验证正确（2026-12-06 10:15）

## 判定方式（可重复）

用合成器生成 SPS/PPS，**拼上真实码流里的 IDR slice**，交给软解 ffmpeg：

```sh
/tmp/sps2 > /tmp/synth_ps.bin          # profile=ConstrainedBaseline, poc_type=2 …
cat /tmp/synth_ps.bin /tmp/slice.h264 > /tmp/try.h264
ffmpeg -f h264 -i /tmp/try.h264 -f null -
```

结果：

```
Stream #0:0: Video: yuv420p(progressive), 1280x720     ← 尺寸正确
frame=    1
```

**生成器语法正确。** 逐字节与真实 SPS 对比也几乎一致：

```
合成: 00 00 00 01 67 42 00 28 d9 00 50 05 b9 00 00 00 01 68 ce 3c 80
真实:            67 42 c0 1f d9 00 50 05 bb 01 10 …
                 └ profile 相同, level/constraints/vui 不同（均为合法取值）
```

## 一次误判（记录以免重犯）

先前用 `ffprobe` 直接喂纯 SPS/PPS 文件，得到 `width=0 height=0`，
我据此判定"生成器有 bug"。**那是错的**：该文件里没有 picture，
ffprobe 报 `missing picture in access unit` 是必然的，尺寸字段自然为空。
**验证 SPS 必须带一个真实 slice**，否则测的是解析器的空输入行为。

## 剩下的是什么

生成器没问题，那么 ffmpeg 端到端拿不到帧，问题在 **合成出的 SPS/PPS 如何送进
MediaCodec** 这一段：

- 目前把 SPS+PPS 作为**一个**上行单元提交，后端按"首 NAL 是参数集"整包累进 CSD；
- 真实码流（testdata）是逐个 NAL 提交，同一路径**工作正常**；
- 因此怀疑点集中在：整包 CSD vs 逐 NAL、以及 `mc_submit_csd` 在 codec 已 start
  之后的行为。

下一步应在这条边界上做对照实验：把合成的 SPS/PPS 拆成两个单元提交，其余不变，
看 ffmpeg 是否出帧。**改动很小，且是纯驱动侧（无需重启 daemon）。**

## ffmpeg 端到端：已定位但**未修复**（2026-12-06 10:16）

下一处根因已查明，但修复未完成：

**`ACCEL_KIND_DECCFG` 会重建 codec 并清空 CSD。** 驱动当前把合成的 SPS/PPS
发在 DECCFG **之前**，于是 daemon 先收下 SPS/PPS 累进 CSD，再用 DECCFG 重建
codec —— `c->csd_len = 0` —— 随后到达的 slice 就没有参数集了。

日志顺序确证：

```
[tva-va] synthesised SPS/PPS (21 bytes, split at 13)
[tva-va] declared to daemon: codec=0 1280x720 profile=13
[tva-va] EndPicture: 26999 bitstream bytes
[tva-va] SyncSurface(1): no frame arrived
```

**修法**：把参数集的下发挪到 DECCFG 之后、首个 slice 之前。

（本次尝试该挪动时改坏了 `tva_va.c` 的结构，已 `git checkout` 回退，
工作区保持在最后一个好提交 `9fb7d98`。下次应在挪动后用 `make` 立即验证。）

---

## AV1 修复结果（2026-12-06 10:25–10:34）

## 根因与修法

`mc_execute` 把整个 `in_len` 交给 MediaCodec，而 `in` 仍指向 `t->in`，
**包含 32 字节 `accel_frame_hdr`**。

- H.264/HEVC 从不暴露：Annex-B 解码器在下一个起始码处重同步，前面几十字节
  垃圾被当作可跳过数据。
- AV1/VP8/VP9 **无起始码、无重同步**：首个 OBU 被污染，解码器一帧不出且不报错。

修法：控制面分支（DECCFG/EOS）处理完之后、任何码流字节进入解码器之前剥掉
帧头。提交 `cddc55a`。

## 实测

| 码流 | 尺寸 | stored | 结果 |
|---|---|---|---|
| **av1_2k.ivf** | 2560×1440 | 27 | **PASS**（luma 28,116,549，真实像素） |
| av1_4k.ivf | 3840×2160 | 0 | **FAIL**（24 个单元已提交，daemon 零输出） |
| h264_baseline | 1280×720 | 90/90 | PASS（回归） |
| hevc_4k | 3840×2160 | 30/30 | PASS（回归） |

AV1 2K 与设备探针一致（30 帧产出），4K 不一致。

## 未决：AV1 4K

下行槽 13,000,000 B 足以容纳 4K NV12（12,441,600），DECCFG 也正确声明了
3840×2160，但零输出。两种可能未区分：

1. 该设备的 AV1 解码器不支持 4K（或为软解，性能/能力不足）；
2. 我们这条路径在 4K 上有别的限制。

**判定命令（原生侧）**：

```sh
/data/data/com.termux/files/usr/tmp/av1probe \
  /data/data/com.termux/files/usr/tmp/av1_4k.ivf 3840 2160
```

- 出 30 个 buffer → 我们的问题；
- 出 0 个或报错 → 设备 AV1 4K 能力不足，VA-API 侧应按 2K 上限公布能力。

## AV1 4K 未决（2026-12-06 10:39）

设备侧已排除：原生 `av1probe` 对 4K 出 **30 个 buffer、3840×2160、color-format 21、
largest 12,441,600 B**。设备能解 4K AV1。

我们的栈：24 个单元提交成功、DECCFG 正确声明 3840×2160、下行槽 13,000,000 B
（4K NV12 = 12,441,600），daemon 日志只有：

```
[1] handoff ok: down 8 x 13000000, up 8 x 8388608, map 171113984 B
[mc] reconfigured for declared 3840x2160
[1] peer closed (normal end of session)
```

**没有任何错误行。** 这排除了 configure 失败（那条路径会打
`backend <name> execute failed` 并置 `s->stop`），把范围压到两处：

1. `mc_execute` 的 `if (!ib || cap < in_len)`：4K 帧超出 MediaCodec 输入 buffer 容量，
   返回 0 且不置 `ACCEPTED` → 单元原地重试 → 客户端卡住，`why` 不打印；
2. daemon 服务循环里 `pump_uplink` 持续返回 >0，`pump_drain` 被饿死 → 有输出但没人取。

两者都表现为「静默卡住」，与日志一致。

**下一步（需改后端 + 重启 daemon）**：在 `mc_execute` 的入队处加一条始终打印的日志，
记录 `in_len`、`cap`、`dequeueInputBuffer` 返回值、以及 `ACCEPTED` 是否置位；
在 `mc_poll_output` 加一条记录每次 dequeue 结果的日志。
一条 4K 复现即可区分上面两种。

**在此之前，AV1 只算 2K 可用，4K 未支持，不得对外声称 4K。**

## 注册回归：configure-once 改坏了全部格式（2026-12-06 10:57）

试图「只 configure 一次、用声明的真实尺寸」以对齐原生探针的行为，结果**四种格式全部零帧**：

| 码流 | stored | synced |
|---|---|---|
| av1_4k | 0 | 0 |
| av1_2k | 0 | 0 |
| hevc_4k | 0 | 0 |
| h264_baseline | 0 | 0 |

daemon 日志只有 3 行（一次 hello、一次 handoff、**没有 session end**），
说明第一个会话就挂死、后续三个连不上 —— 新加的 `if (!c->codec) mc_configure(...)`
路径没有被走到，而 `mc_context_create` 已经不再配置，于是根本没有解码器。

已 `git revert` 该提交，回到 `3d34ddd`（H.264 ✅ / HEVC 4K ✅ / AV1 2K ✅）。

**教训**：后端缺一条「首次使用时才创建 codec」的兜底日志，导致
「没配置」和「配置了但不出帧」在日志上无法区分。下次改这条路径前，
应先给 `mc_context_create` 与首次 `mc_execute` 各加一条无条件日志。


---

## AV1 4K 结案（2026-12-06 11:38）

## 根因

`sniff_codec()` 在 AV1 OBU 负载里按 Annex-B 起始码扫描，读到 `00 00 01`
之后的下一个字节就当作 NAL 头解读。4K 帧字节数是 2K 的两倍多，撞上该序列的
概率更高；一旦撞上就判定「codec 与当前不同」，于是把刚建好的 AV1 解码器
stop/delete 重建。`mc_configure()` 又从 `declared_codec` 覆写回 AV1，
所以日志里表现为**第三次参数完全相同的 configure**。

## 修复（`a554e7e`）

- **A1** 仅在「未收到 DECCFG」或「DECCFG 声明 UNKNOWN」时才允许 sniff 覆盖；
- **A2** `mc_configure()` 输出 `caller=` 与递增序号；
- **A3** AV1/VP8/VP9 整包提交，不再扫描起始码（此前还会把一张图切成几块）；
- **A4** 重建路径先判空再 stop/delete。

## 实测（修复后，七项全绿）

| 用例 | 帧数 |
|---|---|
| H.264 1280×720 / 810×1440 / 1282×722 | 各 90/90 |
| HEVC 2560×1440 / 3840×2160 | 各 30/30 |
| AV1 2560×1440 | **30/30**（原 27/30） |
| AV1 3840×2160 | **30/30**（原 0） |

AV1 2K 顺带提升，是 A3 不再切分 OBU 的结果。

configure 调用链从 3 次降到 2 次，`first_unit_sniff` 出现 0 次。
