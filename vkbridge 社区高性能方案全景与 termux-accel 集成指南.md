# `vkbridge` 社区高性能方案全景与 `termux-accel` 集成指南

在 Android / Termux / proot / chroot 环境下，高通骁龙（Adreno）有开源的 **Turnip (KGSL)**，但**联发科天玑（Mali / Immortalis）**、**华为麒麟（Maleoon）**、**三星（Xclipse）**等非 Adreno 芯片长期面临两大难题：
1. Android 原生 Vulkan 驱动基于 **Bionic libc** 链接并依赖 Android HIDL/AIDL HAL，无法直接在 proot/chroot 的 **glibc** 环境中 `dlopen` 加载；
2. 传统的 VirGL / Venus 网络流式转发序列化开销巨大，高负载游戏（DXVK / VKD3D）帧率暴跌且极易出现画面撕裂与崩溃。

为此，开源社区在 2026 年发展出了高性能的 **`vkbridge`（跨边界 Vulkan 零拷贝桥接）** 方案。

---

## 一、 社区三大高效方案全景对比

在决定为 `termux-accel` 集成前，建议直接对标以下三个最成熟的开源实现，按你的目标定位（免 Root / Root / 原生 Termux）选型：

| 方案 / 项目代表 | 核心技术路线 | Root 需求 | 性能与稳定性评级 | 适用场景与特点 |
| :--- | :--- | :--- | :--- | :--- |
| **1. `ASEbrahim/MaliBridge` & `Droid-Deck/DroidDeck` (`vkbridge`)** | **C/S 进程隔离 + `AHardwareBuffer` / `dma-buf` 零拷贝 + 共享内存环形队列** | **免 Root** (支持 proot/chroot/FEX/Box64) | ⭐⭐⭐⭐⭐ (2026 社区标杆) | 专为 Mali-G715/G720/G925/G1-Ultra 等非 Adreno 芯片设计。通过独立 Bionic 守护进程加载系统 `/system/lib64/libvulkan.so`，支持运行 Steam 与 DXVK，且**支持驱动崩溃自动隔离重启**。 |
| **2. `kde-yyds/android-vulkan-bridge`** | **Bionic/glibc 命名空间桥接 + `dma-buf` WSI 转发** | **需要 Root** | ⭐⭐⭐⭐ | 架构极简轻量，直接挂载 Android 宿主机命名空间并桥接 Vulkan 内存对象与 X11/Wayland WSI，适合已 Root 设备的轻量级桌面和多媒体应用。 |
| **3. `mesa-vulkan-icd-wrapper` (Termux 官方包方案)** | **进程内直接封装 Android `/system/lib64/libvulkan.so` + WSI 翻译** | **免 Root** (仅限原生 Termux) | ⭐⭐⭐ (仅限 Bionic 环境) | 无需跨进程 IPC，延迟最低，但**只能运行在原生 Termux (Bionic) 中**，无法直接被 proot/chroot 内的 glibc 程序（如 Wine/Steam/Ubuntu 桌面）调用。 |

> **选型结论：** 对于 `termux-accel`，**`MaliBridge` / `DroidDeck` 的 `vkbridge` 架构**是最优解——它既不需要 Root，又能完美打通 **glibc 容器（proot/chroot）** 与 **Android Bionic 宿主机**。

---

## 二、 高性能 `vkbridge` 核心工作原理（为什么比 VirGL 快？）

传统的 VirGL / Venus 将每一条 Vulkan API 调用序列化为字节流通过 Socket 发送，CPU 序列化开销极高。而新一代 `vkbridge` 做了三项关键优化：

1. **控制流与数据流分离（零拷贝显存映射）：**
   * **数据流（Zero-Copy）：** 当 Guest（glibc 端）调用 `vkAllocateMemory` 分配主机可见内存（`HOST_VISIBLE`）或导出纹理时，Host（Bionic 端）在 Android 上申请一块 **`AHardwareBuffer`**，提取其底层的 Linux **`dma-buf` 文件描述符（FD）**，通过 Unix Domain Socket 的 `SCM_RIGHTS` 机制直接传递给 Guest。Guest 直接对这个 FD 执行 `mmap()`，**顶点缓冲、Uniform Buffer、贴图上传全程 0 次跨进程拷贝**。
2. **指令录制批处理（Command Buffer Batching）：**
   * `vkCmdDraw`、`vkCmdBindPipeline` 等高频录制命令**不走 Socket**！Guest 在本地共享内存环形缓冲区（Lock-free Ring Buffer）中直接批量写入紧凑二进制指令包，直到调用 `vkQueueSubmit` 时才通过 `eventfd` 唤醒 Host 一次性回放提交给硬件。
3. **WSI（窗口系统集成）本地化直出：**
   * Guest 端的 `vkQueuePresentKHR` 不再走低效的软件截图回传，而是直接将交换链（Swapchain）对应的 `dma-buf` FD 交给 **Termux:X11 (DRI3 `PresentPixmap`)** 或 **Wayland (`zwp_linux_dmabuf_v1`)** 合成器直接上屏，彻底解决撕裂问题。

---

## 三、 `vkbridge` 双端架构与核心参考实现

要在 `termux-accel` 中集成或自研一套精简版 `vkbridge`，你需要构建两个二进制产物：
1. **Guest 端（glibc）：** `libvulkan_vkbridge.so` + `vkbridge_icd.aarch64.json`（伪装成标准 Linux Vulkan ICD 驱动）。
2. **Host 端（Android Bionic）：** `vkbridge-server`（编译为 Android 原生可执行文件，运行在 Termux 宿主机）。

### 1. Guest 端 Vulkan ICD 声明文件 (`vkbridge_icd.aarch64.json`)

放置在容器内的 `/usr/share/vulkan/icd.d/vkbridge_icd.aarch64.json`：

```json
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "/usr/lib/aarch64-linux-gnu/libvulkan_vkbridge.so",
        "api_version": "1.3.275"
    }
}
```

### 2. 跨边界通信协议与 RingBuffer 定义 (`vkbridge_proto.h`)

双端共用的零拷贝共享内存与 FD 传递协议头：

```c
#pragma once
#include <stdint.h>
#include <stdatomic.h>

#define VKBRIDGE_SOCKET_PATH "/tmp/termux-accel-vkbridge.sock"
#define VKBRIDGE_RING_SIZE   (4 * 1024 * 1024) // 4MB 无锁指令环形缓冲区

// 核心指令操作码（仅高频/状态变更指令需跨进程）
typedef enum {
    VKB_OP_CREATE_INSTANCE      = 1,
    VKB_OP_ENUMERATE_PHYS_DEV   = 2,
    VKB_OP_CREATE_DEVICE        = 3,
    VKB_OP_ALLOCATE_MEMORY      = 4, // 触发 Host 分配 AHardwareBuffer 并回传 dma-buf FD
    VKB_OP_FREE_MEMORY          = 5,
    VKB_OP_CREATE_SHADER_MODULE = 6,
    VKB_OP_CREATE_PIPELINE      = 7,
    VKB_OP_QUEUE_SUBMIT         = 8, // 刷新 RingBuffer 中的批量录制命令并提交硬件
    VKB_OP_QUEUE_PRESENT        = 9, // 同步信号量并通知 X11/Wayland 合成器上屏
    VKB_OP_DEVICE_WAIT_IDLE     = 10
} vkb_opcode_t;

// 共享内存头部结构（位于 memfd 创建的共享内存中）
typedef struct {
    atomic_uint_fast64_t write_offset; // Guest 写入指针
    atomic_uint_fast64_t read_offset;  // Host 读取指针
    uint32_t capacity;
    uint32_t flags;
    uint8_t  data[];                   // 紧随其后的紧凑指令负载区
} vkb_ring_header_t;

// 控制通道请求包（走 Unix Domain Socket，可附带 SCM_RIGHTS FD）
typedef struct {
    uint32_t magic;      // 0x564B4252 ("VKBR")
    uint32_t opcode;     // vkb_opcode_t
    uint64_t handle_id;  // Guest 分配的虚拟对象句柄
    uint32_t payload_len;
    int32_t  status;     // 返回的 VkResult
} vkb_ctrl_msg_t;
```

### 3. Host 端（Android Bionic）：分配 `AHardwareBuffer` 并导出 `dma-buf` (`vkbridge_host_mem.cpp`)

在 Android 宿主机侧，利用 NDK 接口分配可被 Mali / Xclipse / Maleoon 硬件直接访问的物理连续/页表内存，并提取 `dma-buf` FD 发给 Linux 容器：

```cpp
#include <android/hardware_buffer.h>
#include <vndk/hardware_buffer.h> // 或通过 dlsym 加载 AHardwareBuffer_getNativeHandle
#include <cutils/native_handle.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstring>

// 从 AHardwareBuffer 提取底层 Linux dma-buf 文件描述符
int extract_dmabuf_fd(AHardwareBuffer* ahb) {
    // Android 10+ (API 29+) 可直接通过 AHardwareBuffer_getNativeHandle 获取 native_handle_t
    const native_handle_t* handle = AHardwareBuffer_getNativeHandle(ahb);
    if (!handle || handle->numFds <= 0) {
        return -1;
    }
    // data[0] 通常即为底层 ion / dma-buf heap 分配的 fd
    return dup(handle->data[0]);
}

// Host 响应 Guest 的 vkAllocateMemory 请求
int host_handle_allocate_memory(int client_sock, uint64_t size, uint32_t usage_flags) {
    AHardwareBuffer_Desc desc = {};
    desc.width  = size; // 线性 Buffer 模式下将 width 设为字节大小，height 设为 1
    desc.height = 1;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
    desc.usage  = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                  AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                  AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;

    AHardwareBuffer* ahb = nullptr;
    if (AHardwareBuffer_allocate(&desc, &ahb) != 0 || !ahb) {
        return -1;
    }

    int dmabuf_fd = extract_dmabuf_fd(ahb);
    if (dmabuf_fd < 0) {
        AHardwareBuffer_release(ahb);
        return -1;
    }

    // 通过 SCM_RIGHTS 将 dmabuf_fd 零拷贝发送给 Guest 容器
    struct msghdr msg = {};
    char iobuf[1] = { 'M' };
    struct iovec io = { .iov_base = iobuf, .iov_len = sizeof(iobuf) };
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type  = SCM_RIGHTS;
    cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &dmabuf_fd, sizeof(int));

    sendmsg(client_sock, &msg, 0);
    close(dmabuf_fd); // 发送完成后关闭 Host 侧副本，引用计数由内核保持
    return 0;
}
```

### 4. Guest 端（Linux glibc）：零拷贝映射显存 (`vkbridge_guest_icd.c`)

Guest 收到 Host 传来的 `dmabuf_fd` 后，直接在 Linux 进程地址空间完成 `mmap`，DXVK/OpenGL 写入数据时完全无需经过 Host CPU：

```c
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/socket.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

typedef struct {
    VK_LOADER_DATA loader_data; // 必须位于结构体首部，供 Vulkan Loader 识别
    int dmabuf_fd;
    void* mapped_ptr;
    VkDeviceSize size;
} vkb_device_memory_t;

// Guest 侧 vkMapMemory 实现：直接映射底层 dma-buf，零拷贝！
VKAPI_ATTR VkResult VKAPI_CALL vkb_MapMemory(
    VkDevice device,
    VkDeviceMemory memory,
    VkDeviceSize offset,
    VkDeviceSize size,
    VkMemoryMapFlags flags,
    void** ppData)
{
    vkb_device_memory_t* mem = (vkb_device_memory_t*)(uintptr_t)memory;
    if (!mem || mem->dmabuf_fd < 0) {
        return VK_ERROR_MEMORY_MAP_FAILED;
    }

    if (!mem->mapped_ptr) {
        mem->mapped_ptr = mmap(NULL, mem->size, PROT_READ | PROT_WRITE, MAP_SHARED, mem->dmabuf_fd, 0);
        if (mem->mapped_ptr == MAP_FAILED) {
            mem->mapped_ptr = NULL;
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
    }

    *ppData = (uint8_t*)mem->mapped_ptr + offset;
    return VK_SUCCESS;
}
```

---

## 四、 `termux-accel` 集成落地路线（3 步走）

在你的 `termux-accel` 项目中，不需要一开始就全量重写整个 Vulkan 转发器，建议按以下渐进路线快速落地并交付给用户：

1. **第一步：直接封装集成上游成熟二进制（最快可用）**
   * 在 `termux-accel` 的驱动管理模块中新增 `vkbridge` 后端类型。
   * 当检测到设备为 **非高通平台（天玑 Mali / 麒麟 Maleoon / 三星 Xclipse）**，或用户显式指定 `--backend=vkbridge` 时：
     * 在 Termux 宿主机后台自动拉起 `vkbridge-server`（运行在 Bionic 环境中，加载 `/system/lib64/libvulkan.so`）；
     * 在 proot/chroot 容器内自动将 `VK_ICD_FILENAMES` 指向 `/usr/share/vulkan/icd.d/vkbridge_icd.aarch64.json`；
     * 若用户同时运行 OpenGL 程序（如 `glmark2`），自动叠加 `MESA_LOADER_DRIVER_OVERRIDE=zink`（即 **`Zink -> vkbridge -> Android 原生 Vulkan 驱动`** 黄金链路）。
2. **第二步：加入进程守护与崩溃自愈（提升稳定性）**
   * 参考 `DroidDeck` 的设计，在启动脚本中为 `vkbridge-server` 增加 Watchdog 守护循环：当大型 3D 游戏触发移动端闭源驱动 OOM 或 GPU Hang 崩溃时，仅重启 `vkbridge-server` 守护进程，避免整个 Termux:X11 会话闪退。
3. **第三步：打通 `dma-buf` 零拷贝上屏（消除撕裂与闪烁）**
   * 确保 `Termux:X11` 启动时开启 DRI3（不加 `-extension DRI3` 禁用项），并让 `vkbridge` 的 WSI 层优先协商 `VK_PRESENT_MODE_FIFO_KHR` 与 `zwp_linux_dmabuf` / `DRI3` 传递，彻底告别非 Adreno 芯片跑 `glmark2` 时的画面撕裂与高 CPU 占用。