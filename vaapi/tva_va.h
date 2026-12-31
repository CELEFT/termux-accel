/*
 * tva_va.h - internals of the termux-accel VA-API driver
 *
 * SPDX-License-Identifier: MIT
 *
 * WHAT THIS IS
 *
 * A standalone libva driver: libva dlopen()s tva_drv_video.so, calls
 * __vaDriverInit_1_23(), and from then on every VA-API call the application
 * makes lands in this file.  We translate those calls into the tva v2 wire
 * protocol and let the Termux-side daemon drive Android's MediaCodec.
 *
 * It is deliberately NOT a Mesa frontend.  The reference project (lfdevs/
 * termux-va) ships its bridge inside a forked Mesa, which drags a whole
 * graphics stack along for what is, on this side, a socket and two rings.
 * libva's driver ABI is public and small enough to implement directly.
 *
 * WHY THE DRIVER DOES NOT TOUCH /dev/dri
 *
 * VA-API normally gets its VADisplay from a DRM render node, and VA drivers
 * use the fd for buffer management.  Measured on the target device
 * (vivo V2352A, Android 14, SELinux untrusted_app_25): /dev/dri/renderD128
 * EXISTS but every access is denied - open(O_RDONLY), open(O_RDWR), even
 * stat() return EACCES, and readdir on /dev/dri is denied too.  So an
 * application that opens the render node itself can never start.
 *
 * The way in is the X11 display path: libva accepts vaGetDisplay(XDisplay)
 * and never asks for a DRM fd.  Measured: with DISPLAY=:0, XOpenDisplay()
 * succeeds inside the container and vaGetDisplay() returns non-NULL.  ffmpeg
 * reaches that path when it is given a display name rather than a /dev/dri
 * path.  See doc/VAAPI.md.
 *
 * All buffer management therefore happens in ordinary process memory here;
 * the daemon side owns the hardware buffers.  That costs one copy per frame
 * and buys the ability to run at all.
 */
#ifndef TVA_VA_H
#define TVA_VA_H

#include <stddef.h>
#include <stdint.h>

#include <va/va.h>
/* VADriverContextP, struct VADriverVTable: the driver-side ABI.  va.h only
 * declares the APPLICATION side. */
#include <va/va_backend.h>

#include "accel.h"
#include "tva.h"

/* Table sizes.  libva checks none of these; they are ours.  The driver
 * reports its maxima through ctx->max_* in __vaDriverInit, so an application
 * sees the real limits instead of an arbitrary failure later. */
#define TVA_VA_MAX_CONFIGS   64
#define TVA_VA_MAX_CONTEXTS  64
#define TVA_VA_MAX_SURFACES  256
#define TVA_VA_MAX_BUFFERS   512
#define TVA_VA_MAX_IMAGES    256

/* Largest bitstream unit we will put in one uplink submission.  A NAL unit
 * bigger than this is not legal video; the guard is here so a corrupt length
 * cannot make us allocate gigabytes. */
#define TVA_VA_MAX_NAL       (8u * 1024u * 1024u)

/* Which device the session is for.  This is not cosmetic: the daemon selects
 * its backend from the hello's `device` field, and the two directions need
 * opposite ring geometries - a decoder receives a bitstream and emits frames,
 * an encoder receives frames and emits a bitstream.  Sizing both ends the same
 * would make one of them unable to fit a single unit. */
enum tva_va_intent { TVA_VA_DECODE = 0, TVA_VA_ENCODE = 1 };

/* --------------------------------------------------------------- transport */
struct tva_va_link {
    int          fd;              /* control socket; only used at setup */
    tva_channel *ch;              /* mapped rings; NULL when not connected */
    uint64_t     seq;             /* our submission counter, starts at 1 */
    uint32_t     version;         /* negotiated protocol version */
    uint32_t     caps;            /* ACCEL_CAP_* */
    char         backend[64];     /* backend name the daemon chose */
    char         path[256];       /* socket path actually used */
    char         why[160];        /* last failure, for vaErrorStr-ish logs */
    size_t       up_slot;         /* uplink payload capacity */
    int          up_enabled;
    enum tva_va_intent intent;    /* which device this session declared */
};

/* Defined in the GENERATED tva_va_stubs.c: points every vtable hook at a
 * stub, because libva rejects the driver outright if any entry is NULL. */
void tva_va_fill_vtable(struct VADriverVTable *vt);

const char *tva_va_socket_path(char *buf, size_t cap);

/* Connect + negotiate + adopt the fds.  Returns 0, or -1 with l->why set.
 * A failure here is NOT fatal to vaInitialize: keeping the driver loadable
 * without a daemon is what lets `vainfo` report profiles and lets a user
 * diagnose the two halves separately. */
int  tva_va_link_open(struct tva_va_link *l, enum tva_va_intent intent);
void tva_va_link_close(struct tva_va_link *l);

/* Submit one already-start-code-prefixed codec unit.  Returns 0 and sets
 * *seq_out, or -1 if there is no room (the caller should retry after
 * draining) - dropping input instead would destroy the reference chain. */
int tva_va_link_submit(struct tva_va_link *l, const void *data, size_t len,
                       uint64_t *seq_out);

/* Submit an outer frame header (kind), a small struct, and a large payload as
 * ONE uplink unit.  The scatter form exists so an encoder can push a 3 MB raw
 * frame straight into the ring slot instead of building the whole thing in a
 * temporary buffer first - one memcpy per frame is already the cost of a
 * bridge that cannot use dma-buf, and it does not need to be two. */
int tva_va_link_submit_iov(struct tva_va_link *l, uint32_t kind,
                           const void *a, size_t alen,
                           const void *b, size_t blen,
                           uint64_t *seq_out);

/* One downlink unit, copied out of the ring.  Returns the payload kind, or
 * -1 on timeout, -2 when the link is down. */
int tva_va_link_recv(struct tva_va_link *l, void *buf, size_t cap,
                     size_t *len, uint64_t *seq, uint32_t timeout_ms);

/* Ask the daemon for `count` (1..TVA_CTL_MAX_FDS) dma-buf-backed NV12
 * surfaces of width x height over the session socket.  Requires the daemon
 * to have advertised ACCEL_CAP_DMABUF.  On success fills *resp and fds_out
 * (caller owns/closes the fds).  Returns 0 on success, -2 when the capability
 * is absent (old daemon), -1 on any failure. */
int tva_va_link_alloc_dmabufs(struct tva_va_link *l, uint32_t width,
                              uint32_t height, uint32_t count,
                              struct tva_ctl_alloc_resp *resp,
                              int *fds_out);

#endif /* TVA_VA_H */
