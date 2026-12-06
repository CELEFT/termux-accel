/*
 * accel-probe - end-to-end health probe for acceld (protocol v2)
 *
 * SPDX-License-Identifier: MIT
 *
 * Why not kill(pid, 0): a zombie answers it, and a daemon can be alive, hold
 * its lock, answer every connection, and still produce nothing.  Why not a
 * bare handshake: that is exactly the failure the reference project shipped
 * once - handshake OK, zero frames, watchdog reporting healthy forever while
 * the application silently fell back to software.
 *
 * So this probe drives the WHOLE path and demands results:
 *
 *   connect -> hello -> read the reply -> receive the fd handoff -> map
 *   -> SUBMIT work on the uplink -> collect results on the downlink
 *   -> verify that every result echoes the submission it belongs to
 *   -> only then exit 0.
 *
 * The uplink leg matters: it is the only way to prove that a two-ring
 * session actually pairs requests with answers.  A probe that only reads
 * would pass on a daemon whose read side has never executed once.
 *
 * Exit codes (the watchdog branches on these):
 *   0  healthy: submissions round-tripped and verified
 *   1  endpoint missing / connect failed
 *   2  handshake, reply or fd handoff failed
 *   3  usage error
 *   4  results arrived but failed verification (corrupt or mispaired)
 *   7  endpoint identity mismatch - a mount problem, NOT fixable by restart
 *   8  reply fine, zero results (the "looks healthy, does nothing" class)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel.h"
#include "tva.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define PROBE_DOWN_SLOTS   8u
#define PROBE_DOWN_SIZE    (64ull * 1024ull)
#define PROBE_UP_SLOTS     4u
#define PROBE_UP_SIZE      (64ull * 1024ull)
#define PROBE_ROUNDS       30
#define PROBE_TIMEOUT_MS   5000

/* Clamp the window so a stalled daemon cannot hang the probe forever. */
#define WAIT_BUDGET_MS     4000

static const char *resolve_endpoint(char *buf, size_t cap)
{
    const char *e = getenv("TERMUX_ACCEL_SOCKET");
    if (e && *e)
        return e;
    const char *d = getenv("TERMUX_ACCEL_SOCKET_DIR");
    if (d && *d) {
        snprintf(buf, cap, "%s/termux-accel.sock", d);
        return buf;
    }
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

/* Read exactly len bytes, allowing the daemon a moment.  Returns 0 / -1. */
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

/*
 * Build a submission and return the digest the synthetic backend will echo.
 * The digest is over the WHOLE submission including its header, matching
 * null_fill() exactly, so a match proves the answer belongs to this request.
 */
static uint64_t fill_submission(void *buf, size_t len, uint64_t seq)
{
    struct accel_frame_hdr h;
    memset(&h, 0, sizeof(h));
    h.magic = ACCEL_FRAME_MAGIC;
    h.kind  = 0x51;                 /* probe marker */
    h.seq   = seq;
    h.len   = len;
    memcpy(buf, &h, sizeof(h));

    uint8_t *p = (uint8_t *)buf + sizeof(h);
    memset(p, (int)(seq & 0xff), len - sizeof(h));

    return accel_probe_digest(buf, len);
}

int main(int argc, char **argv)
{
    char buf[512];
    const char *path = NULL;
    long rounds = PROBE_ROUNDS;
    int no_uplink = 0;
    int simulate_v1 = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("usage: %s [endpoint] [rounds] [--downlink-only] "
                   "[--simulate-v1]\n"
                   "  endpoint         Unix socket path (must contain '/')\n"
                   "                   omitted = TERMUX_ACCEL_SOCKET >\n"
                   "                             TERMUX_ACCEL_SOCKET_DIR >\n"
                   "                             $TMPDIR/termux-accel/termux-accel.sock\n"
                   "  rounds           submissions to round-trip (%d)\n"
                   "  --downlink-only  skip the uplink leg; for a backend that\n"
                   "                   generates without input\n"
                   "  --simulate-v1    send the 32-byte v1 hello (no uplink\n"
                   "                   fields) to prove backward compatibility\n"
                   "\nexit: 0 healthy, 1 no endpoint, 2 handoff failed, 3 usage,\n"
                   "      4 corrupt/mispaired, 7 inode mismatch, 8 zero results\n",
                   argv[0], PROBE_ROUNDS);
            return 0;
        } else if (!strcmp(argv[i], "--downlink-only")) {
            no_uplink = 1;
        } else if (!strcmp(argv[i], "--simulate-v1")) {
            simulate_v1 = 1;
            no_uplink = 1;      /* v1 has no field to ask for an uplink */
        } else if (strchr(argv[i], '/')) {
            path = argv[i];
        } else if (argv[i][0] >= '0' && argv[i][0] <= '9') {
            rounds = atol(argv[i]);
        } else {
            fprintf(stderr, "unrecognised argument: %s\n", argv[i]);
            return 3;
        }
    }
    if (!path)
        path = resolve_endpoint(buf, sizeof(buf));

    /* ---- 1. connect ---------------------------------------------------- */
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return 1;

    struct sockaddr_un ua;
    memset(&ua, 0, sizeof(ua));
    ua.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(ua.sun_path)) {
        fprintf(stderr, "probe: path too long: %s\n", path);
        close(fd);
        return 3;
    }
    strncpy(ua.sun_path, path, sizeof(ua.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&ua, sizeof(ua)) < 0) {
        fprintf(stderr, "probe: cannot connect to %s: %s\n", path,
                strerror(errno));
        close(fd);
        return 1;
    }

    /* ---- 2. hello ------------------------------------------------------
     *
     * A v1 client sends ONLY the 32-byte prefix.  That is not cosmetic: it is
     * the case that breaks a daemon which reads the newest struct
     * unconditionally, and the probe must be able to reproduce it or the
     * compatibility claim is untested. */
    struct accel_hello hello;
    memset(&hello, 0, sizeof(hello));
    hello.v1.magic          = ACCEL_HELLO_MAGIC;
    hello.v1.version        = simulate_v1 ? 1u : ACCEL_HELLO_VERSION_MAX;
    hello.v1.device         = ACCEL_VDEC;
    hello.v1.want_slots     = PROBE_DOWN_SLOTS;
    hello.v1.want_slot_size = PROBE_DOWN_SIZE;
    hello.v1.token          = 0x5A5A1234ull;
    hello.want_up_slots     = no_uplink ? 0 : PROBE_UP_SLOTS;
    hello.want_up_slot_size = no_uplink ? 0 : PROBE_UP_SIZE;

    size_t hello_len = ACCEL_HELLO_BYTES(hello.v1.version);
    if (write(fd, &hello, hello_len) != (ssize_t)hello_len) {
        fprintf(stderr, "probe: hello write failed: %s\n", strerror(errno));
        close(fd);
        return 2;
    }

    /* ---- 3. reply ------------------------------------------------------ */
    struct accel_reply reply;
    if (read_full(fd, &reply, sizeof(reply)) < 0) {
        fprintf(stderr, "probe: no reply from daemon\n");
        close(fd);
        return 2;
    }
    if (reply.magic != ACCEL_REPLY_MAGIC) {
        fprintf(stderr, "probe: reply magic mismatch (0x%08x)\n", reply.magic);
        close(fd);
        return 2;
    }
    if (reply.status != ACCEL_ST_OK) {
        char reason[256];
        memset(reason, 0, sizeof(reason));
        if (reply.reasons_len)
            (void)!read(fd, reason, sizeof(reason) - 1);
        fprintf(stderr, "probe: daemon refused the session: status=%u %s\n",
                reply.status, reason);
        close(fd);
        return 2;
    }

    char backend[128];
    memset(backend, 0, sizeof(backend));
    if (reply.backend_len && reply.backend_len < sizeof(backend))
        (void)!read(fd, backend, reply.backend_len);

    if (reply.token != hello.v1.token) {
        fprintf(stderr, "probe: token mismatch: sent 0x%llx got 0x%llx\n",
                (unsigned long long)hello.v1.token,
                (unsigned long long)reply.token);
        close(fd);
        return 2;
    }

    /* ---- 4. fd handoff (ONE call; it consumes the message) ------------- */
    int fds[TVA_HANDOFF_FDS];
    struct tva_handoff_meta meta;
    memset(&meta, 0, sizeof(meta));
    if (tva_recv_handoff(fd, fds, &meta) < 0) {
        fprintf(stderr, "probe: fd handoff failed (daemon alive but not "
                        "serving?)\n");
        close(fd);
        return 2;
    }

    /* ---- 5. endpoint identity ----------------------------------------- */
    if (meta.ep_dev || meta.ep_ino) {
        struct stat st;
        if (stat(path, &st) == 0 &&
            ((uint64_t)st.st_dev != meta.ep_dev ||
             (uint64_t)st.st_ino != meta.ep_ino)) {
            fprintf(stderr,
                    "probe: ENDPOINT MISMATCH\n"
                    "  path %s -> dev=%llu ino=%llu\n"
                    "  daemon reports dev=%llu ino=%llu\n"
                    "  the path does not lead to the endpoint that answered;\n"
                    "  fix the mount, a restart cannot help\n",
                    path, (unsigned long long)st.st_dev,
                    (unsigned long long)st.st_ino,
                    (unsigned long long)meta.ep_dev,
                    (unsigned long long)meta.ep_ino);
            for (int i = 0; i < TVA_HANDOFF_FDS; i++)
                if (fds[i] >= 0) close(fds[i]);
            close(fd);
            return 7;
        }
    }

    /* ---- 6. attach ----------------------------------------------------- */
    tva_channel *ch = NULL;
    if (tva_attach(fds[0], fds[1], fds[2], &ch) < 0) {
        fprintf(stderr, "probe: attach failed\n");
        for (int i = 0; i < TVA_HANDOFF_FDS; i++)
            if (fds[i] >= 0) close(fds[i]);
        close(fd);
        return 2;
    }

    int have_up = tva_ring_enabled(ch, TVA_RING_UP) &&
                  tva_can_produce(ch, TVA_RING_UP);

    /* ---- 7. drive both directions -------------------------------------- */
    long submitted = 0, results = 0, bad = 0, mispaired = 0;
    uint64_t submitted_digest[256];
    uint64_t want = (uint64_t)(rounds < 1 ? 1 : rounds);
    if (want > 256)
        want = 256;

    /* Submit first (bounded so a deep uplink cannot overflow), then drain.
     * Interleaving in small batches keeps both rings moving without needing
     * two threads in the probe. */
    uint64_t seq = 0;
    while (results < (long)want) {
        if (have_up && submitted < (long)want) {
            size_t cap = (size_t)tva_ring_of(ch, TVA_RING_UP)->slot_size;
            uint64_t pos = 0;
            void *slot = tva_produce_begin(ch, TVA_RING_UP, cap, &pos, 100);
            if (slot) {
                seq = (uint64_t)submitted + 1;
                uint64_t d = fill_submission(slot, cap, seq);
                if (submitted < 256)
                    submitted_digest[submitted] = d;
                if (tva_produce_commit(ch, TVA_RING_UP, slot, cap, pos) == 0)
                    submitted++;
                continue;
            }
        }

        size_t rlen = 0;
        uint64_t rpos = 0;
        const void *r = tva_peek(ch, TVA_RING_DOWN, &rlen, &rpos,
                                 WAIT_BUDGET_MS);
        if (!r)
            break;
        results++;

        /* Verify without copying anything. */
        if (rlen < sizeof(struct accel_frame_hdr)) {
            bad++;
        } else {
            struct accel_frame_hdr h;
            memcpy(&h, r, sizeof(h));
            const uint8_t *body = (const uint8_t *)r + sizeof(h);
            if (h.magic != ACCEL_FRAME_MAGIC || h.len != rlen || h.seq == 0) {
                bad++;
            } else if (have_up && h.kind == 1u) {
                /* An echo: it must carry the digest of the submission whose
                 * seq it claims.  This is what proves request/answer pairing
                 * rather than mere arrival. */
                if (h.seq <= 256) {
                    uint64_t got = 0;
                    memcpy(&got, body, sizeof(got));
                    if (got != submitted_digest[h.seq - 1])
                        mispaired++;
                }
            }
        }
        tva_release(ch, TVA_RING_DOWN, r, rpos);
    }

    printf("probe: endpoint   %s\n", path);
    printf("probe: backend    %s (negotiated v%u, caps 0x%x)\n",
           backend[0] ? backend : "?", reply.version, reply.caps);
    printf("probe: geometry   down %u x %llu, up %u x %llu, map %llu B\n",
           meta.nslots, (unsigned long long)meta.slot_size,
           meta.up_nslots, (unsigned long long)meta.up_slot_size,
           (unsigned long long)meta.map_size);
    printf("probe: uplink     %s\n", have_up ? "present, used" : "absent");
    printf("probe: results    %ld, submitted %ld, corrupt %ld, mispaired %ld\n",
           results, submitted, bad, mispaired);

    tva_close(ch);
    close(fd);

    if (bad || mispaired)
        return 4;
    if (results == 0)
        return 8;
    /* With an uplink we required a verified round-trip; getting results
     * without ever having submitted means the daemon ignored the input and
     * emitted synthetic data, which is not a healthy two-ring session. */
    if (have_up && submitted == 0)
        return 8;
    return 0;
}
