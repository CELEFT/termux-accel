/*
 * tva_link.c - container-side transport for the VA-API bridge
 *
 * SPDX-License-Identifier: MIT
 *
 * This is the ONLY file in the driver that is allowed to touch a path.  After
 * tva_va_link_open() returns, everything travels over the mmap'd rings and an
 * eventfd; the hot path issues no path-bearing syscall at all.  That is not
 * micro-optimisation: measured under proot, a path-bearing call costs ~110 us
 * against ~0.23 us for a write to an already-open fd, and a 4K60 frame budget
 * is 16.7 ms.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tva_va.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* Default payload geometry.  The pool is sized from what we ask for here and
 * the daemon cannot grow it later, so the default has to fit the largest
 * picture this bridge supports (4K NV12 = 12.4 MB, aligned up to 13 MB).
 * A 720p stream simply does not touch the tail of each slot; the ring is a
 * memfd mapping, so untouched pages cost nothing.  TVA_VA_SLOT_BYTES still
 * overrides this for experiments. */
#define TVA_VA_DEFAULT_DOWN (13000000ull)
#define TVA_VA_DEFAULT_UP   (2ull * 1024ull * 1024ull)

/* Encode needs the opposite shape.  The uplink carries WHOLE RAW FRAMES
 * (1080p NV12 plus the two headers), so a 2 MB uplink slot cannot hold even
 * one; the downlink carries one compressed frame, for which a 1080p-sized slot
 * would be wasteful.  Fewer, larger uplink slots than downlink ones is the
 * right ratio: the client submits one frame per picture and the daemon
 * pipelines the bitstreams. */
#define TVA_VA_ENC_UP   (1920ull * 1088ull * 3ull / 2ull + 4096ull)
#define TVA_VA_ENC_DOWN (2ull * 1024ull * 1024ull)

static int read_full(int fd, void *b, size_t len)
{
    uint8_t *p = b;
    while (len) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Same resolution order as the daemon and accel-client, plus our own override
 * so a VA-API user can point at a daemon that is not on the default path.
 * Kept identical on purpose: two ends that resolve the socket differently is
 * a failure mode that looks like "the daemon is not running". */
const char *tva_va_socket_path(char *buf, size_t cap)
{
    const char *e = getenv("TVA_VA_SOCKET");
    if (e && *e) { snprintf(buf, cap, "%s", e); return buf; }

    e = getenv("TERMUX_ACCEL_SOCKET");
    if (e && *e) { snprintf(buf, cap, "%s", e); return buf; }

    e = getenv("TERMUX_ACCEL_SOCKET_DIR");
    if (e && *e) { snprintf(buf, cap, "%s/termux-accel.sock", e); return buf; }

    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp || !strcmp(tmp, "/data/local/tmp")) {
        struct stat st;
        if (stat("/tmp", &st) == 0 && S_ISDIR(st.st_mode))
            tmp = "/tmp";
        else
            tmp = "/data/data/com.termux/files/usr/tmp";
    }
    snprintf(buf, cap, "%s/termux-accel/termux-accel.sock", tmp);
    return buf;
}

int tva_va_link_open(struct tva_va_link *l, enum tva_va_intent intent)
{
    memset(l, 0, sizeof(*l));
    l->fd = -1;
    l->intent = intent;

    const char *path = tva_va_socket_path(l->path, sizeof(l->path));

    const int enc = (intent == TVA_VA_ENCODE);
    uint64_t down = enc ? TVA_VA_ENC_DOWN : TVA_VA_DEFAULT_DOWN;
    uint64_t up   = enc ? TVA_VA_ENC_UP   : TVA_VA_DEFAULT_UP;
    uint32_t up_slots = enc ? 4u : 8u;
    const char *e;
    if ((e = getenv("TVA_VA_SLOT_BYTES")) && *e)
        down = strtoull(e, NULL, 0);
    if ((e = getenv("TVA_VA_UP_SLOT_BYTES")) && *e)
        up = strtoull(e, NULL, 0);
    if (down < 4096) down = 4096;
    if (up   < 4096) up   = 4096;

    l->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l->fd < 0) {
        snprintf(l->why, sizeof(l->why), "socket: %s", strerror(errno));
        return -1;
    }

    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(ua.sun_path)) {
        snprintf(l->why, sizeof(l->why), "socket path too long: %s", path);
        close(l->fd); l->fd = -1;
        return -1;
    }
    memcpy(ua.sun_path, path, strlen(path));

    if (connect(l->fd, (struct sockaddr *)&ua, sizeof(ua)) < 0) {
        snprintf(l->why, sizeof(l->why), "connect %s: %s", path, strerror(errno));
        close(l->fd); l->fd = -1;
        return -1;
    }

    /* v2 hello.  The daemon reads the fixed 32-byte v1 prefix first and only
     * then decides how much more to read, so sending the full struct is
     * correct for a v2 client and cannot wedge an older daemon. */
    struct accel_hello hello;
    memset(&hello, 0, sizeof(hello));
    hello.v1.magic          = ACCEL_HELLO_MAGIC;
    hello.v1.version        = ACCEL_HELLO_VERSION_MAX;
    hello.v1.device         = enc ? ACCEL_VENC : ACCEL_VDEC;
    hello.v1.want_slots     = 8;
    hello.v1.want_slot_size = down;
    hello.v1.token          = 0x7A17AA01ull;
    hello.want_up_slots     = up_slots;
    hello.want_up_slot_size = up;

    if (write(l->fd, &hello, sizeof(hello)) != (ssize_t)sizeof(hello)) {
        snprintf(l->why, sizeof(l->why), "hello write: %s", strerror(errno));
        close(l->fd); l->fd = -1;
        return -1;
    }

    struct accel_reply reply;
    memset(&reply, 0, sizeof(reply));
    if (read_full(l->fd, &reply, sizeof(reply)) < 0 ||
        reply.magic != ACCEL_REPLY_MAGIC) {
        snprintf(l->why, sizeof(l->why), "no/invalid reply from %s", path);
        close(l->fd); l->fd = -1;
        return -1;
    }
    if (reply.status != ACCEL_ST_OK) {
        char reason[160];
        memset(reason, 0, sizeof(reason));
        if (reply.reasons_len)
            (void)!read(l->fd, reason, sizeof(reason) - 1);
        snprintf(l->why, sizeof(l->why), "refused: status=%u %s",
                 reply.status, reason);
        close(l->fd); l->fd = -1;
        return -1;
    }

    /* backend name, then reasons - the daemon writes them as separate blobs
     * and expects them consumed in that order. */
    if (reply.backend_len) {
        size_t n = reply.backend_len < sizeof(l->backend) - 1
                       ? reply.backend_len : sizeof(l->backend) - 1;
        (void)!read(l->fd, l->backend, n);
        l->backend[n] = '\0';
    }
    if (reply.reasons_len) {
        char sink[128];
        size_t left = reply.reasons_len;
        while (left) {
            size_t n = left < sizeof(sink) ? left : sizeof(sink);
            if (read_full(l->fd, sink, n) < 0) break;
            left -= n;
        }
    }

    int fds[TVA_HANDOFF_FDS];
    struct tva_handoff_meta meta;
    memset(&meta, 0, sizeof(meta));
    if (tva_recv_handoff(l->fd, fds, &meta) < 0) {
        snprintf(l->why, sizeof(l->why), "fd handoff failed");
        close(l->fd); l->fd = -1;
        return -1;
    }
    if (meta.token != hello.v1.token) {
        snprintf(l->why, sizeof(l->why), "token mismatch (%llu != %llu)",
                 (unsigned long long)meta.token,
                 (unsigned long long)hello.v1.token);
        for (int i = 0; i < TVA_HANDOFF_FDS; i++) close(fds[i]);
        close(l->fd); l->fd = -1;
        return -1;
    }

    if (tva_attach(fds[0], fds[1], fds[2], &l->ch) < 0) {
        snprintf(l->why, sizeof(l->why), "tva_attach failed");
        for (int i = 0; i < TVA_HANDOFF_FDS; i++) close(fds[i]);
        close(l->fd); l->fd = -1;
        return -1;
    }

    l->version    = reply.version;
    l->caps       = reply.caps;
    l->up_enabled = (meta.up_nslots != 0);
    l->up_slot    = (size_t)meta.up_slot_size;
    l->seq        = 0;
    return 0;
}

void tva_va_link_close(struct tva_va_link *l)
{
    if (l->ch) { tva_close(l->ch); l->ch = NULL; }
    if (l->fd >= 0) { close(l->fd); l->fd = -1; }
}

int tva_va_link_submit_iov(struct tva_va_link *l, uint32_t kind,
                           const void *a, size_t alen,
                           const void *b, size_t blen,
                           uint64_t *seq_out)
{
    if (!l->ch || !l->up_enabled)
        return -1;

    size_t need = sizeof(struct accel_frame_hdr) + alen + blen;
    if (need > l->up_slot)
        return -1;

    uint64_t pos = 0;
    /* No waiting here: the caller must be free to go drain the downlink,
     * because the codec can only free input buffers once output is collected.
     * Blocking on a full uplink while holding back output is a deadlock. */
    void *slot = tva_produce_begin(l->ch, TVA_RING_UP, need, &pos, 0);
    if (!slot)
        return -1;

    struct accel_frame_hdr h;
    memset(&h, 0, sizeof(h));
    h.magic = ACCEL_FRAME_MAGIC;
    h.kind  = kind;
    h.seq   = ++l->seq;
    h.len   = need;
    h.fence = 0;

    uint8_t *p = slot;
    memcpy(p, &h, sizeof(h));
    p += sizeof(h);
    if (alen) { memcpy(p, a, alen); p += alen; }
    if (blen)   memcpy(p, b, blen);

    tva_produce_commit(l->ch, TVA_RING_UP, slot, need, pos);
    tva_notify(l->ch, TVA_RING_UP);
    if (seq_out)
        *seq_out = h.seq;
    return 0;
}

int tva_va_link_submit(struct tva_va_link *l, const void *data, size_t len,
                       uint64_t *seq_out)
{
    /* Decode sends bare codec units; the kind is the decoder's business, and
     * it ignores it.  Keep the length guard: a bitstream unit larger than the
     * cap means the NAL splitter produced nonsense. */
    if (len == 0 || len > TVA_VA_MAX_NAL)
        return -1;
    return tva_va_link_submit_iov(l, 0, data, len, NULL, 0, seq_out);
}

static int write_full(int fd, const void *b, size_t len)
{
    const uint8_t *p = b;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int tva_va_link_alloc_dmabufs(struct tva_va_link *l, uint32_t width,
                              uint32_t height, uint32_t count,
                              struct tva_ctl_alloc_resp *resp,
                              int *fds_out)
{
    if (!l || l->fd < 0 || !l->ch || !resp || !fds_out ||
        count == 0 || count > TVA_CTL_MAX_FDS)
        return -1;
    if (!(l->caps & ACCEL_CAP_DMABUF))
        return -2;

    struct tva_ctl_alloc_req req;
    memset(&req, 0, sizeof(req));
    req.magic  = TVA_CTL_MAGIC;
    req.op     = TVA_CTL_OP_ALLOC;
    req.width  = width;
    req.height = height;
    req.fourcc = 0x3231564eu;          /* DRM_FORMAT_NV12 */
    req.count  = count;
    if (write_full(l->fd, &req, sizeof(req)) < 0) {
        snprintf(l->why, sizeof(l->why), "dmabuf request: %s", strerror(errno));
        return -1;
    }

    struct tva_ctl_alloc_resp r;
    memset(&r, 0, sizeof(r));
    struct iovec io;
    io.iov_base = &r;
    io.iov_len  = sizeof(r);
    char cbuf[CMSG_SPACE(sizeof(int) * TVA_CTL_MAX_FDS)];
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n;
    do {
        n = recvmsg(l->fd, &msg, MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);

    int got = 0;
    int fds[TVA_CTL_MAX_FDS];
    for (uint32_t i = 0; i < TVA_CTL_MAX_FDS; i++)
        fds[i] = -1;
    if (n > 0) {
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c;
             c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
                c->cmsg_len < CMSG_LEN(0))
                continue;
            size_t bytes = (size_t)c->cmsg_len - CMSG_LEN(0);
            size_t cnt = bytes / sizeof(int);
            const int *p = (const int *)CMSG_DATA(c);
            for (size_t i = 0; i < cnt && got < (int)TVA_CTL_MAX_FDS; i++)
                fds[got++] = p[i];
        }
    }

    if (n != (ssize_t)sizeof(r) || r.magic != TVA_CTL_MAGIC ||
        r.status != 0 || r.count != count || got < (int)count) {
        for (int i = 0; i < got; i++)
            if (fds[i] >= 0)
                close(fds[i]);
        snprintf(l->why, sizeof(l->why),
                 "dmabuf reply invalid (n=%zd mag=%08x st=%u cnt=%u got=%d)",
                 n, r.magic, r.status, r.count, got);
        return -1;
    }

    *resp = r;
    for (uint32_t i = 0; i < count; i++)
        fds_out[i] = fds[i];
    for (int i = (int)count; i < got; i++)
        if (fds[i] >= 0)
            close(fds[i]);
    return 0;
}

int tva_va_link_recv(struct tva_va_link *l, void *buf, size_t cap,
                     size_t *len, uint64_t *seq, uint32_t timeout_ms)
{
    if (!l->ch)
        return -2;

    uint64_t deadline = tva_now_ns() + (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        size_t rlen = 0;
        uint64_t rpos = 0;
        const void *r = tva_peek(l->ch, TVA_RING_DOWN, &rlen, &rpos, 0);
        if (r) {
            int kind = -1;
            if (rlen >= sizeof(struct accel_frame_hdr)) {
                struct accel_frame_hdr h;
                memcpy(&h, r, sizeof(h));
                if (h.magic == ACCEL_FRAME_MAGIC) {
                    size_t body = h.len > sizeof(h) ? (size_t)h.len - sizeof(h) : 0;
                    if (body > rlen - sizeof(h))
                        body = rlen - sizeof(h);          /* trust the ring */
                    if (body > cap)
                        body = cap;                       /* truncate, do not overflow */
                    memcpy(buf, (const uint8_t *)r + sizeof(h), body);
                    *len = body;
                    if (seq) *seq = h.seq;
                    kind = (int)h.kind;
                }
            }
            tva_release(l->ch, TVA_RING_DOWN, r, rpos);
            if (kind >= 0)
                return kind;
            continue;                       /* malformed unit: skip, do not stall */
        }

        uint64_t now = tva_now_ns();
        if (now >= deadline)
            return -1;
        uint64_t left_ms = (deadline - now) / 1000000ull;
        if (left_ms == 0)
            left_ms = 1;
        /* A single wait, then loop: the ring may have been filled while we
         * were not looking, and re-peeking is cheaper than trusting a wakeup. */
        (void)tva_wait(l->ch, TVA_RING_DOWN, (uint32_t)left_ms);
    }
}
