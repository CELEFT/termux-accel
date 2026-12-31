/*
 * acceld - the termux-accel daemon (protocol v2)
 *
 * SPDX-License-Identifier: MIT
 *
 * Termux side.  Listens on a path-based Unix socket, accepts a client from a
 * shared-tmp container, sizes the ring pair to the client's request, replies
 * with what it actually granted, hands over memfd + both eventfds in ONE
 * SCM_RIGHTS message, then runs the session:
 *
 *   downlink ring : daemon produces results (frames / inference outputs)
 *   uplink ring   : client submits work    (bitstreams / inference inputs)
 *
 * The client never opens a device and never issues an ioctl.  It receives an
 * already-mapped buffer and reads it.  That is the contract, and it is what
 * makes a proot container - which pays a ptrace trap on every path-bearing
 * syscall - a viable place to run this.
 *
 * Lifecycle notes, each bought with a bug somewhere:
 *
 *   - Single instance via flock, never a connect() probe: a probe can hang
 *     the new process on a full backlog, can be fooled by EAGAIN, and pokes
 *     the live instance.  flock touches nothing and the kernel releases it
 *     even on SIGKILL, so no stale "occupied" state survives.  The lock fd is
 *     deliberately never closed - holding it IS holding the lock.
 *
 *   - SIGTERM must wake a select().  A handler may not do real work, so it
 *     writes one byte to a self-pipe that select() watches.
 *
 *   - The socket directory is 01777: the file mode alone is not enough, a
 *     container process needs search permission on the containing directory,
 *     and the sticky bit stops one user from removing another's socket.
 *
 *   - accept() errors are classified.  Connection-level failures must never
 *     take the daemon down; only process-level ones (fd exhaustion) justify
 *     exiting, because a retry loop there becomes a busy-wait.
 *
 * Usage: acceld [-v|-q] [-t] [--sock <path|dir>] [--synthetic-frames N]
 *               [--require-uplink] [--list-backends] [--print-endpoint] [-h]
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel.h"
#include "accel_cfg.h"
#include "accel_dmabuf.h"
#include "tva.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------- constants */
#define ACCEL_SOCK_NAME   "termux-accel.sock"
#define ACCEL_DIR_NAME    "termux-accel"
#define ACCEL_DEFAULT_DIR "/data/data/com.termux/files/usr/tmp"

#define MAX_CLIENTS       8
#define SESS_SOCK_BUF     (4 * 1024 * 1024)
/* How long a session may make no progress before the daemon ends it.
 *
 * Measured 2026-09-30: this was 3000, and it killed live sessions.  A VA-API
 * client legitimately blocks in vaSyncSurface() while a hardware codec works on
 * a frame, and a slow keyframe on a busy device can exceed three seconds - at
 * which point the daemon tore the session down, every following submission
 * went into a ring nobody read, and the client saw "operation failed" with no
 * hint that its session had been reaped.
 *
 * The timeout is only a BACKSTOP: a peer that actually goes away is already
 * detected by peer_closed() below, immediately and reliably.  So this can
 * afford to be generous, and 30 s is still far below any real leak. */
#define IDLE_END_MS      30000
#define SESSION_JOIN_MS   5000
#define PRODUCE_SLICE_MS  20      /* how long one produce attempt waits */

/* ------------------------------------------------------------------- log */
static int log_level = 1;
static int log_stamp = 0;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

static void log_prefix(void)
{
    if (!log_stamp)
        return;
    struct timeval tv;
    struct tm tm;
    if (gettimeofday(&tv, NULL) == 0 && localtime_r(&tv.tv_sec, &tm))
        fprintf(stderr, "[%02d-%02d %02d:%02d:%02d.%03ld] ",
                tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                (long)(tv.tv_usec / 1000));
    else
        fputs("[-- -- --:--:--.---] ", stderr);
}

static void dlog(int lvl, const char *fmt, ...)
{
    if (lvl > log_level)
        return;
    pthread_mutex_lock(&log_lock);
    va_list ap;
    va_start(ap, fmt);
    log_prefix();
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    if (lvl <= 1)
        fflush(stderr);
    pthread_mutex_unlock(&log_lock);
}

/* --------------------------------------------------------- exit control */
static volatile sig_atomic_t g_running = 1;
static int g_wake[2] = { -1, -1 };

static void on_signal(int s)
{
    (void)s;
    g_running = 0;
    if (g_wake[1] >= 0) {
        ssize_t r = write(g_wake[1], "x", 1);
        (void)r;
    }
}

/* ------------------------------------------------------- session counter */
static int g_clients = 0;
static pthread_mutex_t g_clients_lock = PTHREAD_MUTEX_INITIALIZER;

static void client_release(void)
{
    pthread_mutex_lock(&g_clients_lock);
    g_clients--;
    pthread_mutex_unlock(&g_clients_lock);
}

/* --------------------------------------------------------- endpoint info */
static uint64_t g_ep_dev = 0, g_ep_ino = 0;

/* --require-uplink: refuse sessions that bring no uplink ring.  Useful when
 * every registered backend is input-driven, because such a session would sit
 * idle and look like a hang rather than like a misconfiguration. */
static int g_require_uplink = 0;

static void endpoint_probe(const char *path)
{
    struct stat st;
    if (path && stat(path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        g_ep_dev = (uint64_t)st.st_dev;
        g_ep_ino = (uint64_t)st.st_ino;
    }
}

/* ---------------------------------------------------------------- io ---- */
static int recv_all(int fd, void *b, size_t len)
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

static int send_all(int fd, const void *b, size_t len)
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

/* A consumer that took what it needed and closed is a normal shutdown, not a
 * fault; classifying it correctly keeps the log readable. */
static int peer_closed(int fd)
{
    char c;
    ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0)
        return 1;
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        return 1;
    return 0;
}

/* ---------------------------------------------------------------- session */
typedef struct {
    int         fd;
    int         id;
    tva_channel *ch;
    uint64_t    frames;
    uint64_t    bytes;
    uint64_t    submissions;
    uint64_t    seq;
    int         synthetic_limit;
    const accel_backend_ops_t *ops;
    void       *ctx;
    uint8_t     ctl_buf[sizeof(struct tva_ctl_alloc_req)];
    size_t      ctl_have;
    int         have_uplink;
    volatile sig_atomic_t stop;
} session_t;

/*
 * Drain the uplink ring.  Each submission becomes one task and, on the
 * downlink, one result that carries the submission's seq.  Returns the number
 * of submissions handled, or -1 when the peer is gone.
 *
 * Why this is a separate function: the daemon must not block on the uplink
 * when the client has none, and must not starve the downlink while input is
 * flowing.  Bounding the batch keeps the two directions fair.
 */
static int pump_uplink(session_t *s, int max_work)
{
    int done = 0;
    while (done < max_work && g_running && !s->stop) {
        size_t in_len = 0;
        uint64_t in_pos = 0;
        const void *in = tva_peek(s->ch, TVA_RING_UP, &in_len, &in_pos, 0);
        if (!in)
            break;

        /* A submission must at least carry a frame header so its seq is
         * meaningful; anything shorter is a protocol error, not data. */
        uint64_t seq = 0;
        if (in_len >= sizeof(struct accel_frame_hdr)) {
            struct accel_frame_hdr ih;
            memcpy(&ih, in, sizeof(ih));
            if (ih.magic == ACCEL_FRAME_MAGIC)
                seq = ih.seq;
        }
        if (!seq)
            seq = ++s->seq;      /* tolerate a raw submission; assign an id */

        /* Claim a downlink slot speculatively.  Closing it costs nothing:
         * produce_begin does NOT advance the ring, only commit does, so an
         * unused slot is handed straight back to the next caller. */
        uint64_t out_pos = 0;
        size_t out_cap = (size_t)tva_ring_of(s->ch, TVA_RING_DOWN)->slot_size;
        void *slot = tva_produce_begin(s->ch, TVA_RING_DOWN, out_cap,
                                       &out_pos, PRODUCE_SLICE_MS);
        if (!slot) {
            /* No room downstream: leave the submission in place and retry
             * once the consumer releases something.  Dropping it here would
             * silently lose input and corrupt the following frames. */
            break;
        }

        accel_task_t task;
        memset(&task, 0, sizeof(task));
        task.out        = slot;
        task.out_cap    = out_cap;
        task.in         = in;
        task.in_len     = in_len;
        task.seq        = seq;
        task.timeout_ms = 1000;

        if (s->ops->execute(s->ctx, &task) < 0) {
            dlog(1, "[%d] backend %s execute failed on submission %llu",
                 s->id, s->ops->name, (unsigned long long)seq);
            /* The backend failed on this submission.  Release it so the
             * session can make progress rather than replaying a unit the
             * backend has already rejected. */
            tva_release(s->ch, TVA_RING_UP, in, in_pos);
            s->stop = 1;
            break;
        }

        if (task.flags & ACCEL_TF_PRODUCED) {
            tva_produce_commit(s->ch, TVA_RING_DOWN, slot, task.out_len,
                               out_pos);
            s->frames++;
            s->bytes += task.out_len;
            done++;
        }
        /* else: nothing committed, the slot was never advanced - correct. */

        if (task.flags & ACCEL_TF_ACCEPTED) {
            tva_release(s->ch, TVA_RING_UP, in, in_pos);
            s->submissions++;
            done++;
        } else {
            /* Codec input buffers are full.  That is backpressure, not an
             * error: leave the unit where it is and let the caller come back
             * after the codec has drained.  Breaking here rather than
             * spinning keeps the downlink alive meanwhile. */
            break;
        }
        if (seq >= s->seq)
            s->seq = seq;
    }
    return done;
}

/*
 * Drain whatever the backend has finished, without feeding it anything.
 * Required for real backends: MediaCodec emits frames on its own schedule,
 * and a decoder with B-frames or a slow codec loop can hold several frames
 * before releasing the first.  Without this the serve loop would only ever
 * see output when a submission happened to complete synchronously.
 */
static int pump_drain(session_t *s, int max_work)
{
    /* A backend with no asynchronous output has nothing to drain, and asking
     * anyway is what produced phantom frames before this check existed. */
    if (!s->ops->poll_output)
        return 0;

    int done = 0;
    while (done < max_work && g_running && !s->stop) {
        uint64_t out_pos = 0;
        size_t out_cap = (size_t)tva_ring_of(s->ch, TVA_RING_DOWN)->slot_size;
        void *slot = tva_produce_begin(s->ch, TVA_RING_DOWN, out_cap,
                                       &out_pos, PRODUCE_SLICE_MS);
        if (!slot)
            break;

        accel_task_t task;
        memset(&task, 0, sizeof(task));
        task.out        = slot;
        task.out_cap    = out_cap;
        task.in         = NULL;
        task.timeout_ms = 0;

        if (s->ops->poll_output(s->ctx, &task) < 0) {
            dlog(1, "[%d] backend %s poll_output failed", s->id, s->ops->name);
            s->stop = 1;
            break;
        }
        if (!(task.flags & ACCEL_TF_PRODUCED))
            break;                    /* nothing pending; slot not advanced */

        tva_produce_commit(s->ch, TVA_RING_DOWN, slot, task.out_len, out_pos);
        s->frames++;
        s->bytes += task.out_len;
        done++;
    }
    return done;
}

/* Synthesise work when the client is not feeding us: this is the link-health
 * path, and it is what lets a session with no uplink still be verified. */
static int pump_synthetic(session_t *s)
{
    uint64_t pos = 0;
    size_t cap = (size_t)tva_ring_of(s->ch, TVA_RING_DOWN)->slot_size;
    void *slot = tva_produce_begin(s->ch, TVA_RING_DOWN, cap, &pos,
                                   PRODUCE_SLICE_MS);
    if (!slot)
        return 0;

    accel_task_t task;
    memset(&task, 0, sizeof(task));
    task.out        = slot;
    task.out_cap    = cap;
    task.in         = NULL;          /* generator: needs no submission */
    task.seq        = ++s->seq;
    task.timeout_ms = 1000;

    if (s->ops->execute(s->ctx, &task) < 0)
        return -1;
    if (!(task.flags & ACCEL_TF_PRODUCED))
        return 0;                    /* slot not advanced; nothing to do */

    tva_produce_commit(s->ch, TVA_RING_DOWN, slot, task.out_len, pos);
    s->frames++;
    s->bytes += task.out_len;
    return 1;
}

/* --------------------------------------------------- control-plane requests
 *
 * A client that negotiated ACCEL_CAP_DMABUF may ask for dma-buf-backed
 * surfaces over the same session socket after the handshake.  The request is
 * a fixed 32-byte struct; the reply carries the response struct and the fds
 * in one SCM_RIGHTS message.  This is setup-time only, never hot path. */
static int ctl_handle_req(session_t *s, const struct tva_ctl_alloc_req *req)
{
    struct tva_ctl_alloc_resp resp;
    memset(&resp, 0, sizeof(resp));
    resp.magic = TVA_CTL_MAGIC;
    resp.status = 1;
    int fds[TVA_CTL_MAX_FDS];
    uint32_t n = 0;

    if (req->magic != TVA_CTL_MAGIC || req->op != TVA_CTL_OP_ALLOC ||
        req->count == 0 || req->count > TVA_CTL_MAX_FDS ||
        req->fourcc != 0x3231564eu || req->width < 2 || req->height < 2 ||
        (req->width & 1u) || (req->height & 1u) ||
        !accel_dmabuf_available())
        goto reply;

    for (; n < req->count; n++) {
        struct tva_ctl_alloc_resp one;
        int fd = -1;
        int rc = accel_dmabuf_alloc(req->width, req->height, req->fourcc,
                                    &one, &fd);
        if (rc < 0 || fd < 0) {
            dlog(0, "[%d] dmabuf alloc %ux%u failed: %s", s->id,
                 req->width, req->height, rc < 0 ? strerror(-rc) : "no fd");
            if (fd >= 0)
                close(fd);
            for (uint32_t i = 0; i < n; i++)
                close(fds[i]);
            n = 0;
            goto reply;
        }
        if (n == 0) {
            resp.stride    = one.stride;
            resp.uv_offset = one.uv_offset;
            resp.size      = one.size;
            resp.alloc_h   = one.alloc_h;
        }
        fds[n] = fd;
    }
    resp.status = 0;
    resp.count = n;

reply:
    if (accel_dmabuf_send_resp(s->fd, &resp, fds, n) < 0) {
        for (uint32_t i = 0; i < n; i++)
            close(fds[i]);
        return -1;
    }
    for (uint32_t i = 0; i < n; i++)
        close(fds[i]);
    if (resp.status == 0)
        dlog(1, "[%d] dmabuf alloc %ux%u x%u -> stride=%u uv=%u size=%u",
             s->id, req->width, req->height, n, resp.stride, resp.uv_offset,
             resp.size);
    return 0;
}

static int ctl_service(session_t *s)
{
    for (;;) {
        if (s->ctl_have >= sizeof(struct tva_ctl_alloc_req)) {
            struct tva_ctl_alloc_req req;
            memcpy(&req, s->ctl_buf, sizeof(req));
            s->ctl_have = 0;
            if (ctl_handle_req(s, &req) < 0)
                return -1;
            continue;                   /* another request may be queued */
        }
        size_t want = sizeof(struct tva_ctl_alloc_req) - s->ctl_have;
        ssize_t r = recv(s->fd, s->ctl_buf + s->ctl_have, want, MSG_DONTWAIT);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            return -1;
        }
        if (r == 0)
            return 0;                   /* EOF; the main loop notices */
        s->ctl_have += (size_t)r;
    }
}

static void *session_thread(void *arg)
{
    session_t *s = arg;

    /* ---- 1. the client's request --------------------------------------
     *
     * Read the fixed v1 prefix FIRST, never the whole v2 struct.  A v1 client
     * sends 32 bytes and will never send more; reading sizeof(accel_hello)
     * unconditionally would block on a socket that has nothing further to
     * give - a hang that looks like "the daemon accepted my connection and
     * then did nothing", which is the worst possible failure shape.
     *
     * Only once the version is known do we read the extension. */
    struct accel_hello hello;
    memset(&hello, 0, sizeof(hello));
    if (recv_all(s->fd, &hello.v1, sizeof(hello.v1)) < 0) {
        dlog(1, "[%d] client vanished before hello", s->id);
        goto out;
    }

    if (hello.v1.version >= 2) {
        uint8_t *ext = (uint8_t *)&hello + sizeof(hello.v1);
        size_t ext_len = sizeof(hello) - sizeof(hello.v1);
        if (recv_all(s->fd, ext, ext_len) < 0) {
            dlog(1, "[%d] v%u client did not finish the hello extension",
                 s->id, hello.v1.version);
            goto out;
        }
    } else {
        dlog(1, "[%d] v%u client: no uplink fields in this hello",
             s->id, hello.v1.version);
    }

    uint32_t ver = 0;
    const char *why = "?";
    uint32_t st = accel_hello_check(&hello, &ver, &why);
    if (st != ACCEL_ST_OK) {
        dlog(0, "[%d] rejected hello: %s", s->id, why);
        struct accel_reply bad;
        accel_reply_fill(&bad, st, ACCEL_HELLO_VERSION_MAX, NULL, 0, 0, 0, 0,
                         hello.v1.token);
        send_all(s->fd, &bad, sizeof(bad));
        goto out;
    }

    /* ---- 2. backend ---------------------------------------------------- */
    accel_device_t dev = (accel_device_t)hello.v1.device;
    const char *how = "?";
    s->ops = accel_backend_select_ex(dev, &how);
    if (!s->ops) {
        dlog(0, "[%d] no backend registered at all", s->id);
        st = ACCEL_ST_NO_BACKEND;
        goto refuse;
    }

    /* A backend that requires input cannot serve a client that offers none:
     * the session would sit idle forever and look like a hang.  Refuse it
     * up front with a reason the client can print. */
    uint32_t up_slots   = (ver >= 2) ? (uint32_t)hello.want_up_slots : 0;
    uint64_t up_slot_sz = (ver >= 2) ? hello.want_up_slot_size : 0;
    if (up_slots == 0 && (g_require_uplink || s->ops->needs_input)) {
        dlog(1, "[%d] backend %s needs input but the client offered no uplink",
             s->id, s->ops->name);
        why = "backend requires an uplink ring; set want_up_slots";
        st = ACCEL_ST_BAD_GEOM;
        goto refuse;
    }

    char envname[64];
    accel_backend_env_name(dev, envname, sizeof(envname));
    dlog(1, "[%d] hello: v%u/%u device=%s down=%u x %llu up=%u x %llu "
            "backend=%s (%s via %s)",
         s->id, ver, ACCEL_HELLO_VERSION_MAX, accel_device_name(dev),
         hello.v1.want_slots, (unsigned long long)hello.v1.want_slot_size,
         up_slots, (unsigned long long)up_slot_sz,
         s->ops->name, envname, how);

    if (s->ops->init && s->ops->init() < 0) {
        dlog(0, "[%d] backend %s init failed", s->id, s->ops->name);
        why = "backend init failed";
        st = ACCEL_ST_INTERNAL;
        goto refuse;
    }
    if (s->ops->context_create &&
        s->ops->context_create(&s->ctx, &hello) < 0) {
        dlog(0, "[%d] backend %s context_create failed", s->id, s->ops->name);
        why = "backend context creation failed";
        st = ACCEL_ST_INTERNAL;
        goto refuse;
    }

    /* ---- 3. pool ------------------------------------------------------- */
    struct tva_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.slot_size      = hello.v1.want_slot_size;
    cfg.nslots         = hello.v1.want_slots;
    cfg.up_slot_size   = up_slot_sz;
    cfg.up_nslots      = up_slots;

    if (tva_create(&cfg, &s->ch) < 0) {
        dlog(0, "[%d] tva_create failed (down %u x %llu, up %u x %llu)",
             s->id, cfg.nslots, (unsigned long long)cfg.slot_size,
             cfg.up_nslots, (unsigned long long)cfg.up_slot_size);
        why = "pool allocation failed";
        st = ACCEL_ST_INTERNAL;
        goto refuse;
    }
    s->have_uplink = up_slots > 0;

    /* ---- 4. answer, then hand over the fds ----------------------------- */
    struct accel_reply reply;
    accel_reply_fill(&reply, ACCEL_ST_OK, ver, s->ops,
                     cfg.nslots, cfg.slot_size,
                     cfg.up_nslots, cfg.up_slot_size, hello.v1.token);
    if (accel_dmabuf_available())
        reply.caps |= ACCEL_CAP_DMABUF;
    if (send_all(s->fd, &reply, sizeof(reply)) < 0)
        goto out;
    if (reply.backend_len &&
        send_all(s->fd, s->ops->name, reply.backend_len) < 0)
        goto out;

    int fds[TVA_HANDOFF_FDS];
    tva_channel_fds(s->ch, &fds[0], &fds[1], &fds[2]);
    if (fds[2] < 0)
        fds[2] = fds[1];   /* duplicate is harmless; client ignores ring 1 */

    struct tva_handoff_meta meta;
    memset(&meta, 0, sizeof(meta));
    meta.slot_size    = cfg.slot_size;
    meta.map_size     = tva_ctl_of(s->ch)->map_size;
    meta.nslots       = cfg.nslots;
    meta.version      = TVA_VERSION;
    meta.token        = hello.v1.token;
    meta.ep_dev       = g_ep_dev;
    meta.ep_ino       = g_ep_ino;
    meta.up_slot_size = cfg.up_slot_size;
    meta.up_nslots    = cfg.up_nslots;

    if (tva_send_handoff(s->fd, fds, &meta) < 0) {
        dlog(1, "[%d] handoff failed (client gone before mapping?)", s->id);
        goto out;
    }
    dlog(1, "[%d] handoff ok: down %u x %llu, up %u x %llu, map %llu B, "
            "ep %llu:%llu",
         s->id, cfg.nslots, (unsigned long long)cfg.slot_size,
         cfg.up_nslots, (unsigned long long)cfg.up_slot_size,
         (unsigned long long)meta.map_size,
         (unsigned long long)g_ep_dev, (unsigned long long)g_ep_ino);

    /* ---- 5. serve ------------------------------------------------------ */
    int idle_ms = 0;
    while (g_running && !s->stop) {
        int did = 0;

        if (ctl_service(s) < 0)
            break;

        /* Test flag: end the session once this many results exist.  Checked
         * here rather than inside a pump, because results now arrive from
         * three places (uplink completion, the drain path, the generator)
         * and a per-pump check would miss two of them. */
        if (s->synthetic_limit &&
            (int64_t)s->frames >= s->synthetic_limit) {
            dlog(2, "[%d] result limit (%d) reached", s->id,
                 s->synthetic_limit);
            break;
        }

        /* Order matters, and it is not this order in the naive version.
         *
         * A real backend is a pipeline: submit, then collect later.  If we
         * only submitted, frames would pile up inside MediaCodec and never
         * reach the consumer until the codec's own buffers filled and it
         * stalled - which looks exactly like a hang.  So every pass both
         * feeds and drains. */
        if (s->have_uplink) {
            int n = pump_uplink(s, 8);
            if (n < 0)
                break;
            did += n;
        }

        /* Collect whatever the backend finished on its own schedule. */
        {
            int n = pump_drain(s, 8);
            if (n < 0)
                break;
            did += n;
        }

        /* Synthetic generation is for sessions WITHOUT an uplink.  A session
         * that has one is input-driven, and manufacturing extra frames there
         * actively harms diagnosis: the client cannot tell its own echoes
         * from unsolicited output, and a working round-trip looks identical
         * to a broken one that happens to be fed by the generator. */
        if (!did && !s->have_uplink)
            did = pump_synthetic(s) > 0 ? 1 : 0;

        if (did) {
            idle_ms = 0;
            continue;
        }

        /* Nothing to do: wait for either a submission (uplink) or room to
         * appear (downlink), whichever this session actually uses. */
        int ring = s->have_uplink ? TVA_RING_UP : TVA_RING_DOWN;
        tva_wait(s->ch, ring, 50);

        /* A dma-buf control request arrives on the socket, not the ring, so
         * service it right after the wait as well: this bounds its latency
         * to one 50 ms poll period without putting it on the hot path. */
        if (ctl_service(s) < 0)
            break;

        if (peer_closed(s->fd)) {
            dlog(2, "[%d] peer closed (normal end of session)", s->id);
            break;
        }
        idle_ms += 50;
        if (idle_ms >= IDLE_END_MS) {
            dlog(1, "[%d] no progress for %d ms, ending session",
                 s->id, idle_ms);
            break;
        }
    }

    if (s->ops->sync)
        s->ops->sync(s->ctx, 0);

out:
    /* Experimental UMM: drop every UBO reference owned by this client and let
     * the linked mk backend release its client-side resources.  Runs on both
     * the normal and the refuse path. */
    {
        int dropped = accel_umm_client_cleanup((uint32_t)s->id);
        if (dropped > 0)
            dlog(1, "[%d] umm released %d UBO reference(s) on disconnect",
                 s->id, dropped);
    }
    if (s->ops && s->ops->mk && s->ops->mk->cleanup_client)
        s->ops->mk->cleanup_client(s->ctx, (uint32_t)s->id);

    if (s->ops && s->ops->context_destroy)
        s->ops->context_destroy(s->ctx);

    if (s->ch) {
        struct tva_ctl *ctl = tva_ctl_of(s->ch);
        /* Let the consumer drain the tail before the mapping goes away. */
        for (int i = 0; i < 200; i++) {
            if (__atomic_load_n(&ctl->total_consumed, __ATOMIC_RELAXED)
                    >= s->frames)
                break;
            if (peer_closed(s->fd))
                break;
            tva_sleep_ns(1000000);
        }
        struct tva_ring_desc *down = tva_ring_of(s->ch, TVA_RING_DOWN);
        struct tva_ring_desc *up   = tva_ring_of(s->ch, TVA_RING_UP);
        dlog(1, "[%d] session end: %llu results (%llu B), %llu submissions; "
                "down starved=%llums blocked=%llums; up starved=%llums "
                "blocked=%llums",
             s->id, (unsigned long long)s->frames,
             (unsigned long long)s->bytes,
             (unsigned long long)s->submissions,
             (unsigned long long)(down ? down->starved_ns / 1000000ull : 0),
             (unsigned long long)(down ? down->blocked_ns / 1000000ull : 0),
             (unsigned long long)(up ? up->starved_ns / 1000000ull : 0),
             (unsigned long long)(up ? up->blocked_ns / 1000000ull : 0));
        tva_close(s->ch);
    }

    if (s->fd >= 0)
        close(s->fd);
    free(s);
    client_release();
    return NULL;

refuse:
    {
        struct accel_reply bad;
        accel_reply_fill(&bad, st, ver, NULL, 0, 0, 0, 0, hello.v1.token);
        send_all(s->fd, &bad, sizeof(bad));
        if (why && *why)
            send_all(s->fd, why, strlen(why));
    }
    if (s->ops && s->ops->context_destroy)
        s->ops->context_destroy(s->ctx);
    goto out;
}

/* ------------------------------------------------------------ path setup */
static const char *resolve_socket_path(char *buf, size_t cap)
{
    const char *env_sock = getenv("TERMUX_ACCEL_SOCKET");
    if (env_sock && *env_sock)
        return env_sock;

    const char *env_dir = getenv("TERMUX_ACCEL_SOCKET_DIR");
    if (env_dir && *env_dir) {
        snprintf(buf, cap, "%s/%s", env_dir, ACCEL_SOCK_NAME);
        return buf;
    }

    /* TMPDIR fallback chain.  An adb shell injects TMPDIR=/data/local/tmp,
     * which is NOT what we want, so treat that value as unset. */
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp || !strcmp(tmp, "/data/local/tmp")) {
        struct stat st;
        if (stat("/tmp", &st) == 0 && S_ISDIR(st.st_mode))
            tmp = "/tmp";
        else
            tmp = ACCEL_DEFAULT_DIR;
    }
    snprintf(buf, cap, "%s/%s/%s", tmp, ACCEL_DIR_NAME, ACCEL_SOCK_NAME);
    return buf;
}

static int ensure_parent_dirs(const char *path)
{
    char buf[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(buf))
        return -1;
    memcpy(buf, path, len + 1);
    while (len > 1 && buf[len - 1] == '/')
        buf[--len] = '\0';

    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0755) < 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    return 0;
}

static int make_parent_shared(const char *sock_path)
{
    char parent[512];
    size_t len = strlen(sock_path);
    if (len == 0 || len >= sizeof(parent))
        return -1;
    memcpy(parent, sock_path, len + 1);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent)
        return 0;
    *slash = '\0';
    return chmod(parent, 01777);
}

/* ---------------------------------------------------------------- config */
/* Parsed once at startup; see doc/CONFIG-DESIGN.md.  Config values are only
 * defaults: CLI flags and non-empty environment variables still win. */
static accel_cfg_t g_cfg;

static const accel_backend_ops_t *cfg_auto_backend(accel_device_t dev)
{
    /* "auto" skips the synthetic fallback so a compiled-in hardware backend
     * is selected without any environment variable. */
    for (int k = 0; k < accel_backend_count(); k++) {
        const accel_backend_ops_t *o = accel_backend_at(k);
        if (o->device == dev && strcmp(o->name, "null") != 0)
            return o;
    }
    return NULL;
}

static void cfg_apply(void)
{
    log_level = g_cfg.log_level;
    log_stamp = g_cfg.log_timestamp;

    if (g_cfg.trace)
        setenv("TVA_MC_TRACE", "1", 0);   /* env keeps precedence */

    for (int d = 0; d < ACCEL_DEVICE_MAX; d++) {
        char en[64];
        accel_backend_env_name((accel_device_t)d, en, sizeof(en));
        const char *envv = getenv(en);
        if (envv && *envv)
            continue;                       /* environment request wins */
        const char *want = g_cfg.backend[d];
        if (!want || !*want)
            continue;
        if (!strcmp(want, "auto")) {
            const accel_backend_ops_t *o = cfg_auto_backend((accel_device_t)d);
            if (o)
                setenv(en, o->name, 0);
        } else {
            setenv(en, want, 0);
        }
    }
}

static const char *const dev_cfg_names[ACCEL_DEVICE_MAX] = {
    [ACCEL_VDEC] = "vdec", [ACCEL_VENC] = "venc",
    [ACCEL_NPU] = "npu", [ACCEL_GPU] = "gpu", [ACCEL_CL] = "cl",
};

/* CLI > environment > config file > built-in default, for the socket path. */
static const char *effective_socket(const char *sock_arg, char *buf,
                                    size_t cap)
{
    if (sock_arg && *sock_arg)
        return sock_arg;
    const char *es = getenv("TERMUX_ACCEL_SOCKET");
    const char *ed = getenv("TERMUX_ACCEL_SOCKET_DIR");
    if ((es && *es) || (ed && *ed))
        return resolve_socket_path(buf, cap);
    if (g_cfg.socket[0])
        return g_cfg.socket;
    return resolve_socket_path(buf, cap);
}

/* ---------------------------------------------------------------- usage */
static void usage(const char *p)
{
    printf(
"Usage: %s [options]\n"
"  --sock <path|dir>      Socket endpoint.  A directory receives the fixed\n"
"                         name %s; a path ending in .sock is used as a\n"
"                         single file (its inode changes on restart).\n"
"  --synthetic-frames N   Produce at most N synthetic results per session\n"
"                         (0 = until the peer leaves; default 0).\n"
"  --require-uplink       Refuse sessions that offer no uplink ring.\n"
"  --list-backends        Print the backend registry and exit.\n"
"  --print-endpoint       Print the resolved socket path and exit.\n"
"  --umm-stats            Print the experimental UMM counters and exit.\n"
"  --config <path>        Configuration file (see scripts/acceld.conf.example).\n"
"  --print-config         Print the effective configuration and exit.\n"
"  --check-config         Validate the configuration file and exit.\n"
"  -v / -q                Debug / errors-only logging (default: info).\n"
"  -t                     Timestamp every log line.\n"
"  -h                     This help.\n"
"\n"
"Endpoint resolution order:\n"
"  1. --sock argument\n"
"  2. TERMUX_ACCEL_SOCKET      (full socket file path)\n"
"  3. TERMUX_ACCEL_SOCKET_DIR  (directory; %s is appended)\n"
"  4. $TMPDIR/%s/%s\n"
"     (TMPDIR falls back to /tmp, then %s)\n"
"\n"
"Backend selection (never fatal: a software fallback is always registered):\n"
"  TERMUX_ACCEL_VDEC_BACKEND, TERMUX_ACCEL_NPU_BACKEND, ... = <name>\n"
"\n"
"Protocol: v1 (downlink only) and v2 (downlink + uplink) are both accepted;\n"
"the daemon takes the lower version.  See doc/USAGE.md.\n",
        p, ACCEL_SOCK_NAME, ACCEL_SOCK_NAME,
        ACCEL_DIR_NAME, ACCEL_SOCK_NAME, ACCEL_DEFAULT_DIR);
}

/* ----------------------------------------------------------------- main */
int main(int argc, char **argv)
{
    const char *sock_arg = NULL;
    int synthetic = 0;

    accel_register_null_backend();
    /* A real backend registers itself here when linked in; the symbol is
     * weak so the tree builds and runs with no hardware backend present. */
    extern int accel_register_mediacodec_backend(void) __attribute__((weak));
    if (accel_register_mediacodec_backend)
        accel_register_mediacodec_backend();

    /* Encode is a separate backend, not a mode of the decoder: it is selected
     * by device (ACCEL_VENC), it has its own codec instance, and the two must
     * be able to exist in the same daemon.  Registered the same weak way, so
     * a build without the NDK still links. */
    extern int accel_register_mediacodec_enc_backend(void) __attribute__((weak));
    if (accel_register_mediacodec_enc_backend)
        accel_register_mediacodec_enc_backend();

    /* ---- configuration file ------------------------------------------- */
    accel_cfg_init(&g_cfg);
    const char *cfg_arg = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--config")) {
            if (i + 1 >= argc) {
                dlog(0, "%s: --config requires a path", argv[0]);
                return 1;
            }
            cfg_arg = argv[++i];
        }
    }
    const char *env_cfg = getenv("TERMUX_ACCEL_CONFIG");
    const char *cfg_req = cfg_arg ? cfg_arg
                                  : ((env_cfg && *env_cfg) ? env_cfg : NULL);
    char cfg_path[ACCEL_CFG_PATH_MAX];
    accel_cfg_resolve_path(&g_cfg, cfg_req, cfg_path, sizeof(cfg_path));
    if (cfg_req && !cfg_path[0]) {
        dlog(0, "config path too long");
        return 1;
    }
    {
        char cfgerr[512];
        if (accel_cfg_load(&g_cfg, cfg_path, cfgerr, sizeof(cfgerr)) < 0) {
            dlog(0, "config: %s", cfgerr);
            return 1;
        }
    }
    cfg_apply();

    int print_cfg = 0, check_cfg = 0;
    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "-v")) log_level = 2;
        else if (!strcmp(argv[i], "-q")) log_level = 0;
        else if (!strcmp(argv[i], "-t")) log_stamp = 1;
        else if (!strcmp(argv[i], "--sock") && i + 1 < argc) sock_arg = argv[++i];
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) i++;
        else if (!strcmp(argv[i], "--print-config")) print_cfg = 1;
        else if (!strcmp(argv[i], "--check-config")) check_cfg = 1;
        else if (!strcmp(argv[i], "--synthetic-frames") && i + 1 < argc)
            synthetic = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--require-uplink")) {
            g_require_uplink = 1;
        }
        else if (!strcmp(argv[i], "--list-backends")) {
            printf("registered backends:\n");
            for (int k = 0; k < accel_backend_count(); k++) {
                const accel_backend_ops_t *o = accel_backend_at(k);
                printf("  %-20s device=%-5s needs_input=%d\n", o->name,
                       accel_device_name(o->device), o->needs_input);
            }
            for (int d = 0; d < ACCEL_DEVICE_MAX; d++) {
                char en[64];
                const char *how = "?";
                const accel_backend_ops_t *o =
                    accel_backend_select_ex((accel_device_t)d, &how);
                printf("  default for %-5s : %-20s (%s, via %s)\n",
                       accel_device_name((accel_device_t)d),
                       o ? o->name : "<none>",
                       accel_backend_env_name((accel_device_t)d, en, sizeof(en)),
                       how);
            }
            return 0;
        }
        else if (!strcmp(argv[i], "--print-endpoint")) {
            char b[512];
            const char *ep = effective_socket(sock_arg, b, sizeof(b));
            printf("%s\n", ep ? ep : "");
            return 0;
        }
        else if (!strcmp(argv[i], "--umm-stats")) {
            accel_umm_stats_t st;
            accel_umm_stats(&st);
            printf("umm: live=%llu created=%llu released=%llu refs=%llu "
                   "fd_dups=%llu cleanup_dropped=%llu\n",
                   (unsigned long long)st.live_objects,
                   (unsigned long long)st.total_created,
                   (unsigned long long)st.total_released,
                   (unsigned long long)st.total_refs,
                   (unsigned long long)st.total_fd_dups,
                   (unsigned long long)st.cleanup_dropped);
            return 0;
        }
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        }
        else {
            dlog(0, "unknown argument: %s", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (check_cfg) {
        if (g_cfg.loaded)
            printf("config OK: %s%s\n", g_cfg.config_path,
                   g_cfg.warnings ? " (with warnings)" : "");
        else
            printf("config OK (built-in defaults; no config file found)\n");
        return 0;
    }
    if (print_cfg) {
        char sb[512];
        const char *sp = effective_socket(sock_arg, sb, sizeof(sb));
        printf("config_file = %s\n",
               g_cfg.loaded ? g_cfg.config_path : "(none)");
        printf("socket = %s\n", sp ? sp : "");
        printf("log_file = %s\n", g_cfg.log_file[0] ? g_cfg.log_file
               : "(default: <socket dir>/termux-accel.log)");
        printf("log_level = %s\n", accel_cfg_level_name(log_level));
        printf("log_timestamp = %s\n", log_stamp ? "yes" : "no");
        printf("trace = %s\n", getenv("TVA_MC_TRACE") ? "yes" : "no");
        for (int d = 0; d < ACCEL_DEVICE_MAX; d++) {
            const accel_backend_ops_t *o =
                accel_backend_select_ex((accel_device_t)d, NULL);
            printf("backend.%s = %s\n", dev_cfg_names[d],
                   o ? o->name : "<none>");
        }
        printf("bin = %s\n", g_cfg.bin);
        printf("ld_library_path = %s\n", g_cfg.ld_library_path);
        return 0;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (pipe(g_wake) < 0) {
        dlog(0, "pipe: %s", strerror(errno));
        return 1;
    }

    char resolved[512];
    char trimmed[512];
    const char *sock_path = effective_socket(sock_arg, resolved,
                                             sizeof(resolved));
    if (!sock_path || !*sock_path) {
        dlog(0, "cannot determine the socket path (--sock, TERMUX_ACCEL_SOCKET, "
                "TERMUX_ACCEL_SOCKET_DIR, config socket or TMPDIR)");
        return 1;
    }

    {
        size_t sl = strlen(sock_path);
        while (sl > 1 && sock_path[sl - 1] == '/')
            sl--;
        if (sl >= sizeof(trimmed)) {
            dlog(0, "socket path too long");
            return 1;
        }
        memcpy(trimmed, sock_path, sl);
        trimmed[sl] = '\0';
        sock_path = trimmed;
    }

    /* A directory gets the fixed socket name inside it.  This exists because
     * bind() can only create a NEW inode, so every restart changes the
     * socket's inode, while a bind mount pins an inode.  Mounting a single
     * socket FILE therefore breaks the container on every restart; mounting
     * the DIRECTORY does not, because the directory inode is stable. */
    char in_dir[512];
    {
        struct stat dst;
        int ok = (stat(sock_path, &dst) == 0);
        if (ok && S_ISDIR(dst.st_mode)) {
            snprintf(in_dir, sizeof(in_dir), "%s/%s", sock_path, ACCEL_SOCK_NAME);
            sock_path = in_dir;
        } else if (!ok) {
            if (!strstr(sock_path, ".sock")) {
                if (mkdir(sock_path, 0755) < 0 && errno != EEXIST) {
                    dlog(0, "cannot create directory %s: %s", sock_path,
                         strerror(errno));
                    return 1;
                }
                snprintf(in_dir, sizeof(in_dir), "%s/%s", sock_path,
                         ACCEL_SOCK_NAME);
                sock_path = in_dir;
            } else if (ensure_parent_dirs(sock_path) < 0) {
                dlog(0, "cannot create parent directories of %s: %s",
                     sock_path, strerror(errno));
                return 1;
            }
        }
    }

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        dlog(0, "socket: %s", strerror(errno));
        return 1;
    }

    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(ua.sun_path)) {
        dlog(0, "socket path too long (limit %zu)", sizeof(ua.sun_path) - 1);
        close(srv);
        return 1;
    }
    strncpy(ua.sun_path, sock_path, sizeof(ua.sun_path) - 1);

    char lockpath[560];
    snprintf(lockpath, sizeof(lockpath), "%s.lock", sock_path);
    int lockfd = open(lockpath, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lockfd < 0) {
        dlog(0, "cannot open lock file %s: %s", lockpath, strerror(errno));
        close(srv);
        return 1;
    }
    if (flock(lockfd, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK)
            dlog(0, "another instance already serves %s, refusing to start",
                 sock_path);
        else
            dlog(0, "flock %s failed: %s", lockpath, strerror(errno));
        close(lockfd);
        close(srv);
        return 1;
    }

    struct stat st;
    if (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        dlog(1, "removing stale socket %s (inode changes; single-file bind "
                "mounts need a remount)", sock_path);
        unlink(sock_path);
    }

    if (bind(srv, (struct sockaddr *)&ua, sizeof(ua)) < 0) {
        dlog(0, "bind %s failed: %s", sock_path, strerror(errno));
        if (errno == EACCES)
            dlog(0, "  hint: check the SELinux context of the parent directory");
        close(srv);
        return 1;
    }
    if (chmod(sock_path, 0666) < 0)
        dlog(1, "chmod %s warning: %s", sock_path, strerror(errno));
    if (make_parent_shared(sock_path) < 0) {
        dlog(0, "cannot make the socket directory shared: %s", strerror(errno));
        close(srv);
        unlink(sock_path);
        return 1;
    }
    if (listen(srv, MAX_CLIENTS) < 0) {
        dlog(0, "listen failed: %s", strerror(errno));
        close(srv);
        unlink(sock_path);
        return 1;
    }

    /* Startup-success marker: the scripts match this exact shape. */
    dlog(1, "listening on %s", sock_path);
    endpoint_probe(sock_path);
    dlog(1, "listening endpoint: dev=%llu ino=%llu",
         (unsigned long long)g_ep_dev, (unsigned long long)g_ep_ino);
    fflush(stderr);

    int next_id = 1;
    while (g_running) {
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(srv, &rs);
        FD_SET(g_wake[0], &rs);
        int mx = srv > g_wake[0] ? srv : g_wake[0];

        int sel = select(mx + 1, &rs, NULL, NULL, NULL);
        if (sel < 0) {
            if (errno == EINTR)
                continue;
            dlog(0, "select: %s", strerror(errno));
            break;
        }
        if (FD_ISSET(g_wake[0], &rs))
            break;
        if (!FD_ISSET(srv, &rs))
            continue;

        int cli = accept(srv, NULL, NULL);
        if (cli < 0) {
            switch (errno) {
            case EINTR:
            case ECONNABORTED:
            case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
            case EWOULDBLOCK:
#endif
            case EMSGSIZE:
            case EPROTO:
            case ENOPROTOOPT:
            case EHOSTDOWN:
            case EHOSTUNREACH:
            case ENETDOWN:
            case ENETUNREACH:
            case ENONET:
            case EOPNOTSUPP:
            case ETIMEDOUT:
                dlog(1, "accept skipped one connection: %s", strerror(errno));
                continue;
            default:
                dlog(0, "accept: %s", strerror(errno));
                goto accept_done;
            }
        }

        pthread_mutex_lock(&g_clients_lock);
        int ok = (g_clients < MAX_CLIENTS);
        if (ok)
            g_clients++;
        pthread_mutex_unlock(&g_clients_lock);
        if (!ok) {
            dlog(1, "session limit %d reached, rejecting connection",
                 MAX_CLIENTS);
            close(cli);
            continue;
        }

        {
            int buf = SESS_SOCK_BUF;
            (void)setsockopt(cli, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
            (void)setsockopt(cli, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
        }

        session_t *s = calloc(1, sizeof(*s));
        if (!s) {
            dlog(0, "session allocation failed");
            close(cli);
            client_release();
            continue;
        }
        s->fd = cli;
        s->id = next_id++;
        s->synthetic_limit = synthetic;

        pthread_t th;
        if (pthread_create(&th, NULL, session_thread, s) != 0) {
            dlog(0, "cannot create session thread");
            close(cli);
            free(s);
            client_release();
            continue;
        }
        pthread_detach(th);
        dlog(1, "[%d] client connected", s->id);
    }

accept_done:
    close(srv);
    unlink(sock_path);

    for (int i = 0; i < SESSION_JOIN_MS / 100; i++) {
        pthread_mutex_lock(&g_clients_lock);
        int n = g_clients;
        pthread_mutex_unlock(&g_clients_lock);
        if (n == 0)
            break;
        usleep(100000);
    }

    dlog(1, "acceld exiting");
    return 0;
}
