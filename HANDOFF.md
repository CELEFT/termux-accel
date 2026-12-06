# termux-accel 交接说明

> 用途：把当前成果交给**更完整的环境**（真 Termux + NDK + proot-distro）做验收。
> 生成时间：2026-09-30 · 版本：**协议 v2**（双环）· 5,261 行 · 许可 MIT

---

## 0.0 勘误 —— 2026-09-30 实测更正（先读）

本文件（和 NEXT-AGENT.md §0.5）此前有一条核心结论是**错的**，会让下一位 agent 白跑一天。
实测环境：vivo V2352A / 高通 SM8635 / Android 14 / 内核 6.1.57-android14，
跑在 TMOE 的 Debian(proot) 容器里。

| 原文断言 | 实测结果 |
|---|---|
| §4「`/system/lib64/libmediandk.so` 在挂载命名空间内不可见」 | ❌ **错**。它可见：241,736 B，导出 309 个符号。`/system` 和 `/apex` 都被 proot `--mount` 进来了 |
| §0.5「NDK 二进制在 glibc rootfs 里跑不了」 | ❌ **错**。NDK 编的 hello-world 直接执行成功；`build-ndk/acceld --list-backends` 也正常跑出 `vdec.mediacodec` |
| §1「本沙箱结果 17 PASS / 0 FAIL / 2 SKIP」 | ⚠️ 数字已变：修掉一个 GCC 15 新警告后是 **22 PASS / 0 FAIL / 3 SKIP** |
| §4「本沙箱无 Termux（`/data/data/com.termux` 不存在）」 | ⚠️ 半对：容器内确实看不到那个路径，但 **`/media/termux` 就是它**（proot 的 `--mount=/data/data/com.termux/files:/media/termux`），整个 Termux 前缀可见可写 |

**真正卡住真机解码的原因，是两件与 libc 无关的事：**

1. **没有 `/linkerconfig/ld.config.txt`** → bionic 退回退化命名空间，只搜 `/system/lib64`，
   而 `libmedia.so` 需要的 `libandroidicu.so` 只在 `/apex/com.android.i18n/lib64/`。
   → 必须 `export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64`。
2. **proot 没挂 `/vendor`**（启动参数里只有 `--mount=/system --mount=/apex`）→
   gralloc mapper HAL 拿不到 → `libui.so` 在**第一次取 buffer** 时
   `LOG_ALWAYS_FATAL("gralloc-mapper is missing")` 并 SIGABRT。
   实测 `create` / `configure` / `start` **全部返回 AMEDIA_OK**，然后进程就死了。

**结论：P0.3 的解码验收必须去 mapper 可达的地方做（Termux 原生侧，这也是本项目的设计意图），
但不能再说成"Android 二进制在 proot 里跑不了"。** 细节与完整证据见 NEXT-AGENT.md §0.5。

量这条边界的工具已入库：`tools/mcprobe.c`。

---

## 0. 一句话状态

**管道是通的，而且双向；管道里流的是合成帧，不是视频。**
IPC 层、守护进程、探针、客户端、生命周期脚本全部完成并通过本机可验证项；
`vdec.mediacodec` 真实后端**已写完但从未在真机上跑过一次**。

## 1. 拿到后先跑这一条

```sh
cd tva
bash scripts/harness.sh -v
```

退出码 = 失败项数（0 即全绿）。会逐项打印 PASS/FAIL/SKIP，SKIP 带原因。
本沙箱结果：**17 PASS / 0 FAIL / 2 SKIP**（跳过的是需要 mediandk 的两项）。

---

## 2. 本轮做了什么（按重要性）

### 2.1 双环协议 v2 —— 修掉一个**架构级漏洞**

v1 只有一个环（守护进程产出、客户端消费）。这意味着**推理和编码在 v1 里结构上不可能存在**：
它们都需要客户端先提交输入。我之前把 `accel_task.in` 字段写进了结构体，
却**没有任何一条路径能让客户端真的投递输入**——有字段、无通路。

v2 在同一个 memfd 里放两条独立环，各自单生产者单消费者，各自独立 eventfd：

| 环 | 方向 | 生产者 | 用途 |
|---|---|---|---|
| `TVA_RING_DOWN` | 守护进程 → 客户端 | 守护进程 | 解码结果 / 推理输出 |
| `TVA_RING_UP` | 客户端 → 守护进程 | 客户端 | 码流 / 推理输入 |

共用一个 eventfd 会让每次通知都唤醒错误的一侧，白多一轮 poll。
方向由 API 强制（`tva_can_produce/consume`），搞反是干净失败，不是两个写者抢 `head`。

### 2.2 版本区间协商 + 修掉它自带的挂起 bug

改成"接受 `[1..2]`、取较小值"之后我发现：**区间协商如果无条件读最新最大的结构体，就是假的。**
真实 v1 客户端只发 32 字节，守护进程会永远等那多出来的 16 字节——
表现为"连接建立了但毫无反应"，最糟的故障形态。

修正：先读**固定 32 字节前缀**（含 `version`），据版本再决定多读多少。
用 `_Static_assert(offsetof(...) == sizeof(prefix))` 把"扩展必须紧跟前缀"钉成编译期约束。

探针带 `--simulate-v1`，专门复现这条路径。本机已验证：`negotiated v1, uplink absent, map 528896 B`。

### 2.3 后端契约显式化 —— 又修掉两个真 bug

MediaCodec 是**异步流水线**：投一个码流单元，可能产出 0~N 帧，且输入满时给背压。
"调 execute 拿结果"这一个返回值表达不了。改成两个独立事实：

- `ACCEL_TF_ACCEPTED` —— 提交被消化，调用方可以释放 uplink 槽（**没置位就必须留在环里重试**，丢掉会毁参考帧链）
- `ACCEL_TF_PRODUCED` —— 结果已写入 `task->out`，调用方提交 downlink 槽

由此暴露并修掉的两个 bug：

| bug | 症状 | 根因 |
|---|---|---|
| **幽灵帧** | `corrupt 8`（正好等于环深 8），帧头 magic/len 都对但 `seq=0 kind=0` | 我把"排空"和"生成"合并成一个 `execute(NULL)`，合成后端被要求"排空"时又造了一帧 |
| **提交回放** | `submitted 19 / results 20` | `null_fill` 没声明 `ACCEPTED`，调用方以为没消化，反复回放同一条 |

修法：**把排空拆成独立入口 `poll_output()`**。生成器不提供它，
所以"我没有待办"（标志都不置）成为可表达的状态——合并形态根本表达不了。
另外：**有 uplink 的会话不再跑生成器**（否则客户端分不清哪些是自己的回显）。

### 2.4 第一个真实后端：`vdec.mediacodec`（753 行）

`HAVE_MEDIANDK=1` 才编译，通过弱符号自注册，不引入时树照常构建。

里面每一条注释都对应一个会花掉一天的坑，重点是：

- **几何必须测量，不能假设**。MediaCodec 不给你 `width×height×1.5`；它给 stride、slice_height
  和 crop 矩形。UV 平面起点是 `stride*slice_height`，**不是** `stride*height`。
  读错位置得到绿色拖影——看起来像解码失败，其实是记账错误。所以新增 `ACCEL_KIND_FORMAT`
  帧把几何显式告知消费端，格式变化时重发。
- **4 字节起始码**：头字节必须在跳过起始码**之后**读，否则 `buf[3]==0x01`，
  SPS(7)/PPS(8) 被误认成 type 1，CSD 永不建立，解码器一帧不出且不报错。
- **configure/start 失败也必须 `stop()` 再 `delete()`**：`createDecoderByType` 成功后
  Codec2 已启动回调线程，直接 delete 会销毁该线程正在用的 mutex → SIGABRT
  → 看护重启进同一失败 → **整机硬解全死**，包括本来正常的编解码器。
- **输入缓冲耗尽 = 背压，不是错误**，且必须**每次只等一次就返回**给调用方去排空 downlink，
  否则会等待一个只有靠排空才能释放的资源（死锁）。
- 两个 vendor key 用字面串写在注释里说明原因（`low-latency` 是 API 30 符号而本包按 29 构建；
  `vendor.qti-ext-dec-picture-order.enable` 是未公开扩展）。
- drain（EOS+flush+重发 CSD）**会毁参考帧链**（后续帧全黑直到下一个 IDR），
  所以只作为显式请求暴露，绝不自动触发。

### 2.5 工程化补齐

- `accel-client` — 容器侧 demo/参考实现，示范热路径上**零路径 syscall**
- `scripts/harness.sh` — 292 行验收 harness（见 §1），含 **fd 泄漏检测**
  和**客户端被 SIGKILL 后守护进程存活**两项
- `scripts/check-backend-syntax.sh` — 用最小 stub 头对 `backend_*.c` 做 `-fsyntax-only`。
  真后端在没有 NDK 的机器上永远不会被编译，拼错能躺好几周。**已抓到一个真实符号性 bug。**

---

## 3. 已在本机验证（可信）

| 项 | 结果 |
|---|---|
| 干净重建 | 0 警告 0 错误（`-Wall -Wextra -std=c11`）|
| v2 双环往返 | `results 20, submitted 20, corrupt 0, mispaired 0` |
| **请求/应答配对** | 摘要逐条匹配 → 证明配对靠 `seq` 而非到达顺序 |
| v1 兼容 | `negotiated v1`，正确降级，**不挂起** |
| downlink-only | 生成路径正常 |
| fd 泄漏 | `7 -> 7`（8 个会话后）。此前消费者侧每会话漏一个 memfd |
| 客户端崩溃容错 | 客户端被 SIGKILL，守护进程存活 |
| 单实例 | flock 生效，第二个实例被拒 |
| 优雅退出 | socket 被 unlink，可再次启动 |
| 吞吐 | 1 MiB 载荷 4.80 GB/s；1080p 6.74 GB/s |
| 后端语法 | `backend_mediacodec.c` OK |

## 4. 未验证（**必须由完整环境补**）

| 项 | 为什么本机做不了 |
|---|---|
| **MediaCodec 真解码** | ⚠️ **原因已更正，见 §0.0**：libmediandk 其实是**可见**的，`create`/`configure`/`start` 全部 AMEDIA_OK；真正的卡点是该 proot 没挂 `/vendor`，gralloc mapper HAL 拿不到 → **第一次取 buffer** 时 `libui.so` SIGABRT。要在 mapper 可达处（Termux 原生侧）验收 |
| **真原生 vs proot 对照** | 本沙箱自带 tracer（`TracerPid≠0`）；proot **无法嵌套**（seccomp + 已有 tracer 拒绝，退出码 182 静默失败） |
| Termux 侧行为 | ⚠️ **半对，见 §0.0**：`/data/data/com.termux` 在容器内不可见，但 **`/media/termux` 就是同一个目录**（proot 显式 `--mount` 了它），Termux 前缀可见、可写 |
| dma-buf 路径 | 实测一致：`untrusted_app_25` 域下 9 个 dma_heap **写打开全被拒**（`/dev/kgsl-3d0` 反而可开） |
| 真机吞吐 | 合成后端的 memset 是带宽上界，不是真实解码链路 |

## 5. 完整环境里要做的第一件事

**接入 MediaCodec 并喂一段真实 Annex-B H.264。** 期望按序看到：

1. 第一帧视频**之前**出现一个 `ACCEL_KIND_FORMAT` 帧
2. 它的 `stride/slice_height/crop` 与消费端实际必须使用的一致
   （Qualcomm 上 `stride != width` 是**正常的**，宽对齐 128）
3. 视频帧 `kind=ACCEL_KIND_VIDEO` 且 `seq` 非 0
4. 会话结束时守护进程日志里 `submissions == results`

```sh
make HAVE_MEDIANDK=1
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec ./build/acceld -v -t
./build/accel-client        # 骨架通了，但喂的是合成载荷
```

**harness 故意不带样本码流**：合成样本会让坏解码器也通过。必须用真实文件。

---

## 6. 已知缺陷（诚实清单）

| 级别 | 项 | 说明 |
|---|---|---|
| 🔴 | **MediaCodec 后端零真机验证** | 最大的空白 |
| 🔴 | **`accel_hello` 没有 width/height 字段** | 见下方 §6.1，**这是一个会让解码出 0 帧的阻塞项** |
| 🔴 | **客户端投递的是合成载荷** | `accel-client` 还没解析 MP4/Annex-B |

### 6.1 `accel_hello` 缺 width/height —— 会导致解码出 **0 帧**

`mc_configure()` 目前**硬编码 1920x1080**，因为没有别的地方能拿到分辨率。
这不是"暂时够用"，而是会**静默失败**：

MediaCodec 的自适应播放上限由配置时声明的尺寸决定
（本后端声明 `max(w,1920) x max(h,1088)`）。**若码流超过声明的上限，
它会解码出 0 帧，且不报任何错误。** 一个 810x1440 的竖屏片子在
`max(1920,...) x max(1088,...)` = 1920x1088 之下，**高度 1440 > 1088 → 0 帧**。
消费端只会看到"握手成功、一帧没有"。

**修法（两步，都要做）：**

1. `accel_hello` 增加 `width`/`height`（放进 v2 扩展，或新增 v3 扩展——注意保持
   "先读固定前缀、据版本再读扩展"的纪律）。
2. `accel-client --file` 必须**解析 SPS 得出真实分辨率**再写进 hello，
   **不能用文件名或默认值猜**。daemon 侧 `mc_configure()` 改用这两个值。

参考实现（原项目 `tools/test_decode.py`）在注释里明确记录了这个坑：
"declared size caps MediaCodec's adaptive-playback (max(w,1920) x max(h,1088)),
so a stream exceeding it (e.g. an 810x1440 portrait clip) silently decodes to
zero frames."
| 🟠 | 上行无背压可见性 | 环满时客户端只看到 `produce_begin` 超时 |
| 🟠 | fence 是占位 | `fence` 字段恒 0，跨设备 sync 未实现 |
| 🟠 | 无降级路径 | 池建失败 = 会话失败（原项目有 SHM→inline 降级）|
| 🟡 | 无 DMA-BUF 池 | 仅 memfd；NPU 若要物理连续内存必须先解此 |
| 🟡 | 张量描述符是占位 | `struct tva_tensor` 环本身不用 |
| 🟡 | 无 CI / 无 termux-packages recipe | 原项目都有 |
| 🟡 | 单生产者单消费者 | 多后端流水线需要改 head/tail |
| ⚪ | `--synthetic-frames` 是测试开关 | 语义是"产出 N 帧后结束会话" |

---

## 7. 与复刻源 `lfdevs/termux-va` 的对比（结论摘要）

| | termux-va | 本包 |
|---|---|---|
| 代码量 | 4,297 行 | 5,261 行 |
| 真实后端 | ✅ 5 种编解码 | ⚠️ 已写未验 |
| 后端抽象 | ❌ 单后端写死 | ✅ 5 类设备 + 兜底 |
| 环 | 8 个原子状态字，**O(N) 扫描**选槽 | **O(1)** seq 判定 |
| 唤醒 | `usleep(1000)` 轮询 | eventfd + poll |
| 方向 | 仅单向 | **双向** |
| 健康判定 | 至少 1 帧回来 | **逐帧校验 + 配对校验** |
| 版本协商 | 区间 2..3 | 区间 1..2（含短包处理）|
| 许可 | GPL-3.0（衍生自 Apache-2.0）| **MIT** |

**我们弱在深度**：stride/crop/I420 归一化/CSD/drain 这些硬件脏细节，原项目是用真实事故磨出来的，
我们**只是把它们写下来了，还没被真实事故检验**。

---

## 8. 文件地图

```
tva/
├── HANDOFF.md                    本文件
├── README.md
├── doc/USAGE.md                  619 行：构建/选项/协议 v2/后台运行/排障/红线
├── include/
│   ├── tva.h                     226 行：双环 / fd 握手 / 张量描述符
│   └── accel.h                   334 行：后端抽象 / 版本协商 / 任务契约 / 帧与几何
├── src/
│   ├── tva.c                     666 行：memfd /  seq 环 / eventfd / SCM_RIGHTS
│   ├── accel.c                   303 行：注册表 / 协商 / 合成后端
│   ├── acceld.c                 1036 行：守护进程（双环服务循环）
│   ├── backend_mediacodec.c      753 行：真实后端（未经真机验证）
│   ├── probe.c                   370 行：验收探针（含 --simulate-v1）
│   └── client.c                  233 行：容器侧参考实现
└── scripts/
    ├── harness.sh                292 行：验收 harness  ← 先跑这个
    ├── check-backend-syntax.sh   105 行：无 NDK 类型检查
    ├── termux-accel-{start,stop,watchdog}.sh
    ├── termux-accel-boot.sh      Termux:Boot
    └── termux-service/run        runit
```

## 9. 后台运行（USAGE.md §8 有逐步操作）

`termux-accel-start` / `-stop` / `-watchdog`、termux-services(runit)、Termux:Boot。
**推荐组合：runit（守护）+ Termux:Boot（开机）**。别同时上 watchdog 和 runit——两个守护会打架。
看护对**退出码 7（端点 inode 不一致）只告警不重启**：那是挂载问题，重启无用。

## 10. 两条红线（实测数字支撑）

1. **容器侧热路径不得有任何带路径的 syscall。** 实测：已打开 fd 上的 `write` ≈ 0.23 µs，
   而 `open`/`stat` ≈ **110 µs**——差约 **600 倍**。4K60 预算 16.7 ms/帧，
   **每帧 150 次路径调用就吃光全部预算**。所有路径在建连阶段解析一次。
2. **不要为省一次 eventfd 改成纯自旋。** eventfd 机制本身仅 ≈0.43 µs，
   跨进程唤醒 ≈25–35 µs 是**调度器**成本；自旋省不掉，只会烧 CPU。
