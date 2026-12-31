/*
 * accel_dmabuf.h - daemon-side dma-buf allocation for VA-API export
 *
 * SPDX-License-Identifier: MIT
 *
 * Built with the NDK (HAVE_AHB) it allocates linear NV12 AHardwareBuffers in
 * the native Termux daemon and exports them as raw dma-buf fds.  The host
 * build compiles stubs so the daemon still builds without Android headers.
 */
#ifndef ACCEL_DMABUF_H
#define ACCEL_DMABUF_H

#include <stdint.h>

#include "tva.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Non-zero when this build can allocate AHardwareBuffer-backed dma-bufs. */
int accel_dmabuf_available(void);

/* Allocate one NV12 AHardwareBuffer.  On success returns 0, fills *info
 * (status=0, stride/uv_offset/size/alloc_h, count=1) and sets *fd_out to a
 * CLOEXEC dma-buf fd owned by the caller.  On failure returns a negative
 * errno and leaves *fd_out == -1. */
int accel_dmabuf_alloc(uint32_t width, uint32_t height, uint32_t fourcc,
                       struct tva_ctl_alloc_resp *info, int *fd_out);

/* Send a control response plus `n` fds in one SCM_RIGHTS message. */
int accel_dmabuf_send_resp(int sock, const struct tva_ctl_alloc_resp *resp,
                           const int *fds, uint32_t n);

#ifdef __cplusplus
}
#endif
#endif /* ACCEL_DMABUF_H */
