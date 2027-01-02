# P0-B：帧同步与资源所有权契约

> 状态：**设计稿（本轮交付）**。本文定义在引入 MediaCodec Surface/ImageReader
> 硬件帧路径（P0-C）之前必须成立的同步与生命周期契约。
> 约束：**不改变 hello/reply/handoff ABI、不改 ring `seq` 语义、本轮不置位
> `ACCEL_CAP_FENCE`**（能力位必须等 §6 验收通过后才置位）。
> 依据：仓库 main @ P0-A 验收后（见 `HANDOFF.md` §1.4 统一状态表），
> NDK r30 sysroot 实际头文件（见 §3，已逐个核对签名与 API level）。

## 1. 现状基线

| 事实 | 证据 |
|---|---|
| `ACCEL_CAP_DMABUF` 已实现：daemon 分配 AHardwareBuffer，`SCM_RIGHTS` 下发 fd，驱动把 surface 升级为 dma-buf 后备 | `check-export` 28 PASS；Chrome P0-A 实播 PASS |
| `fence` 字段恒 0（`accel_frame_hdr`/`tva_slot`），语义 = "CPU 已写完" | `include/accel.h`（`0 = CPU-complete`） |
| `tva_hw_frame_desc_t.has_fence` 已有字段但无人置位 | `include/tva.h` |
| UMM registry：monotonic `ubo_id`、per-client 引用计数、断连回收、fd 全部由 registry/调用方各自负责 close | `tests/accel_umm_test.c`（含本轮新增 lifecycle contract 组） |
| 热路径无路径型 syscall；发布顺序 = 先写数据后发布 seq | HANDOFF 红线 1/3（实测依据在 doc/TERMUX-ACCEL.md） |

## 2. 帧状态机（B1）

每个硬件帧必须按此状态机流转；转换只能由明确的提交/完成事件驱动
（事件 = ring slot 发布/回收、控制消息、fence fd signal、客户端断连）：

```text
FREE
  -> PRODUCER_OWNED        (daemon/生产者开始写入)
  -> READY_TO_CONSUME      (生产者完成事件 + [阶段2] producer fence 已附带)
  -> CONSUMER_OWNED        (import/显式引用，UMM 记 +1)
  -> RELEASE_PENDING       (消费者事件已发出，等 release fence 或同步点)
  -> FREE                  (release 完成、引用归零、fd 仍由 registry 持有或关闭)
```

每帧记录（阶段 2 起）：

- slot/帧 `seq`（请求身份，沿用现有语义，不是时间戳）；
- `ubo_id`（monotonic，永不复用 —— `g_next_id++` 仅跳过 0，因此**不需要单独的
  generation 字段**：stale handle 的防护已经由「查不到 id → -ENOENT」给出，
  `tests/accel_umm_test.c` lifecycle 组的 stale-handle 用例钉住这一行为）；
- dma-buf fd 的持有者清单（registry 必持一个 dup；每个 import 一个新 dup；谁 close 谁负责）；
- producer 完成同步对象（阶段 2：fence fd；阶段 1：`seq` 配对）；
- consumer release 同步对象（阶段 2：fence fd；阶段 1：`vaSyncSurface`/slot 回收）；
- 当前 owner（PRODUCER/CONSUMER/FREE）与最后一次转换原因（debug 日志）。

阶段 1（本轮已实现）：UMM registry 落实了 `PRODUCER_OWNED → READY` 门控 ——
`accel_umm_publish()`（可携带 producer fence fd）、`import` 在 READY 前拒绝
（-EAGAIN）、`accel_umm_take_fence()` 一次性移出 fence fd、
`accel_umm_state()` 读取状态；`tests/accel_umm_test.c` 的 `test_state_machine()`
钉住全部门控。阶段 2（P0-C）把 READY/RELEASE_PENDING 显式化到每槽描述符，
`seq` 语义不动。

## 3. Fence 可用性（B2，已核对本机 NDK r30 sysroot）

以下签名**逐个从
`android-ndk-r30/toolchains/llvm/prebuilt/linux-arm64/sysroot/usr/include` 读出**，
不是凭 API 名称推断：

| API | 头文件 | API level | 语义 | 对本项目的意义 |
|---|---|---|---|---|
| `AHardwareBuffer_lock(buffer, usage, int32_t fence, …)` | `android/hardware_buffer.h` | 26+ | 输入 acquire fence fd（-1 = 无） | 驱动/daemon 用 CPU 读取硬件帧前等 producer fence |
| `AHardwareBuffer_unlock(buffer, int32_t *fence)` | 同上 | 26+ | **输出 release fence fd**（仅覆盖 lock/unlock 这段 CPU 访问的完成） | **不能当作 MediaCodec 输出帧的 producer fence**——那是另一条链路 |
| `AImage_getHardwareBuffer(image, &buffer)` | `media/NdkImage.h` | 26+ | 从 AImage 拿 AHB | P0-C1 的关键入口 |
| `AImageReader_acquireNextImageAsync(reader, &image, &acquireFenceFd)` | `media/NdkImageReader.h` | 26+ | **输出 acquire fence fd**：signal 时 image 内容可安全消费 | **MediaCodec producer fence 的正规来源**（比 unlock 推导直接）；acquireLatestImageAsync 同理 |
| `AImage_deleteAsync(image, int releaseFenceFd)` | `media/NdkImage.h` | 26+ | 归还 image 并挂 consumer release fence | 消费端 release fence 的正式落点 |
| `AImageReader_acquireNextImage/LatestImage` | `media/NdkImageReader.h` | 24+ | **无 fence 出参**；CPU 读路径（`AImage_getPlaneData`）由框架内部同步 | 不能假设能拿到 producer fence fd |
| `sync_merge(name, fd1, fd2)` | `android/sync.h` | 26+ | 合并两个 sync file | 多消费者 fence 归并 |
| `AMediaCodec`（ByteBuffer 或 Surface 模式） | `media/NdkMediaCodec.h` | — | **没有任何 fence 接口** | ByteBuffer 路径 `fence=0` 是准确的，不是偷懒 |
| `DMA_BUF_IOCTL_SYNC`(START/END, READ/WRITE) | `linux/dma-buf.h` | 内核 uapi | mmap 访问 dma-buf 的起止标记 | 现有 mmap 写入路径应加（当前缺，见 §5） |
| `linux/sync_file.h` | 内核 uapi | — | sync file info ioctl | 调试用；等待统一用 `poll()` |

设备为 Android 14（API 34），上表 API 26+ 全部可用。

**架构决定（P0-B2 起）**：producer **acquire fence**（内容何时可读，来自
`acquireNextImageAsync` 的出参）与 consumer **release fence**（何时可复用，
消费方 GPU 队列产出、经 `AImage_deleteAsync` 递交）是**两个独立的同步对象**，
registry 分别承载：acquire fence 按消费者 dup 分发（`accel_umm_acquire_fence`，
registry 保留原件），release fence 逐个暂存（`accel_umm_release_fence`）并在
全部就绪前把对象留在 `RELEASE_PENDING`（`accel_umm_recycle` 是唯一回 FREE 的
路径）。单 `fence_fd` 字段的方案不足以覆盖多消费者/异步释放。

**结论**：
- 阶段 1（ByteBuffer）：`fence=0` 的语义就是契约 —— daemon 在 memcpy 完成后才发布
  slot，消费者 `vaSyncSurface` 返回时 CPU 写入可见。没有 fence fd 是**正确的**。
- 阶段 2（ImageReader/Surface）：producer 侧的可靠来源是 `AHardwareBuffer_unlock`
  的出参 fence 与框架内同步（CPU 读）；consumer release fence 走
  `AImage_deleteAsync(releaseFenceFd)`。两条链路都有 NDK 落点，但必须先在
  P0-C1 独立原型里实测（部分设备 unlock 可能返回 -1）。
- fence fd 传输沿用 `SCM_RIGHTS`；`tva_hw_frame_desc_t.has_fence=1` 表示
  同一控制消息携带一个 sync fd。`fence` 数值字段继续只做诊断显示，
  **跨进程永远传 fd，不传数字**。

## 4. fd 所有权契约（B2/B4）

| 对象 | 创建 | 持有 | 传递 | 关闭 |
|---|---|---|---|---|
| AHB / dma-buf | daemon（原生侧） | registry 必持 1 dup | `SCM_RIGHTS` | 最后一个引用归零时 registry close |
| import 得到的 dup | registry `F_DUPFD_CLOEXEC` | 调用方 | — | **调用方 close**（测试钉住：调用方漏 close = 泄漏，registry 无法代管） |
| ring memfd / eventfd | daemon | 双方 mmap/持有 | 握手 | 断连时 daemon 回收 |
| fence fd（阶段 2） | 生产者/消费者内核对象 | 接收方 | `SCM_RIGHTS` | 读完/合并后接收方 close |

**SCM_RIGHTS 多 fd 陷阱（实测）**：`AHardwareBuffer_sendHandleToUnixSocket()` 在本机
一次送出 **2 个 dma-buf fd**（`cmsg_len=24 = CMSG_LEN(0)+2*sizeof(int)`），不是 1 个。
接收方必须用足够大的 `msg_control`、遍历 `CMSG_FIRSTHDR/NXTHDR`（或按
`cmsg_len-CMSG_LEN(0)` 取全部 fd），取所需的一个、**关闭其余**，否则每帧/每块 buffer
漏 fd。`src/accel_dmabuf.c` 的旧实现只 `CMSG_SPACE(sizeof(int))` 取第 1 个 fd，daemon
每分配一块 surface 漏 1 个 fd（已修，`tools/dmabuf_leak_probe.c` 回归）。

验收（已由 `tests/accel_umm_test.c` lifecycle 组覆盖）：任何 churn/断连序列后
fd 数回落基线、`live_objects==0`、无 double-close、无 use-after-free。

## 5. 现有 CPU 路径的不变量（B3）

1. daemon 完成 memfd 写入后才发布 ring slot（`seq = p+1` 发布）。
2. 驱动完成 dma-buf mmap 写入后才标记 surface ready（`stored frame` 事件驱动）。
3. `vaSyncSurface` 返回 ⇒ CPU 写入对该 surface 可见（`check-export` 逐字节回读验证）。
4. 导出的 fd 是 `F_DUPFD_CLOEXEC` 的独立 dup；驱动不 transfer ownership，
   surface 后续是否再写入由 VA 语义（客户端把它重新作为 target 提交）决定 ——
   Chrome 为每帧分配新 surface、导出后保活到帧释放，实测（P0-A soak）无竞争。
5. **已知边界（不是已验证的一致性）**：mmap 写入两侧未包
   `DMA_BUF_IOCTL_SYNC`（START/END）。上面 1–3 的不变量只在「同进程 CPU 写、
   同进程 CPU 读」的现有路径成立；**跨设备 cache 一致性（GPU 直接消费该
   dma-buf）尚未验证**，接硬件 producer（P0-C3）前必须补 START/END 并真机
   验证，不能把「同进程 mmap 能读到」等同于跨设备一致。

## 6. 能力位门槛（B2）

| 能力位 | 置位条件 |
|---|---|
| `ACCEL_CAP_DMABUF` | ✅ 已置位（分配/传递/回收均实测） |
| `ACCEL_CAP_FENCE` | **不置位**，直到：P0-C1 原型能拿到 producer fence 与 consumer release fence、fence fd 经 `SCM_RIGHTS` 传输、`poll()` 等待/超时/无效 fd/merge 全部有测试 |
| `MULTI_SLOT`（新，建议） | 多帧 in-flight + 乱序完成 + 乱序回收验证后 |

## 7. B4 测试矩阵 → 现状

| 路线图要求 | 现状 |
|---|---|
| 正常提交/完成/释放 | ✅ UMM lifecycle（本轮）+ `check-export` |
| producer 延迟 / consumer 延迟 | ✅ 现有 smoke/ffmpeg 全帧同步即覆盖（seq 配对） |
| 乱序完成 | ✅ ring seq 配对（B 帧重排实测）；UMM 乱序 release 用例（本轮） |
| client 断连 / daemon 退出回收 | ✅ UMM `client_disconnect_cleanup` + churn |
| 重复 release | ✅ UMM lifecycle（本轮） |
| stale generation/handle | ✅ UMM stale-handle 用例（monotonic id） |
| fence fd 无效 / 等待超时 | ❌ 待 P0-C1 有真实 fence 后补 |
| in-flight 时销毁资源 | ✅ UMM disconnect-during-in-flight（本轮） |
| fd 数量不增长 | ✅ fd-hygiene 断言（本轮，基线对比） |


## 8. ImageReader 输出模式（P0-C2 后半）实测记录

受控开关 `TVA_MC_OUTPUT=image-reader` 让 `backend_mediacodec.c` 的 codec 输出
走 ImageReader window 而不是 ByteBuffer。默认（未设 env）路径完全不变，reader
创建/configure 失败会回退 ByteBuffer。以下是真机（SM8635）踩到的坑，后续接
C3（VA surface / UMM 零拷贝）时同样适用：

1. **必须保持线性输出**：`vendor.qti-vdec-ubwc=0` +
   `KEY_COLOR_FORMAT=19` + `AImageReader_newWithUsage(CPU_READ_OFTEN|GPU_SAMPLED_IMAGE)`。
   缺任一项得到 UBWC（AHB 格式 0x7F000789），`AImage_getPlaneData` 是压缩字节。
2. **ImageReader 的 maxImages 很小（本机 4）**：一次 `poll_output` 里把
   dequeue 到的多个 output buffer 连续 `releaseOutputBuffer(oi, /*render=*/1)`
   会超过队列容量，ImageReader **静默丢帧**（观测到缺 seq 1,2,6,7,11，随后
   vaSyncSurface 超时）。正确做法是严格单进单出：一次 release 一个、立刻
   `AImageReader_acquireNextImageAsync` 取走。
3. **`AImageReader_getWindow()` 返回的 ANativeWindow 归 reader 所有**，NDK 文档
   明确禁止 `ANativeWindow_release()`；对它调用会 double-release RefBase，
   daemon 在 `mc_context_destroy` 里 SIGSEGV（实测 `RefBase::decStrong` 栈）。
   只调 `AImageReader_delete()`。
4. **色度布局不固定**：H.264/HEVC/VP9 给 NV12 半平面（pixelStride=2，AHB 格式
   0x7fa30c04），VP8 给平面 YV12（`0x32315659`，pixelStride=1，plane1=U、
   plane2=V，半宽 rowStride）。按 NV12 读平面数据会越界 SIGSEGV。驱动侧
   统一用 NV12，平面格式需按行交织后再写。
5. **AImage 报告的平面长度是可见范围**：Y 是 `stride*h`（不含 slice 填充行），
   NV12 UV 是 `stride*(h/2-1)+w`（比最后一整行少 1 字节）。真实分配更大
   （`uv_off = stride*slice_height`，720p 实测 942080 = 1280*736；slice=736
   是高度按 32 对齐），按行 stride 拷贝整行即可，不要用报告长度截断。
6. 序列化 geometry 统一取 `slice_height = h`（可见高度）、`crop = w-1/h-1`，
   驱动 `surf_store_frame` 用 `uv_off = stride*slice_height` 取 UV，无需改协议。
7. `AImage_getTimestamp` 出参是 ns；后端 queueInputBuffer 的 PTS 是
   `seq*1000 us`，所以 `seq = ts_ns / 1_000_000`（实测 seq 与提交配对一致）。
