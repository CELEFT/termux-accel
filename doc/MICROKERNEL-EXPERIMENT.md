# 微内核实验性功能：UMM / UBO 注册表与客户端生命周期

> 状态：**实验性脚手架（Phase 1 起步）**。2026-12-30 加入。
> 对应设计：`acceld` 用户态微内核架构 —— 统一内存管理器（UMM）、
> 跨后端零拷贝句柄（UBO）与客户端断连回收。
> **不改变现有 memfd 环协议与 vdec/venc 行为**；没有注册 `mk` 后端的
> 二进制与改动前完全一致。

## 1. 已实现

| 部分 | 位置 | 说明 |
|---|---|---|
| 硬件帧描述符（64 字节） | `include/tva.h` | `tva_mem_type_t`（MEMFD/DMABUF）、`tva_hw_frame_desc_t`（ubo_id、fourcc、modifier、stride/offset、has_fence），带 `_Static_assert(sizeof == 64)` |
| UBO 消息种类 | `include/accel.h` | `ACCEL_KIND_UBO_NEW/REF/REL` 与 `struct accel_ubo_msg`（预留，尚无后端消费） |
| 后端微内核钩子 | `include/accel.h` | `accel_mk_ops_t`（`export_ubo` / `import_ubo` / `cleanup_client`）、`accel_backend_ops_t.mk` 字段、`accel_mk_register/export/import/cleanup` 调度 |
| UMM 注册表 | `src/accel_umm.c` | 全局 UBO 表（最多 256 个对象 / 1024 条客户端引用记录）：注册时 `dup` fd、按 `(client_id, ubo_id)` 聚合引用计数、导入返回新的 fd dup、最后一个引用消失时 `close` fd |
| 客户端断连回收 | `src/acceld.c` | 会话结束（正常退出、对端关闭、拒绝路径）调用 `accel_umm_client_cleanup(s->id)`；有引用被回收时打印 `umm released N UBO reference(s) on disconnect`；并调用所注册 backend 的 `cleanup_client` |
| 诊断开关 | `src/acceld.c` | `acceld --umm-stats` 打印 live/created/released/refs/fd_dups/cleanup_dropped |
| 单元测试 | `tests/accel_umm_test.c` | `make test-umm`，已并入 `make check`；覆盖创建/查找/导入/retain/release、fd dup 计数与关闭、多客户端引用、断连清理、非法参数、表耗尽、mk 钩子调度 |

## 2. 语义约定（避免踩坑）

- `accel_umm_register(client_id, desc, dmabuf_fd, &id)`：**不接管**调用方的 fd；
  内部用 `F_DUPFD_CLOEXEC` 复制一份。`dmabuf_fd == -1` 表示只有元数据。
  新对象初始引用计数 1，归 `client_id` 所有。
- `accel_umm_import(client_id, id, &desc, &fd)`：为客户端增加一个引用，
  返回完整描述符（`ubo_id` 已填）和 fd 的新 dup；调用方负责 `close(*fd)`。
- `accel_umm_cleanup_client(client_id)`：删除该客户端持有的全部引用记录并递减对象计数；
  返回回收的引用数。同一客户端第二次调用是 no-op（返回 0）。
- 对象 id 从 1 单调递增，不重用；0 保留为"无"。
- 线程安全（单把 `pthread_mutex_t`）；同一对象可以被多个客户端/后端同时持有，
  最后一个 `release`/`cleanup` 才真正关闭 fd。

## 3. 尚未实现（下一阶段）

1. **fd 的线上传输**：`tva` 环本身不能携带 fd（`SCM_RIGHTS` 只在握手时传一次）。
   需要设计 per-session 侧通道或扩展握手；`accel_ubo_msg` 目前只是占位。
2. **VDEC → AImageReader → AHardwareBuffer → UBO**：需要把 `backend_mediacodec.c`
   的输出从 ByteBuffer 改为 Surface/ImageReader；受 gralloc-mapper 限制，必须在
   Termux 原生侧验证。
3. **fence**：`has_fence` 目前只是描述符字段，尚无 sync_file 实现。
4. **并发配额 / QoS**、VideoPipe 渲染前端、vkbridge 转发（设计文档 Phase 2/3）。

## 4. 验证

```sh
make test-umm          # 纯 POSIX 单元测试，无需设备
make check             # 包含 test-umm + 后端语法检查
./build/acceld --umm-stats
# umm: live=0 created=0 released=0 refs=0 fd_dups=0 cleanup_dropped=0

ANDROID_NDK_HOME=~/android-ndk-r30 bash scripts/build-ndk.sh  # NDK 交叉编译通过
```
