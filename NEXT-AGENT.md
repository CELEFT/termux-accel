# 任务书：termux-accel 剩余工作

> 给下一位 agent 的完整指令。**你在一台比我更完整的机器上**（有 NDK / 有 Termux / 有 root 或可改 SELinux / 能跑 proot）。
> 我这边是 Android 沙箱内的 proot rootfs：**看不到 `/system`、装不了 NDK、proot 无法嵌套**，所以下面标"未验证"的东西我**没跑过**。

---

## §0 你接手的是什么

`termux-accel`：让 proot 容器里的标准应用零修改使用 Android 的硬件编解码/NPU/GPU。
Termux 侧一个 C 守护进程 + 共享内存 IPC，容器侧只做 `mmap` + 原子操作 + `read/write eventfd`，
**不开设备、不 ioctl**。

当前状态，请原样采信：

| 层 | 状态 |
|---|---|
| IPC（双环、fd 一次性握手、eventfd） | ✅ 已验证 |
| 守护进程（单实例、优雅退出、端点自检、降级） | ✅ 已验证 |
| 探针 / 客户端 / 生命周期脚本 / 验收 harness | ✅ 已验证 |
| `vdec.mediacodec` 真实后端（753 行） | ⚠️ **已写完，零真机验证** |
| VENC / NPU / GPU 后端 | ❌ 不存在 |
| dma-buf | ❌ 未解（我这边 SELinux 全拒） |

本机 harness 结果（2026-09-30 实测）：**26 PASS / 0 FAIL / 3 SKIP**。
3 个 SKIP 分别是：宿主构建里没有 MediaCodec 后端（宿主编不了，属正常）、
`real decode`（缺 `--file`，且本 proot 缺 mapper）、`bench`（本树没有 `build/bench`）。

**第一步，别改任何代码，先跑这个：**

```sh
cd tva && bash scripts/harness.sh -v
```

它会**自己探清楚这台机器的能力边界**（能不能交叉构建、Android 二进制能不能跑、
能不能真的解码），而不是像上一版那样假定。**先读 §0.5**：上一版在那里写错了一个
会浪费你一天的结论。

---

## §0.5 环境实测 —— **先读这条。上一版在这里写错了，代价是一天**

上一版这条写的是"NDK 产出 Android 二进制 → 在你的 Debian proot 里**跑不了** →
解码验收必须在 Android 侧做"。**这个推论已被实测推翻。** 2026-09-30 在
vivo V2352A / 高通 SM8635 / Android 14（内核 6.1.57-android14）上的 TMOE Debian proot 里实测：

| 上一版的断言 | 实测 |
|---|---|
| "Android 二进制在 glibc rootfs 里跑不了" | ❌ **错**。NDK 编的 hello-world 直接执行成功；`build-ndk/acceld --list-backends` 也正常跑出 `vdec.mediacodec` |
| "`/system/lib64/libmediandk.so` 在 proot 里不可见" | ❌ **错**。可见，241,736 B，导出 309 个符号 |
| "harness 的 `real decode` 只能 SKIP" | ⚠️ **半对**。真正的原因不是"跑不了"，而是下面 ② |

**能不能跑由内核和挂载命名空间决定，与 rootfs 的 libc 无关**：Android 内核会 exec
`/system/bin/linker64`，bionic 接管；普通 x86 Linux 内核永远不行。所以**别假设，去探**
（`scripts/harness.sh` 现在会替你探，并直接打印你在哪台机器上）。

### 真正卡住解码的是这两件事，都不是 libc

**① 没有 `/linkerconfig/ld.config.txt` → 必须给 `LD_LIBRARY_PATH`**

bionic 找不到平台生成的 linker 配置时，会退回到一个退化的默认命名空间，只搜
`/system/lib64`。而 `libmedia.so` 依赖的 `libandroidicu.so` **不在** `/system/lib64`，
只在 `/apex/com.android.i18n/lib64/`。所以任何碰 libmediandk 的东西都要：

```sh
export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
```

（试过自己写 `/linkerconfig/ld.config.txt`：现代格式和 `namespace.default.*` 旧格式
都没能让 `search.paths` 生效。这是实测结论，不是没试。）

**② proot 没挂 `/vendor` → MediaCodec 能 create/configure/start，但一取 buffer 就 SIGABRT**

实测边界（`tools/mcprobe.c` 就是为量这条造的，`create/configure/start` 全部返回 0）：

```
create            AMEDIA_OK    真高通解码器都在: c2.qti.avc.decoder / c2.android.avc.decoder
configure         AMEDIA_OK    (640x360)
start             AMEDIA_OK
第一次取 buffer   SIGABRT      libui.so: "gralloc-mapper is missing"
```

根因在 proot 的启动参数里（从 `/proc/<proot pid>/cmdline` 读到的原文）：

```
--mount=/system --mount=/apex        # ← 只有这两个，没有 --mount=/vendor
```

gralloc mapper HAL 在 `/vendor/lib64/hw`；而 `/apex/com.android.graphics.allocator`
在这台设备上直接 ENOENT（是真的不存在，不是权限被拒）。mapper 拿不到 →
`libui.so` 里 `LOG_ALWAYS_FATAL` → 整个进程 abort。

**所以在当前 proot 里，P0.3 的解码验收做不了。** 两条出路：

1. **（推荐）在 Termux 原生侧跑 daemon。** 这本来就是设计意图（"Termux 侧一个 C 守护进程"）。
   本机确实有原生 Termux bash（`/data/data/com.termux/files/usr/bin/bash`，挂在 `/dev/pts/0`），
   而容器里通过 `/media/termux` 就能看到整个 Termux 前缀 —— 产物直接放过去即可。
2. 给 proot 加 `--mount=/vendor`（改 TMOE 启动参数后重进容器）。**未验证。**

### 这台机器上能做什么、不能做什么（全部实测）

| 能做 | 不能做 |
|---|---|
| `build-ndk.sh` 交叉构建（API 36，通过） | 在 proot 内完成真实解码（缺 mapper） |
| `gen-test-streams.sh` 生成 6 个真实码流 | 在 proot 内嵌套 proot |
| `tools/mcprobe.c` 量出"卡在哪一层" | 访问 `/vendor`、`/data` |
| 访问 `/system`、`/apex`、`/media/termux`、463 个 binder 服务 | 读设备 codec XML（`/system/etc` 不可见） |
| 宿主 harness 26 PASS / 0 FAIL | dma-buf（`dma_heap/*` 写打开全被拒，SELinux `untrusted_app_25`） |
| **容器侧 VA-API 驱动**：`vainfo` 报 11 个入口点（7 解码 + 4 编码）；解码 98/98、编码 7/7 与 daemon 精确配对 | 硬件解码/编码产出真实数据（需 Termux 侧，缺 mapper） |

正确的动作顺序：

```sh
# ① 探清能力边界（新: 会直接告诉你能不能解码, 而不是假定）
bash scripts/harness.sh -v

# ② 交叉构建 + 生成真实码流（都在本机做，实测都通过）
bash scripts/build-ndk.sh          # 自动找 NDK（认 ANDROID_NDK_HOME / NDK_ROOT / ~/android-ndk*）
bash scripts/gen-test-streams.sh   # 产出 testdata/ 6 个真实码流

# ③ 解码验收必须在 mapper 可达的地方做 —— Termux 原生侧，不是这个 proot
export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec ./acceld -v -t &
./accel-client --file testdata/h264_baseline.h264 --codec h264
# 然后按 §2 P0.3 的四项逐条验收
```

> ⚠️ `gen-test-streams.sh` 里**有一个专门为你会踩的坑准备的文件**：
> `h264_portrait.h264`（810×1440）。高度 1440 > 自适应播放上限 1088
> → 若 hello 里没带真实分辨率，它**解码出 0 帧且不报任何错**。见 §2 P0.1。

---

## §1 不可协商的约束（这些都是实测数字，别用推理覆盖）

1. **容器侧热路径不得有任何带路径的 syscall。**
   实测：已打开 fd 上的 `write` ≈ **0.23 µs**；`open`/`stat` ≈ **110 µs**。**差约 600 倍。**
   4K60 预算是 16.7 ms/帧 → **每帧 150 次路径调用就吃光全部预算**。
   → 所有路径在建连阶段解析一次，之后**只用 fd 和共享内存**。

2. **不要为省一次 eventfd 改成纯自旋。**
   eventfd 机制本身 ≈ 0.43 µs；跨进程唤醒 ≈ 25–35 µs 是**调度器**成本。
   自旋省不掉它，只会烧 CPU。

3. **环的 `seq` 语义不许改。**
   `slot[i].seq` 初值 `i`；生产者发布 `seq = p+1`；消费者归还 `seq = p+N`。
   改错会静默丢帧或覆写，而且不报错。

4. **`seq` 是请求身份，不是时间戳。**
   一次提交和它的结果用同一个 `seq`。解码器重排序、NPU 乱序完成，
   **靠到达顺序配对迟早出错**，且只在画面出来后才看得见。

5. **版本协商必须真做。**
   先读**固定前缀**、据版本再读扩展。无条件读最新最大结构体 = 老客户端挂起，
   表现为"连接建立了但毫无反应"。

6. **慢消费者永远不能被覆写。** 这是 `seq` 环的立身之本，优化时不许破坏。

---

## §2 任务顺序

### P0 —— 让真实解码跑通（**先做这个，其余全部阻塞在它后面**）

**P0.1 声明真实分辨率（阻塞项）—— ✅ 已修，见 `accel.h` 的 `ACCEL_KIND_DECCFG`**

原方案是给 `accel_hello` 加 `width`/`height`。实际做法更好：加一个**后端专属的上行单元**
`ACCEL_KIND_DECCFG`（`struct accel_dec_cfg`），因为 hello 在建连时就发完了，而客户端要到
`vaCreateContext` 才知道真实分辨率（那是 SPS 解析之后）。好处是**不需要协议版本升级**，
而且改分辨率可以直接再发一条（后端会重建 codec —— 上限是在 `configure()` 时定死的，
`configure` 两次不是一个选项）。

实测：驱动打印 `declared to daemon: codec=0 1280x720 profile=7`，daemon 侧提交数从
97 变成 **98**（多出的正是这条）。

> 若你要给 `accel-client` 的 `--file` 也补上：让它解析 SPS 得出真实宽高，然后同样发
> 一条 `ACCEL_KIND_DECCFG` 即可，**不要**去动 hello 的结构。

**P0.2 给 `accel-client` 加 `--file <stream> [--codec h264|hevc|vp9|vp8]`**

按协议把码流切分成上行单元：
- **AVC/HEVC**：按起始码切 NALU，**每个 NALU 带起始码**作为一个提交
- **VP8/VP9**：读 IVF，每个包是一整帧（**不带起始码**）
- SPS/PPS（AVC type 7/8，HEVC type 32/33/34）会被 daemon 累积进 CSD，不产帧——正常

harness 会自动发现 `--file` 并启用真实解码检查：
```sh
TVA_TEST_STREAM=/path/clip.h264 bash scripts/harness.sh -v
```

**P0.3 真机验收 —— 四项必须全过**

| # | 检查 | 不过说明什么 |
|---|---|---|
| 1 | 第一帧视频**之前**出现 `ACCEL_KIND_FORMAT` 帧 | 消费端无法定位 UV 平面 |
| 2 | `stride/slice_height/crop` 与消费端实际使用的一致 | **Qualcomm 上 `stride != width` 是正常的**（宽对齐 128）——这是最容易误判成 bug 的地方 |
| 3 | 视频帧 `kind=ACCEL_KIND_VIDEO` 且 `seq != 0` | 配对信息丢了 |
| 4 | 会话结束日志里 `submissions == results` | 丢帧，且画面上看不出来 |

**P0.4 后端里这六处硬件脏细节，逐条对着真实行为核对**
（我都写进代码注释了，但**每条都是原项目用真实事故换来的，我没被事故检验过**）：

- UV 平面起点是 `stride × slice_height`，**不是** `stride × height`
- 4 字节起始码：头字节必须在**跳过起始码之后**读，否则 SPS/PPS 被误认成 type 1，CSD 永不建立
- **configure/start 失败也必须 `stop()` 再 `delete()`**：否则销毁 Codec2 回调线程正在用的 mutex → SIGABRT → 看护重启进同一失败 → **整机硬解全死**
- **输入缓冲耗尽 = 背压**，且必须**每次只等一次就返回**让调用方去排空 downlink（否则死锁）
- drain（EOS+flush+重发 CSD）**会毁参考帧链**（后续帧全黑到下一个 IDR）→ 只做显式请求，绝不自动触发
- I420 → NV12 归一化：MediaCodec 平面输出的色度 stride 是**半宽**，NV12 的 UV 是**全宽**，要重新跨步

### P0.6 VA-API **编码** —— ✅ 已实现（协议级已验证，真实码流未验证）

- daemon 侧 `src/backend_mediacodec_enc.c`（432 行）= `venc.mediacodec`，弱符号注册，
  与解码后端共存于同一 daemon；`--list-backends` 实测报
  `venc.mediacodec device=VENC needs_input=1`。
- 驱动侧 `VAEntrypointEncSlice`：H.264 Baseline/Main/High + HEVC Main。
  `vainfo` 报 11 个入口点。参数结构体**按 profile 分开解析**（H.264 的宽高是宏块数、
  HEVC 是像素数，混用会让编码器按 1/16 分辨率工作而它照样接受）。
- 验收工具 `vaapi/tva_va_enc_smoke.c`：流水式提交后再收集，实测
  `submitted 10/10`、daemon `11 results / 11 submissions`。

**仍未验证**：真实码流。原因同 P0.3 —— 编码器在 `configure()` 阶段就
`gralloc-mapper is missing`（实测 `createEncoderByType` 之后即 SIGABRT），
必须去 Termux 侧。验收命令：

```sh
# Termux 侧
export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
TERMUX_ACCEL_VENC_BACKEND=venc.mediacodec ./build-ndk/acceld -v &
# 容器侧
DISPLAY=:0 LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva \
  vaapi/tva_va_enc_smoke 10 1280 720
```

### P1 —— 补上我拿不到的数据与通路

**P1.1 原生 vs proot 对照**
我这边**做不到**：沙箱自带 tracer，且 proot 无法嵌套（seccomp 拒绝，退出码 182 静默失败）。
请在真 Termux + `proot-distro --shared-tmp` 上，**内外各跑一遍**，给出真实差值。

**P1.2 dma-buf（NPU 需要物理连续内存，这是前置）**
我实测：`untrusted_app` 域下 **所有 dma_heap 写打开被拒**（`/dev/dma_heap/system` 允许只读，
其余连 `stat` 都 `EACCES`）。请验证我推荐的那条路：

> **由 Termux 侧代分配 dma-buf，再经 `SCM_RIGHTS` 下发给容器。**
> 唯一不违反"非 root"前提的路，且符合"驱动操作全部下沉 Termux 侧"。

**P1.3 fence 真正实现**（现在 `fence` 恒 0，是占位）
跨设备交接必须显式 cache sync。缺 sync 的表现是花屏/错值 —— **正确性优先于性能**。

### P2 —— 其余后端

- VENC（MediaCodec 编码）
- NPU：**优先寄生 onnxruntime 的 QNN EP**，不要自己发明 API
- GPU：Vulkan compute / OpenCL
- **每个后端都必须同时注册一个软件兜底**（`TERMUX_ACCEL_<DEV>_BACKEND`）

### P3 —— 性能（**先测再优化**）

批量归还（把每帧同步摊薄为每批）→ 2MB 大页对齐 → 多生产者支持。
**没有 P1.1 的真实数字之前，不要讨论零拷贝优先级。**

---

## §3 验收标准

1. `bash scripts/harness.sh -v` → **0 FAIL**，且 `real decode` 不再 SKIP
2. `TVA_TEST_STREAM=<真实码流> bash scripts/harness.sh -v` → `real decode` PASS
3. 构建保持 **0 警告**（`-Wall -Wextra -std=c11`）
4. `make syntax-backends` 保持干净
5. 新增能力必须**同时新增 harness 检查**（不能只加代码）

---

## §4 交接纪律（很重要，请照做）

1. **不许编造数字。** 没测过就写"未测"。我这份文档里凡是标"已验证"的都能复现；
   标"未验证"的就是没跑过。
2. **不许把"编译通过"当"功能可用"。** 我专门写了 `scripts/check-backend-syntax.sh`
   用 stub 头做类型检查，它能抓拼写错，**抓不到任何真实行为**。
3. **不许用合成样本证明解码器正常。** 合成数据在坏解码器上也会通过 ——
   所以 harness 故意不带样本码流。
4. **遇到与本文件冲突的事实，以实测为准，并在报告里明确指出我哪里错了。**
   我这份文档是推理+有限实测的产物，不是真理。
5. **改动热路径前先测。** 两个数字（0.23 µs / 110 µs）是这条纪律的依据。

---

## §5 报告格式

完成后请回一份含以下内容的报告：

```
1. 环境        ：芯片/内核、SELinux 域、Termux 与 proot 版本、NDK 版本
2. harness     ：完整输出（PASS/FAIL/SKIP 计数）
3. P0 四项验收 ：逐条 PASS/FAIL + 证据（日志行 / 帧统计）
4. 几何实测值  ：stride / slice_height / crop / color_format，每种编解码各一组
5. 实际改动     ：文件 + 行数 + 为什么
6. 我文档里写错的地方（如有，请直接指出，附证据）
7. 仍未完成项 + 阻塞原因
```

---

## §6 文件地图

```
tva/
├── HANDOFF.md                 交接说明（**§0.0 是勘误，先读**）
├── NEXT-AGENT.md              本文件
├── doc/USAGE.md               构建 / 协议 v2 逐字段 / 后台运行 / 排障
├── include/tva.h              双环 / fd 握手 / 张量描述符
├── include/accel.h            后端抽象 / 版本协商 / 任务契约 / 帧与几何
├── src/tva.c                  memfd / seq 环 / eventfd / SCM_RIGHTS
├── src/accel.c                注册表 / 协商 / 合成后端
├── src/acceld.c               守护进程（双环服务循环）
├── src/backend_mediacodec.c   真实后端 ← 你的主战场
├── src/probe.c                验收探针（含 --simulate-v1）
├── src/client.c               容器侧参考实现 ← 加 --file
├── tools/mcprobe.c            环境探针: 量"解码卡在哪一层"（见 §0.5）
├── vaapi/                     容器侧 VA-API 驱动（宿主编译器，非 NDK）
│   ├── tva_va.c               驱动主体: profile/config/context/surface/buffer + 解码
│   ├── tva_link.c             到 daemon 的传输（唯一碰路径的文件）
│   ├── tva_va_stubs.c         **生成物**: libva 要求 vtable 无 NULL 项
│   ├── gen-vtable-stubs.py    生成器（libva 升级后重跑）
│   ├── tva_va_smoke.c         验收工具: 按 ffmpeg 的顺序跑一次解码
│   └── Makefile               make / check / smoke / install
├── doc/VAAPI.md               VA-API 桥: 为什么独立、/dev/dri 为何不可用、怎么验收
├── testdata/                  gen-test-streams.sh 产出的 6 个真实码流（生成物，不入库）
└── scripts/
    ├── harness.sh             验收 harness ← 先跑这个
    ├── build-ndk.sh           NDK 交叉构建（自己找 NDK，自己校验产物是不是真 Android 二进制）
    ├── gen-test-streams.sh    用 ffmpeg 生成真实码流
    └── check-backend-syntax.sh  真 NDK 优先的类型检查（无 NDK 才退回 stub）
```

---

## §7 三条最容易踩的

1. **`stride != width` 不是 bug。** Qualcomm 宽对齐 128、高对齐 32。
   1080p 落在 1920x1088 缓冲里，`crop_bottom=1079`，多出的 8 行是对齐填充。
2. **`configure` 失败不 `stop()` 就 `delete()` 会拖垮整机**（不只是这个会话）。
3. **短包（v1 客户端）必须能处理**：先读 32 字节前缀，据 `version` 再决定多读多少。
   探针的 `--simulate-v1` 专门复现这条。
