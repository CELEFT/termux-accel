/*
 * ahbprobe.c - can this process allocate an AHardwareBuffer and pass its
 * dma-buf fd over a Unix socket?
 *
 * That is the premise of the only dma-buf route left on this device: the
 * container cannot open /dev/dma_heap (SELinux denies the write open), so if
 * DRM PRIME is ever to work the buffer must be allocated on the native side
 * and handed over as an fd.  This probe establishes whether that is possible
 * at all, in the native (Bionic) environment, without changing the driver.
 *
 * Build (NDK):
 *   $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android36-clang \
 *     -O2 -Wall -Wextra -o build-ndk/ahbprobe tools/ahbprobe.c -landroid
 *
 * Exit: 0 allocated, locked and the fd arrived via SCM_RIGHTS;
 *       1 allocation failed; 2 socket or recv failed.
 */
#define _GNU_SOURCE
#include <android/hardware_buffer.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    AHardwareBuffer_Desc d;
    memset(&d, 0, sizeof d);
    d.width = 64;
    d.height = 64;
    d.layers = 1;
    d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    d.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
              AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
              AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

    AHardwareBuffer *b = NULL;
    int rc = AHardwareBuffer_allocate(&d, &b);
    printf("allocate: rc=%d%s\n", rc, rc ? strerror(-rc) : "");
    if (rc != 0 || !b) return 1;

    AHardwareBuffer_Desc got;
    memset(&got, 0, sizeof got);
    AHardwareBuffer_describe(b, &got);
    printf("describe: %ux%u layers=%u format=%u stride=%u usage=0x%llx\n",
           got.width, got.height, got.layers, got.format, got.stride,
           (unsigned long long)got.usage);

    void *p = NULL;
    rc = AHardwareBuffer_lock(b, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                              -1, NULL, &p);
    printf("lock(write): rc=%d ptr=%s\n", rc, p ? "ok" : "null");
    if (rc == 0 && p) {
        memset(p, 0x5a, 64 * 64 * 4);
        rc = AHardwareBuffer_unlock(b, NULL);
        printf("unlock: rc=%d\n", rc);
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        AHardwareBuffer_release(b);
        return 2;
    }

    rc = AHardwareBuffer_sendHandleToUnixSocket(b, sv[0]);
    printf("sendHandleToUnixSocket: rc=%d\n", rc);
    if (rc == 0) {
        char buf[1];
        struct iovec io = { buf, sizeof buf };
        char cbuf[CMSG_SPACE(sizeof(int) * 8)];
        struct msghdr msg;
        memset(&msg, 0, sizeof msg);
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof cbuf;
        ssize_t n = recvmsg(sv[1], &msg, MSG_CMSG_CLOEXEC);
        int fd = -1;
        if (n > 0) {
            /* drain every fd in the control message; keep the first, close
             * the rest (this device delivers two fds per handle) */
            for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c;
                 c = CMSG_NXTHDR(&msg, c)) {
                if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
                    continue;
                size_t n_in = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (size_t k = 0; k < n_in; k++) {
                    int tf;
                    memcpy(&tf, CMSG_DATA(c) + k * sizeof(int), sizeof tf);
                    if (fd < 0) fd = tf; else close(tf);
                }
            }
        }
        printf("recvmsg: n=%zd fd=%d\n", n, fd);
        if (fd >= 0) {
            char link[128], target[256];
            snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
            ssize_t l = readlink(link, target, sizeof target - 1);
            if (l > 0) {
                target[l] = '\0';
                printf("fd target: %s\n", target);
            }
            void *m = mmap(NULL, 64 * 64 * 4, PROT_READ | PROT_WRITE,
                           MAP_SHARED, fd, 0);
            printf("mmap(fd): %s\n",
                   m == MAP_FAILED ? strerror(errno) : "ok");
            if (m != MAP_FAILED) munmap(m, 64 * 64 * 4);
            close(fd);
        }
    }

    close(sv[0]);
    close(sv[1]);
    AHardwareBuffer_release(b);
    return rc == 0 ? 0 : 2;
}
