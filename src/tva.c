/*
 * tva.c - termux-accel shared-memory IPC, protocol v2 (two rings)
 *
 * SPDX-License-Identifier: MIT
 *
 * Properties that matter for a proot consumer, preserved from v1:
 *   - attach / peek / release open no path and issue no ioctl; the only
 *     fd-consuming calls are mmap() on an already-open fd and read/write on
 *     an eventfd.
 *   - a consumer's only write to shared memory is its release word.
 *   - nothing copies: produce_begin hands out a pointer into the mapping.
 *
 * v2 adds a second ring plus a real fix: the two rings get separate
 * eventfds.  One eventfd shared by both directions would wake the wrong
 * side and force a spurious poll loop on every notification.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tva.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_memfd_create
# if defined(__aarch64__)
#  define SYS_memfd_create 279
# else
#  define SYS_memfd_create 319
# endif
#endif

_Static_assert(sizeof(struct tva_slot) == TVA_SLOT_HDR,
               "tva_slot must be exactly TVA_SLOT_HDR bytes");
_Static_assert(sizeof(struct tva_ring_desc) == 256,
               "ring descriptor must be 256 bytes so head/tail stay "
               "cacheline separated");
_Static_assert(sizeof(struct tva_ctl) <= TVA_CTRL_BYTES,
               "control block must fit in one page");

struct tva_channel {
    int        memfd;
    int        efd[TVA_MAX_RINGS];   /* -1 when that ring is disabled */
    void      *base;
    uint64_t   map_size;
    uint32_t   nslots[TVA_MAX_RINGS];
    uint32_t   slot_stride[TVA_MAX_RINGS];
    uint64_t   slot_size[TVA_MAX_RINGS];
    tva_role_t role;
    char       name[64];

    void      *copybuf;              /* tva_consume_begin() scratch */
    size_t     copycap;
};

/* ---------------------------------------------------------------- time -- */
uint64_t tva_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void tva_sleep_ns(uint64_t ns)
{
    struct timespec ts;
    ts.tv_sec  = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    nanosleep(&ts, NULL);
}

/* -------------------------------------------------------------- layout -- */
int tva_layout_compute(const struct tva_cfg *cfg,
                       uint32_t stride_out[TVA_MAX_RINGS],
                       uint64_t map_size_out[static 1])
{
    /* map_size_out is deliberately NOT tested here.  The prototype declares it
     * `[static 1]`, which already promises it is non-NULL, so a second test is
     * dead code -- and GCC 15 (Debian 15.2) reports it under -Wextra as
     * -Wnonnull-compare, which breaks the "0 warnings" rule.  Passing NULL is a
     * contract violation this function cannot defend against anyway.
     * Measured 2026-09-30: GCC 15.2.0 warns here, clang 21.1.8 does not. */
    if (!cfg || !stride_out)
        return -1;
    if (cfg->nslots == 0 || cfg->slot_size == 0)
        return -1;
    if ((cfg->up_nslots == 0) != (cfg->up_slot_size == 0))
        return -1;                      /* uplink must be wholly on or off */

    uint64_t off = TVA_CTRL_BYTES;
    const uint64_t sizes[TVA_MAX_RINGS]  = { cfg->slot_size,
                                             cfg->up_slot_size };
    const uint32_t counts[TVA_MAX_RINGS] = { cfg->nslots, cfg->up_nslots };

    for (int r = 0; r < TVA_MAX_RINGS; r++) {
        if (counts[r] == 0) {
            stride_out[r] = 0;
            continue;
        }
        uint64_t stride = TVA_SLOT_HDR + sizes[r];
        stride = (stride + 63u) & ~(uint64_t)63u;
        if (stride > UINT32_MAX)
            return -1;
        if ((uint64_t)counts[r] > (UINT64_MAX - off) / stride)
            return -1;
        stride_out[r] = (uint32_t)stride;
        off += stride * (uint64_t)counts[r];
    }

    *map_size_out = off;
    return 0;
}

static struct tva_slot *ring_slot(struct tva_channel *ch, int ring, uint64_t pos)
{
    struct tva_ring_desc *rd =
        (struct tva_ring_desc *)((uint8_t *)ch->base + sizeof(struct tva_ctl))
        /* the descriptors live inside tva_ctl; this cast is for clarity only */
        ;
    (void)rd;
    uint64_t idx  = pos % ch->nslots[ring];
    uint64_t base = ((struct tva_ctl *)ch->base)->ring[ring].offset;
    return (struct tva_slot *)((uint8_t *)ch->base + base +
                               idx * (uint64_t)ch->slot_stride[ring]);
}

void *tva_slot_at(tva_channel *ch, int ring, uint64_t pos)
{
    if (!ch || ring < 0 || ring >= TVA_MAX_RINGS || !ch->nslots[ring])
        return NULL;
    return TVA_SLOT_DATA(ring_slot(ch, ring, pos));
}

static struct tva_slot *payload_slot(const void *payload)
{
    return (struct tva_slot *)((uint8_t *)payload - TVA_SLOT_HDR);
}

/* -------------------------------------------------------------- create -- */
static int make_eventfd(void)
{
    int fd = eventfd(0, EFD_CLOEXEC);
    return fd;
}

int tva_create(const struct tva_cfg *cfg, tva_channel **out)
{
    if (!out)
        return -1;

    uint32_t stride[TVA_MAX_RINGS] = { 0, 0 };
    uint64_t map_size = 0;
    if (tva_layout_compute(cfg, stride, &map_size) < 0)
        return -1;

    tva_channel *ch = calloc(1, sizeof(*ch));
    if (!ch)
        return -1;
    ch->memfd    = -1;
    ch->efd[0]   = -1;
    ch->efd[1]   = -1;
    ch->role     = TVA_ROLE_SERVER;

    struct timeval tv;
    gettimeofday(&tv, NULL);
    unsigned int rnd = (unsigned int)(tv.tv_usec ^ (unsigned long)getpid());
    snprintf(ch->name, sizeof(ch->name), "tva-shm-%d-%08x", (int)getpid(), rnd);

    ch->memfd = (int)syscall(SYS_memfd_create, ch->name, MFD_CLOEXEC);
    if (ch->memfd < 0)
        goto fail;
    if (ftruncate(ch->memfd, (off_t)map_size) < 0)
        goto fail;

    ch->base = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                    ch->memfd, 0);
    if (ch->base == MAP_FAILED) {
        ch->base = NULL;
        goto fail;
    }

    ch->map_size = map_size;

    struct tva_ctl *ctl = ch->base;
    memset(ctl, 0, TVA_CTRL_BYTES);
    ctl->magic    = TVA_MAGIC;
    ctl->version  = TVA_VERSION;
    ctl->map_size = map_size;

    const uint64_t sizes[TVA_MAX_RINGS]  = { cfg->slot_size, cfg->up_slot_size };
    const uint32_t counts[TVA_MAX_RINGS] = { cfg->nslots, cfg->up_nslots };

    uint64_t off = TVA_CTRL_BYTES;
    for (int r = 0; r < TVA_MAX_RINGS; r++) {
        ch->nslots[r]      = counts[r];
        ch->slot_stride[r] = stride[r];
        ch->slot_size[r]   = sizes[r];

        if (counts[r] == 0) {
            ch->efd[r] = -1;
            continue;
        }

        struct tva_ring_desc *rd = &ctl->ring[r];
        rd->nslots      = counts[r];
        rd->slot_stride = stride[r];
        rd->slot_size   = sizes[r];
        rd->offset      = off;

        /* THE ownership contract: slot i starts at seq == i. */
        for (uint32_t i = 0; i < counts[r]; i++) {
            struct tva_slot *s = (struct tva_slot *)
                ((uint8_t *)ch->base + off + i * (uint64_t)stride[r]);
            __atomic_store_n(&s->seq, (uint64_t)i, __ATOMIC_RELEASE);
            s->len = 0;
        }
        off += (uint64_t)stride[r] * counts[r];

        ch->efd[r] = make_eventfd();
        if (ch->efd[r] < 0)
            goto fail;
        ctl->nrings = (uint32_t)(r + 1);
    }

    *out = ch;
    return 0;

fail:
    if (ch->efd[0] >= 0) close(ch->efd[0]);
    if (ch->efd[1] >= 0) close(ch->efd[1]);
    if (ch->base)        munmap(ch->base, map_size);
    if (ch->memfd >= 0)  close(ch->memfd);
    free(ch);
    return -1;
}

int tva_attach(int memfd, int efd_down, int efd_up, tva_channel **out)
{
    if (!out || memfd < 0)
        return -1;

    struct tva_ctl probe;
    if (pread(memfd, &probe, sizeof(probe), 0) != (ssize_t)sizeof(probe))
        return -1;
    if (probe.magic != TVA_MAGIC || probe.version != TVA_VERSION)
        return -1;
    if (probe.map_size < TVA_CTRL_BYTES || probe.nrings > TVA_MAX_RINGS)
        return -1;

    tva_channel *ch = calloc(1, sizeof(*ch));
    if (!ch)
        return -1;
    ch->memfd    = memfd;
    ch->role     = TVA_ROLE_CLIENT;
    ch->map_size = probe.map_size;
    ch->efd[0]   = efd_down;
    ch->efd[1]   = efd_up;

    for (int r = 0; r < TVA_MAX_RINGS; r++) {
        ch->nslots[r]      = probe.ring[r].nslots;
        ch->slot_stride[r] = probe.ring[r].slot_stride;
        ch->slot_size[r]   = probe.ring[r].slot_size;
        if (ch->nslots[r] == 0 && ch->efd[r] < 0)
            ch->efd[r] = -1;      /* ring absent; fd slot stays unused */
    }

    ch->base = mmap(NULL, ch->map_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                    memfd, 0);
    if (ch->base == MAP_FAILED) {
        free(ch);
        return -1;
    }
    *out = ch;
    return 0;
}

int tva_channel_fds(tva_channel *ch, int *memfd_out,
                    int *efd_down_out, int *efd_up_out)
{
    if (!ch)
        return -1;
    if (memfd_out)   *memfd_out   = ch->memfd;
    if (efd_down_out) *efd_down_out = ch->efd[TVA_RING_DOWN];
    if (efd_up_out)   *efd_up_out   = ch->efd[TVA_RING_UP];
    return 0;
}

const char *tva_channel_name(tva_channel *ch) { return ch ? ch->name : ""; }
tva_role_t tva_role(tva_channel *ch) { return ch ? ch->role : TVA_ROLE_SERVER; }
struct tva_ctl *tva_ctl_of(tva_channel *ch) { return ch ? ch->base : NULL; }

struct tva_ring_desc *tva_ring_of(tva_channel *ch, int ring)
{
    if (!ch || ring < 0 || ring >= TVA_MAX_RINGS)
        return NULL;
    return &((struct tva_ctl *)ch->base)->ring[ring];
}

int tva_ring_enabled(tva_channel *ch, int ring)
{
    if (!ch || ring < 0 || ring >= TVA_MAX_RINGS)
        return 0;
    return ch->nslots[ring] > 0;
}

/*
 * Role gates.  The allocating side owns the DOWNLINK (it produces results)
 * and reads the UPLINK; the attaching side is the mirror image.  Enforcing
 * this in the API rather than in a comment means a bridge that mixes up the
 * directions gets a clean failure instead of two writers on one head.
 */
int tva_can_produce(tva_channel *ch, int ring)
{
    if (!tva_ring_enabled(ch, ring))
        return 0;
    return (ch->role == TVA_ROLE_SERVER) ? (ring == TVA_RING_DOWN)
                                         : (ring == TVA_RING_UP);
}

int tva_can_consume(tva_channel *ch, int ring)
{
    if (!tva_ring_enabled(ch, ring))
        return 0;
    return (ch->role == TVA_ROLE_SERVER) ? (ring == TVA_RING_UP)
                                         : (ring == TVA_RING_DOWN);
}

void tva_close(tva_channel *ch)
{
    if (!ch)
        return;
    if (ch->base)
        munmap(ch->base, ch->map_size);
    /* The mapping holds a reference, so closing the fds here is safe and
     * correct on BOTH sides. */
    if (ch->memfd >= 0)
        close(ch->memfd);
    for (int r = 0; r < TVA_MAX_RINGS; r++)
        if (ch->efd[r] >= 0)
            close(ch->efd[r]);
    free(ch->copybuf);
    free(ch);
}

/* ------------------------------------------------------------ producer -- */
void *tva_produce_begin(tva_channel *ch, int ring, size_t len,
                        uint64_t *pos_out, uint32_t timeout_ms)
{
    if (!ch || !tva_can_produce(ch, ring) || len > ch->slot_size[ring])
        return NULL;

    struct tva_ring_desc *rd = tva_ring_of(ch, ring);
    uint64_t t0 = tva_now_ns();
    uint64_t deadline = t0 + (uint64_t)timeout_ms * 1000000ull;

    for (;;) {
        uint64_t p = __atomic_load_n(&rd->head, __ATOMIC_RELAXED);
        struct tva_slot *s = ring_slot(ch, ring, p);
        uint64_t seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);

        /* Free when the slot still holds the position we are about to write:
         * its initial value on the first lap, or the value the consumer left
         * as (its position + N) on a later lap. */
        if (seq == p) {
            if (pos_out) *pos_out = p;
            return TVA_SLOT_DATA(s);
        }

        uint64_t now = tva_now_ns();
        if (now >= deadline) {
            __atomic_add_fetch(&rd->blocked_ns, now - t0, __ATOMIC_RELAXED);
            return NULL;
        }
        sched_yield();
        if ((deadline - now) > 2000000ull)
            tva_sleep_ns(200);      /* cheap; avoids a hot spin */
    }
}

int tva_produce_commit(tva_channel *ch, int ring, void *payload,
                       size_t len, uint64_t pos)
{
    if (!ch || !payload || !tva_can_produce(ch, ring) ||
        len > ch->slot_size[ring])
        return -1;

    struct tva_slot *s = payload_slot(payload);
    s->len   = (uint32_t)len;
    s->flags = 0;
    s->stamp = tva_now_ns();

    /* Publish: the consumer waits for seq == pos + 1.  RELEASE pairs with
     * its ACQUIRE, so the payload write is visible before the word. */
    __atomic_store_n(&s->seq, pos + 1, __ATOMIC_RELEASE);

    struct tva_ring_desc *rd = tva_ring_of(ch, ring);
    __atomic_store_n(&rd->head, pos + 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&rd->produced, 1, __ATOMIC_RELAXED);

    struct tva_ctl *ctl = ch->base;
    __atomic_add_fetch(&ctl->total_produced, 1, __ATOMIC_RELAXED);

    tva_notify(ch, ring);
    return 0;
}

/* ------------------------------------------------------------ consumer -- */
const void *tva_peek(tva_channel *ch, int ring, size_t *len_out,
                     uint64_t *pos_out, uint32_t timeout_ms)
{
    if (!ch || !tva_can_consume(ch, ring))
        return NULL;

    struct tva_ring_desc *rd = tva_ring_of(ch, ring);
    uint64_t t0 = tva_now_ns();
    uint64_t deadline = t0 + (uint64_t)timeout_ms * 1000000ull;

    for (;;) {
        uint64_t c = __atomic_load_n(&rd->tail, __ATOMIC_RELAXED);
        struct tva_slot *s = ring_slot(ch, ring, c);
        uint64_t seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);

        if (seq == c + 1) {
            if (len_out) *len_out = s->len;
            if (pos_out) *pos_out = c;
            return TVA_SLOT_DATA(s);      /* zero copy: no memcpy here */
        }

        uint64_t now = tva_now_ns();
        if (now >= deadline) {
            /* starved_ns: time this consumer spent waiting for data.  Paired
             * with the producer's blocked_ns this distinguishes "the peer is
             * slow" from "the peer is gone", which is otherwise invisible. */
            __atomic_add_fetch(&rd->starved_ns, now - t0, __ATOMIC_RELAXED);
            return NULL;
        }

        uint64_t remain = deadline - now;
        uint32_t slice = (uint32_t)(remain / 1000000ull);
        if (slice > 50)
            slice = 50;
        tva_wait(ch, ring, slice);
    }
}

int tva_release(tva_channel *ch, int ring, const void *payload, uint64_t pos)
{
    if (!ch || !payload || !tva_can_consume(ch, ring))
        return -1;

    struct tva_slot *s = payload_slot(payload);
    struct tva_ring_desc *rd = tva_ring_of(ch, ring);

    /* Release: seq = pos + N, exactly the value the producer looks for when
     * its head wraps to this slot.  This single store is the entire
     * consumer-side cost of a frame. */
    __atomic_store_n(&s->seq, pos + ch->nslots[ring], __ATOMIC_RELEASE);
    __atomic_store_n(&rd->tail, pos + 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&rd->consumed, 1, __ATOMIC_RELAXED);

    struct tva_ctl *ctl = ch->base;
    __atomic_add_fetch(&ctl->total_consumed, 1, __ATOMIC_RELAXED);
    return 0;
}

void *tva_consume_begin(tva_channel *ch, int ring, size_t *len_out,
                        uint64_t *pos_out, uint32_t timeout_ms)
{
    size_t len = 0;
    uint64_t pos = 0;
    const void *p = tva_peek(ch, ring, &len, &pos, timeout_ms);
    if (!p)
        return NULL;

    if (ch->copycap < len) {
        void *nb = realloc(ch->copybuf, len ? len : 1);
        if (!nb)
            return NULL;
        ch->copybuf = nb;
        ch->copycap = len;
    }
    memcpy(ch->copybuf, p, len);
    tva_release(ch, ring, p, pos);

    if (len_out) *len_out = len;
    if (pos_out) *pos_out = pos;
    return ch->copybuf;
}

/* -------------------------------------------------------------- wakeup -- */
static int ring_fd(tva_channel *ch, int ring)
{
    if (!ch || ring < 0 || ring >= TVA_MAX_RINGS)
        return -1;
    return ch->efd[ring];
}

int tva_notify(tva_channel *ch, int ring)
{
    int fd = ring_fd(ch, ring);
    if (fd < 0)
        return -1;
    uint64_t one = 1;
    return (write(fd, &one, sizeof(one)) == (ssize_t)sizeof(one)) ? 0 : -1;
}

int tva_drain(tva_channel *ch, int ring)
{
    int fd = ring_fd(ch, ring);
    if (fd < 0)
        return -1;
    uint64_t v = 0;
    ssize_t n = read(fd, &v, sizeof(v));
    if (n == (ssize_t)sizeof(v))
        return (int)v;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return 0;
    return -1;
}

int tva_wait(tva_channel *ch, int ring, uint32_t timeout_ms)
{
    int fd = ring_fd(ch, ring);
    if (fd < 0)
        return -1;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int r = poll(&pfd, 1, (int)timeout_ms);
    if (r > 0 && (pfd.revents & POLLIN))
        tva_drain(ch, ring);
    return r;
}

/* ---------------------------------------------------------- fd handoff -- */
int tva_send_handoff(int sock, const int fds[TVA_HANDOFF_FDS],
                     const struct tva_handoff_meta *meta)
{
    if (sock < 0 || !fds || !meta)
        return -1;

    struct iovec io = { .iov_base = (void *)meta, .iov_len = sizeof(*meta) };
    char cbuf[CMSG_SPACE(sizeof(int) * TVA_HANDOFF_FDS)];
    memset(cbuf, 0, sizeof(cbuf));

    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov    = &io;
    mh.msg_iovlen = 1;
    mh.msg_control    = cbuf;
    mh.msg_controllen = sizeof(cbuf);

    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type  = SCM_RIGHTS;
    cm->cmsg_len   = CMSG_LEN(sizeof(int) * TVA_HANDOFF_FDS);
    memcpy(CMSG_DATA(cm), fds, sizeof(int) * TVA_HANDOFF_FDS);
    mh.msg_controllen = cm->cmsg_len;

    return (sendmsg(sock, &mh, 0) == (ssize_t)sizeof(*meta)) ? 0 : -1;
}

int tva_recv_handoff(int sock, int fds_out[TVA_HANDOFF_FDS],
                     struct tva_handoff_meta *meta)
{
    if (sock < 0 || !fds_out || !meta)
        return -1;

    int fds[TVA_HANDOFF_FDS];
    for (int i = 0; i < TVA_HANDOFF_FDS; i++)
        fds[i] = -1;

    struct iovec io = { .iov_base = meta, .iov_len = sizeof(*meta) };
    char cbuf[CMSG_SPACE(sizeof(int) * TVA_HANDOFF_FDS)];
    memset(cbuf, 0, sizeof(cbuf));

    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov    = &io;
    mh.msg_iovlen = 1;
    mh.msg_control    = cbuf;
    mh.msg_controllen = sizeof(cbuf);

    if (recvmsg(sock, &mh, 0) != (ssize_t)sizeof(*meta))
        return -1;

    int got = 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm;
         cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t pay = cm->cmsg_len - CMSG_LEN(0);
            if (pay > sizeof(int) * TVA_HANDOFF_FDS)
                pay = sizeof(int) * TVA_HANDOFF_FDS;
            memcpy(fds, CMSG_DATA(cm), pay);
            got = (int)(pay / sizeof(int));
            break;
        }
    }
    /* An uplink-less session legitimately sends only two fds. */
    if (got < 2) {
        for (int i = 0; i < TVA_HANDOFF_FDS; i++)
            if (fds[i] >= 0) close(fds[i]);
        return -1;
    }
    if (got == 2)
        fds[2] = -1;      /* no uplink ring */

    if (fds[0] < 0) {
        for (int i = 0; i < TVA_HANDOFF_FDS; i++)
            if (fds[i] >= 0) close(fds[i]);
        return -1;
    }

    for (int i = 0; i < TVA_HANDOFF_FDS; i++)
        fds_out[i] = fds[i];
    return 0;
}

/* ------------------------------------------------------------ selftest -- */
int tva_selftest(void)
{
    int rc = 0;
    if (sizeof(struct tva_slot) != TVA_SLOT_HDR) rc = -1;
    if (sizeof(struct tva_ctl) > TVA_CTRL_BYTES) rc = -1;

    struct tva_cfg cfg = {
        .slot_size = 4096, .nslots = 8,
        .up_slot_size = 1024, .up_nslots = 4,
    };
    uint32_t stride[TVA_MAX_RINGS];
    uint64_t map = 0;
    if (tva_layout_compute(&cfg, stride, &map) < 0)
        rc = -1;

    tva_channel *ch = NULL;
    if (tva_create(&cfg, &ch) == 0) {
        /* server role: produces DOWN, consumes UP */
        if (!tva_can_produce(ch, TVA_RING_DOWN) ||
            !tva_can_consume(ch, TVA_RING_UP) ||
            tva_can_produce(ch, TVA_RING_UP) ||
            tva_can_consume(ch, TVA_RING_DOWN))
            rc = -1;

        for (uint64_t i = 0; i < 100 && rc == 0; i++) {
            uint64_t pos = 0;
            void *p = tva_produce_begin(ch, TVA_RING_DOWN, 128, &pos, 10);
            if (!p) { rc = -1; break; }
            memset(p, (int)(i & 0xff), 128);
            if (tva_produce_commit(ch, TVA_RING_DOWN, p, 128, pos) < 0) { rc = -1; break; }

            size_t len = 0;
            uint64_t cpos = 0;
            const void *q = tva_peek(ch, TVA_RING_DOWN, &len, &cpos, 10);
            if (!q || len != 128 || q != p) { rc = -1; break; }
            if (tva_release(ch, TVA_RING_DOWN, q, cpos) < 0) { rc = -1; break; }
        }
        tva_close(ch);
    }
    return rc;
}
