# termux-accel 使用方法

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

# 构建（产出 build/acceld 与 build/accel-probe）
make

# 冒烟检查：打印端点、后端注册表、探针用法
make check
```

安装到 Termux 的 `$PREFIX/bin`（同时装上三个生命周期脚本）：

```sh
make install
# 等价于
#   install -m700 build/acceld       $PREFIX/bin/acceld
#   install -m700 build/accel-probe  $PREFIX/bin/accel-probe
#   install -m700 scripts/termux-accel-{start,stop,watchdog}.sh $PREFIX/bin/
```

自定义前缀（例如交叉编译后拷到别处）：

```sh
make install PREFIX=/data/data/com.termux/files/usr
```

---

## 4. 快速开始

```sh
# 1) 启动（会自动 etcd 复用、清残留、等就绪、跑一次真探针）
termux-accel-start

# 2) 确认健康（退出码 0 = 真的解码出了帧，不只是"端口通"）
accel-probe
echo $?

# 3) 进入容器后访问
proot-distro login debian --shared-tmp
# 容器内路径与 Termux 侧同一个目录：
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

# 管理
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
