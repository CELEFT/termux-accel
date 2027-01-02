/*
 * dmabuf_leak_probe.c - regression probe for the daemon's AHardwareBuffer
 * -> dma-buf export path (accel_dmabuf_alloc, src/accel_dmabuf.c).
 *
 * Why this exists: AHardwareBuffer_sendHandleToUnixSocket() on this device
 * delivers TWO fds in the SCM_RIGHTS control message (measured cmsg_len=24 =
 * CMSG_LEN(0)+2*sizeof(int)), while the original ahb_export_fd() copied only
 * the first one out of a CMSG_SPACE(sizeof(int)) buffer - leaking one dma-buf
 * fd per allocated surface in the daemon.  This probe loops
 * accel_dmabuf_alloc/close and asserts the fd count does not grow.
 *
 * Build (NDK): $CC -O2 -Iinclude -o build-ndk/dmabuf-leak-probe \
 *                  tools/dmabuf_leak_probe.c src/accel_dmabuf.c -landroid
 * Run(native): LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 \
 *                  ./dmabuf-leak-probe [iters=32]
 * Exit: 0 PASS, 1 FAIL, 2 setup.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "accel.h"
#include "accel_dmabuf.h"

static int count_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    closedir(d);
    return n;
}

int main(int argc, char **argv)
{
    int iters = argc > 1 ? atoi(argv[1]) : 32;
    if (iters <= 0) iters = 32;
    int base = count_fds();
    printf("fds at start: %d\n", base);
    int fails = 0;
    int warm = 8;                     /* gralloc opens a few fds lazily */
    int warm_fds = 0;
    for (int i = 0; i < iters; i++) {
        struct tva_ctl_alloc_resp info;
        int fd = -1;
        int rc = accel_dmabuf_alloc(1280, 720, 0x3231564eu /*NV12*/, &info, &fd);
        if (rc != 0 || fd < 0) {
            printf("  iter %d: alloc failed rc=%d\n", i, rc);
            fails++;
            continue;
        }
        close(fd);
        if (i + 1 == warm) {
            warm_fds = count_fds();
            printf("fds after warmup (%d allocs): %d (base %d)\n",
                   warm, warm_fds, base);
        }
        if ((i + 1) % 8 == 0)
            printf("  after %d: fds=%d\n", i + 1, count_fds());
    }
    int end = count_fds();
    printf("fds after %d alloc/close: %d (warm %d, growth-after-warm %d)\n",
           iters, end, warm_fds, end - warm_fds);
    if (fails || (warm_fds > 0 && end > warm_fds)) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}
