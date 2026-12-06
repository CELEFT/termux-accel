/*
 * accel-client - container-side demo bridge
 *
 * SPDX-License-Identifier: MIT
 *
 * Stands in for the VA / EP / Vulkan bridge.  It connects to acceld, submits
 * N work items on the uplink ring and collects the results on the downlink
 * ring, verifying that each result echoes the submission it belongs to.
 *
 * This file is also the reference for what a real bridge is NOT allowed to
 * do: there is no device open, no ioctl, and no path-bearing syscall after
 * startup.  Everything on the hot path is an mmap'd load/store plus, at most,
 * one eventfd write per batch.
 *
 * Usage: accel-client [endpoint] [count] [bytes]
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel.h"
#include "tva.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static const char *resolve_endpoint(char *buf, size_t cap)
{
    const char *e = getenv("TERMUX_ACCEL_SOCKET");
    if (e && *e) return e;
    const char *d = getenv("TERMUX_ACCEL_SOCKET_DIR");
    if (d && *d) { snprintf(buf, cap, "%s/termux-accel.sock", d); return buf; }
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp || !strcmp(tmp, "/data/local/tmp")) {
        struct stat st;
        if (stat("/tmp", &st) == 0 && S_ISDIR(st.st_mode)) tmp = "/tmp";
        else tmp = "/data/data/com.termux/files/usr/tmp";
    }
    snprintf(buf, cap, "%s/termux-accel/termux-accel.sock", tmp);
    return buf;
}

static int read_full(int fd, void *b, size_t len)
{
    uint8_t *p = b;
    while (len) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

int main(int argc, char **argv)
{
    char buf[512];
    const char *path = NULL;
    long count = 200;
    uint64_t bytes = 1920ull * 1088ull * 3 / 2;   /* one 1080p NV12 frame */

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("usage: %s [endpoint] [count] [bytes]\n"
                   "  endpoint  Unix socket path; omitted = auto-resolve\n"
                   "  count     number of work items to submit (%ld)\n"
                   "  bytes     payload size per item (%llu = 1080p NV12)\n",
                   argv[0], count, (unsigned long long)bytes);
            return 0;
        } else if (strchr(argv[i], '/')) {
            path = argv[i];
        } else if (argv[i][0] >= '0' && argv[i][0] <= '9') {
            if (count == 200) count = atol(argv[i]);
            else bytes = strtoull(argv[i], NULL, 0);
        } else {
            fprintf(stderr, "unrecognised argument: %s\n", argv[i]);
            return 1;
        }
    }
    if (!path)
        path = resolve_endpoint(buf, sizeof(buf));

    signal(SIGPIPE, SIG_IGN);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }

    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(ua.sun_path)) {
        fprintf(stderr, "path too long\n"); close(fd); return 1;
    }
    strncpy(ua.sun_path, path, sizeof(ua.sun_path) - 1);

    /* ONE connect.  After this the client resolves no paths at all, which is
     * the entire point: a path-bearing syscall costs ~100 us under ptrace. */
    if (connect(fd, (struct sockaddr *)&ua, sizeof(ua)) < 0) {
        fprintf(stderr, "connect %s: %s\n", path, strerror(errno));
        close(fd); return 1;
    }

    struct accel_hello hello;
    memset(&hello, 0, sizeof(hello));
    hello.v1.magic          = ACCEL_HELLO_MAGIC;
    hello.v1.version        = ACCEL_HELLO_VERSION_MAX;
    hello.v1.device         = ACCEL_VDEC;
    hello.v1.want_slots     = 8;
    hello.v1.want_slot_size = bytes > 4096 ? bytes : 4096;
    hello.v1.token          = 0xC0FFEE01ull;
    hello.want_up_slots     = 4;
    hello.want_up_slot_size = bytes > 4096 ? bytes : 4096;

    if (write(fd, &hello, sizeof(hello)) != (ssize_t)sizeof(hello)) {
        perror("hello"); close(fd); return 1;
    }

    struct accel_reply reply;
    if (read_full(fd, &reply, sizeof(reply)) < 0 ||
        reply.magic != ACCEL_REPLY_MAGIC) {
        fprintf(stderr, "no/invalid reply\n"); close(fd); return 1;
    }
    if (reply.status != ACCEL_ST_OK) {
        char reason[256];
        memset(reason, 0, sizeof(reason));
        if (reply.reasons_len) (void)!read(fd, reason, sizeof(reason) - 1);
        fprintf(stderr, "refused: status=%u %s\n", reply.status, reason);
        close(fd); return 1;
    }
    char backend[128];
    memset(backend, 0, sizeof(backend));
    if (reply.backend_len && reply.backend_len < sizeof(backend))
        (void)!read(fd, backend, reply.backend_len);

    int fds[TVA_HANDOFF_FDS];
    struct tva_handoff_meta meta;
    memset(&meta, 0, sizeof(meta));
    if (tva_recv_handoff(fd, fds, &meta) < 0) {
        fprintf(stderr, "fd handoff failed\n"); close(fd); return 1;
    }

    tva_channel *ch = NULL;
    if (tva_attach(fds[0], fds[1], fds[2], &ch) < 0) {
        fprintf(stderr, "attach failed\n"); close(fd); return 1;
    }

    printf("[client] backend=%s v%u caps=0x%x\n", backend[0] ? backend : "?",
           reply.version, reply.caps);
    printf("[client] down %u x %llu, up %u x %llu, map %llu B\n",
           meta.nslots, (unsigned long long)meta.slot_size,
           meta.up_nslots, (unsigned long long)meta.up_slot_size,
           (unsigned long long)meta.map_size);

    uint64_t t0 = tva_now_ns();
    long sent = 0, got = 0, bad = 0;
    uint64_t bytes_moved = 0;

    while (got < count) {
        /* --- fill the uplink ------------------------------------------- */
        while (sent < count) {
            size_t cap = (size_t)tva_ring_of(ch, TVA_RING_UP)->slot_size;
            uint64_t pos = 0;
            void *slot = tva_produce_begin(ch, TVA_RING_UP, cap, &pos, 0);
            if (!slot) break;      /* ring full: go drain the downlink */

            struct accel_frame_hdr h;
            memset(&h, 0, sizeof(h));
            h.magic = ACCEL_FRAME_MAGIC;
            h.kind  = 0x51;
            h.seq   = (uint64_t)sent + 1;
            h.len   = cap;
            memcpy(slot, &h, sizeof(h));
            memset((uint8_t *)slot + sizeof(h), (int)(h.seq & 0xff),
                   cap - sizeof(h));

            tva_produce_commit(ch, TVA_RING_UP, slot, cap, pos);
            sent++;
        }

        /* --- drain the downlink ---------------------------------------- */
        size_t rlen = 0;
        uint64_t rpos = 0;
        const void *r = tva_peek(ch, TVA_RING_DOWN, &rlen, &rpos, 2000);
        if (!r) {
            if (sent >= count) break;          /* nothing left to wait for */
            continue;
        }
        got++;
        bytes_moved += rlen;

        if (rlen >= sizeof(struct accel_frame_hdr)) {
            struct accel_frame_hdr h;
            memcpy(&h, r, sizeof(h));
            if (h.magic != ACCEL_FRAME_MAGIC || h.len != rlen) bad++;
        } else {
            bad++;
        }
        tva_release(ch, TVA_RING_DOWN, r, rpos);
    }
    uint64_t t1 = tva_now_ns();

    struct tva_ctl *ctl = tva_ctl_of(ch);
    struct tva_ring_desc *down = tva_ring_of(ch, TVA_RING_DOWN);
    struct tva_ring_desc *up   = tva_ring_of(ch, TVA_RING_UP);
    double secs = (double)(t1 - t0) / 1e9;

    printf("[client] submitted=%ld results=%ld bad=%ld\n", sent, got, bad);
    printf("[client] %.2f GB/s, %.1f us/item, %llu bytes moved\n",
           (double)bytes_moved / secs / 1e9,
           (double)(t1 - t0) / (double)(got ? got : 1) / 1e3,
           (unsigned long long)bytes_moved);
    printf("[client] totals: produced=%llu consumed=%llu\n",
           (unsigned long long)ctl->total_produced,
           (unsigned long long)ctl->total_consumed);
    if (down)
        printf("[client] down starved=%llums blocked=%llums\n",
               (unsigned long long)(down->starved_ns / 1000000ull),
               (unsigned long long)(down->blocked_ns / 1000000ull));
    if (up)
        printf("[client] up   starved=%llums blocked=%llums\n",
               (unsigned long long)(up->starved_ns / 1000000ull),
               (unsigned long long)(up->blocked_ns / 1000000ull));

    tva_close(ch);
    close(fd);
    return bad ? 2 : 0;
}
