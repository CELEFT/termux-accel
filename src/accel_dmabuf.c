/*
 * accel_dmabuf.c - native-side dma-buf allocation for vaExportSurfaceHandle
 *
 * SPDX-License-Identifier: MIT
 *
 * Measured on the target (vivo V2352A, Android 14): the container cannot open
 * /dev/dma_heap (SELinux untrusted_app_25), but the native Termux daemon can
 * allocate an AHardwareBuffer via gralloc, which yields a /dmabuf:qcom,system
 * fd that can be sent over SCM_RIGHTS and mmap'd by the container driver.
 *
 * Layout returned by AHardwareBuffer_allocate(Y8Cb8Cr8_420):
 *   Y plane at offset 0, stride = align64(width)
 *   UV (interleaved) at stride * align64(height), same row stride
 *   fstat size = stride * align64(height) * 3 / 2
 * We do not hardcode the alignment: lockPlanes() reports the real plane
 * offsets and row stride, and the driver adapts to them.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel_dmabuf.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ACCEL_DRM_FORMAT_NV12 0x3231564eu

int accel_dmabuf_send_resp(int sock, const struct tva_ctl_alloc_resp *resp,
                           const int *fds, uint32_t n)
{
    if (sock < 0 || !resp || n > TVA_CTL_MAX_FDS || (n && !fds))
        return -EINVAL;

    struct iovec io;
    io.iov_base = (void *)resp;
    io.iov_len  = sizeof(*resp);

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int) * TVA_CTL_MAX_FDS)];
    if (n) {
        memset(cbuf, 0, sizeof(cbuf));
        msg.msg_control = cbuf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * n);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * n);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * n);
    }

    ssize_t r;
    do {
        r = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (r < 0 && errno == EINTR);
    return r == (ssize_t)sizeof(*resp) ? 0 : -1;
}

#ifdef HAVE_AHB
#include <android/hardware_buffer.h>
#include <fcntl.h>
#include <sys/stat.h>

/* Collect every fd delivered in the SCM_RIGHTS message, keep the first
 * dma-buf one and close the rest.
 *
 * AHardwareBuffer_sendHandleToUnixSocket() is NOT guaranteed to deliver one
 * fd: measured on this device it delivers TWO (cmsg_len 24 = CMSG_LEN(0) +
 * 2*sizeof(int)), both dma-bufs.  The old code copied only the first out of a
 * CMSG_SPACE(sizeof(int)) buffer, so every allocated surface leaked the
 * second fd in the daemon (measured: 32 allocations -> +37 fds in
 * tools/dmabuf_leak_probe.c).  A short CMSG_SPACE would also have truncated
 * the message silently. */
#define AHB_MAX_FDS 8
static int fd_is_dmabuf(int fd)
{
    char lk[64], tg[256];
    snprintf(lk, sizeof lk, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(lk, tg, sizeof tg - 1);
    if (n <= 0) return 0;
    tg[n] = '\0';
    return strstr(tg, "dmabuf") != NULL;
}

static int ahb_export_fd(AHardwareBuffer *b)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        return -errno;
    /* CLOEXEC on the socketpair is nice but not essential; the fd we hand to
     * the driver is a separate fd received below. */
    int fds[AHB_MAX_FDS];
    int nfds = 0;
    if (AHardwareBuffer_sendHandleToUnixSocket(b, sv[0]) == 0) {
        char buf[1];
        struct iovec io;
        io.iov_base = buf;
        io.iov_len = sizeof(buf);
        char cbuf[CMSG_SPACE(sizeof(int) * AHB_MAX_FDS)];
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        ssize_t n;
        do {
            n = recvmsg(sv[1], &msg, MSG_CMSG_CLOEXEC);
        } while (n < 0 && errno == EINTR);
        if (n > 0 && !(msg.msg_flags & MSG_CTRUNC)) {
            for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c;
                 c = CMSG_NXTHDR(&msg, c)) {
                if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
                    continue;
                if (c->cmsg_len < CMSG_LEN(0))
                    continue;
                size_t n_in = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (size_t k = 0; k < n_in && nfds < AHB_MAX_FDS; k++)
                    memcpy(&fds[nfds++], CMSG_DATA(c) + k * sizeof(int),
                           sizeof(int));
            }
        }
    }
    close(sv[0]);
    close(sv[1]);

    /* keep one real dma-buf fd, close every other received fd */
    int keep = -1;
    for (int i = 0; i < nfds; i++) {
        if (keep < 0 && fd_is_dmabuf(fds[i]))
            keep = fds[i];
        else
            close(fds[i]);
    }
    return keep;
}

int accel_dmabuf_available(void)
{
    return 1;
}

int accel_dmabuf_alloc(uint32_t width, uint32_t height, uint32_t fourcc,
                       struct tva_ctl_alloc_resp *info, int *fd_out)
{
    if (!info || !fd_out)
        return -EINVAL;
    *fd_out = -1;
    memset(info, 0, sizeof(*info));
    info->magic = TVA_CTL_MAGIC;
    info->status = 1;

    if (fourcc != ACCEL_DRM_FORMAT_NV12 || width < 2 || height < 2 ||
        (width & 1u) || (height & 1u) || width > 8192 || height > 8192)
        return -EINVAL;

    AHardwareBuffer_Desc d;
    memset(&d, 0, sizeof(d));
    d.width = width;
    d.height = height;
    d.layers = 1;
    d.format = AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
    d.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
              AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
              AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    AHardwareBuffer *b = NULL;
    int rc = AHardwareBuffer_allocate(&d, &b);
    if (rc != 0 || !b) {
        /* Some grallocs reject GPU usage on CPU-only allocations; retry
         * without it rather than giving up on the export path. */
        d.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                  AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
        rc = AHardwareBuffer_allocate(&d, &b);
    }
    if (rc != 0 || !b)
        return rc ? rc : -ENOMEM;

    AHardwareBuffer_Desc got;
    memset(&got, 0, sizeof(got));
    AHardwareBuffer_describe(b, &got);
    if (got.format != AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420 ||
        got.width != width || got.height != height) {
        AHardwareBuffer_release(b);
        return -EINVAL;
    }

    AHardwareBuffer_Planes planes;
    memset(&planes, 0, sizeof(planes));
    rc = AHardwareBuffer_lockPlanes(
        b, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
           AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
        -1, NULL, &planes);
    if (rc != 0 || planes.planeCount < 2 || !planes.planes[0].data) {
        AHardwareBuffer_release(b);
        return rc ? rc : -EINVAL;
    }

    const uint8_t *base = (const uint8_t *)planes.planes[0].data;
    uint32_t stride = (uint32_t)planes.planes[0].rowStride;
    uint32_t uv_off = 0;
    int have_uv = 0;
    int bad = 0;
    for (uint32_t i = 1; i < planes.planeCount && i < 4; i++) {
        const AHardwareBuffer_Plane *pl = &planes.planes[i];
        if (!pl->data)
            continue;
        if (pl->pixelStride != 2)
            continue;
        if ((uint32_t)pl->rowStride != stride) {
            bad = 1;
            break;
        }
        ptrdiff_t off = (const uint8_t *)pl->data - base;
        if (off < 0 || off > (ptrdiff_t)UINT32_MAX) {
            bad = 1;
            break;
        }
        if (!have_uv || (uint32_t)off < uv_off)
            uv_off = (uint32_t)off;
        have_uv = 1;
    }
    (void)AHardwareBuffer_unlock(b, NULL);

    if (bad || !have_uv || (uv_off & 1u) || (stride & 1u) ||
        stride < width || stride > 65536) {
        AHardwareBuffer_release(b);
        return -EINVAL;
    }
    if ((uint64_t)uv_off < (uint64_t)stride * height) {
        AHardwareBuffer_release(b);
        return -EINVAL;
    }

    int fd = ahb_export_fd(b);
    AHardwareBuffer_release(b);
    if (fd < 0)
        return fd;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 ||
        (uint64_t)st.st_size > UINT32_MAX) {
        close(fd);
        return -EIO;
    }
    uint32_t size = (uint32_t)st.st_size;
    if ((uint64_t)uv_off + (uint64_t)stride * (height / 2) > size) {
        close(fd);
        return -EINVAL;
    }

    info->status = 0;
    info->count = 1;
    info->stride = stride;
    info->uv_offset = uv_off;
    info->size = size;
    info->alloc_h = got.height;
    *fd_out = fd;
    return 0;
}
#else /* !HAVE_AHB */
int accel_dmabuf_available(void)
{
    return 0;
}

int accel_dmabuf_alloc(uint32_t width, uint32_t height, uint32_t fourcc,
                       struct tva_ctl_alloc_resp *info, int *fd_out)
{
    (void)width; (void)height; (void)fourcc; (void)info;
    if (fd_out)
        *fd_out = -1;
    return -ENOSYS;
}
#endif /* HAVE_AHB */
