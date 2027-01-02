/*
 * image_reader_probe.c - P0-C1 standalone prototype (roadmap §4): prove on
 * the Termux native side, with NO changes to acceld or the VA driver, that
 *
 *   AMediaCodec(video/avc) -> ANativeWindow(AImageReader)
 *     -> AImage_getHardwareBuffer()
 *     -> the decoder's own AHardwareBuffer, exported as a real dma-buf fd
 *
 * works on this device.  This is the premise the zero-copy path (P0-C) is
 * built on; it is a standalone probe and wires into nothing.
 *
 * Evidence collected per frame:
 *   - frames acquired from the ImageReader (>= target count),
 *   - how many DISTINCT AHardwareBuffer handles the codec cycled through
 *     (proves these are codec output buffers, not one CPU copy),
 *   - the AHB descriptor (w/h/format/stride) of the first frame,
 *   - a real dma-buf fd obtained via sendHandleToUnixSocket/SCM_RIGHTS for
 *     sampled frames, with fstat size and the /proc fd link target,
 *   - Y-plane byte compare of acquired frame #0 against a software-decoded
 *     luma reference file (argv[2], ffmpeg -pix_fmt gray), rowStride aware,
 *   - fd-count samples: no growth between start and end.
 *
 * Build (NDK, after scripts/build-ndk.sh):
 *   $NDK/.../bin/aarch64-linux-android29-clang -O2 -Wall -Wextra \
 *     -o build-ndk/image-reader-probe tools/image_reader_probe.c \
 *     -lmediandk -landroid
 *
 * Run (native side):
 *   LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 \
 *     ./image-reader-probe <h264> [frames=320] [ref-luma-file]
 *
 * Acceptance (P0-C1, hardened per the P0-B2 review): linear output is a
 * hard requirement (UBWC format 0x7F000789 fails immediately), the luma
 * reference file is REQUIRED (pass --no-ref only for a smoke run, which
 * caps the verdict), acquire fences from acquireNextImageAsync are polled
 * and recorded, the whole run has a global deadline and a no-progress
 * timeout, and an oversized NAL fails instead of being truncated.
 *
 * Exit: 0 PASS; 1 any check failed; 2 setup failure.
 */
#define _GNU_SOURCE
#include <android/hardware_buffer.h>
#include <android/sync.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define W 1280
#define H 720
/* Qualcomm UBWC output: AImage_getPlaneData returns compressed bytes, not
 * pixels.  Acquiring this format is an immediate FAIL (P0-B2 review). */
#define QC_UBWC_FMT 0x7F000789u
#define GLOBAL_DEADLINE_S 120
#define NO_PROGRESS_S 20

static int n_fail;

#define CHECK(cond, name) do { \
    if (cond) printf("  %-44s PASS\n", name); \
    else { printf("  %-44s FAIL\n", name); n_fail++; } \
} while (0)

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

/* ---- H.264 chunking: leading parameter sets = CSD, then per-NAL units --- */
static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc((size_t)n);
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) { free(p); p = NULL; }
    fclose(f);
    *len = p ? (size_t)n : 0;
    return p;
}

/* Walk Annex-B start codes; returns offset of the next start code or size. */
static size_t next_start(const uint8_t *b, size_t n, size_t from)
{
    for (size_t i = from; i + 3 <= n; i++) {
        if (!b[i] && !b[i + 1] && b[i + 2] == 1) return i;
        if (i + 4 <= n && !b[i] && !b[i + 1] && !b[i + 2] && b[i + 3] == 1)
            return i;
    }
    return n;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <h264> [frames=320] [ref-luma-file]\n",
                argv[0]);
        return 2;
    }
    const char *path = argv[1];
    long target = argc > 2 ? atol(argv[2]) : 320;
    const char *ref_path = argc > 3 ? argv[3] : NULL;
    int no_ref = (ref_path && !strcmp(ref_path, "--no-ref"));
    if (no_ref) ref_path = NULL;
    if (!ref_path) {
        fprintf(stderr, "acceptance mode requires a luma reference "
                "(pass --no-ref only for a smoke run)\n");
        return 2;
    }

    size_t n = 0;
    uint8_t *bit = slurp(path, &n);
    if (!bit || !n) { fprintf(stderr, "cannot read %s\n", path); return 2; }
    printf("stream: %s %zu bytes\n", path, n);

    /* CSD = leading parameter-set NALs (SPS/PPS/SEI/AUD before first slice). */
    size_t pos = 0, first_slice = (size_t)-1;
    while (pos < n) {
        size_t sc = next_start(bit, n, pos);
        if (sc == pos) {
            size_t sc4 = (pos + 3 < n && bit[pos + 2] == 1) ? 3 : 4;
            size_t h = pos + sc4;
            if (h < n) {
                unsigned t = bit[h] & 0x1f;
                if (t >= 1 && t <= 5) { first_slice = pos; break; }
            }
            pos = h;
        } else {
            pos = sc;
        }
    }
    if (first_slice == (size_t)-1 || first_slice == 0) {
        fprintf(stderr, "no CSD/slice split found (first_slice=%zu)\n",
                first_slice);
        return 2;
    }
    printf("CSD: %zu bytes, slices start at %zu\n", first_slice, first_slice);

    /* ---- reader + window ---- */
    /* CPU_READ_OFTEN in the reader usage is what forces gralloc away from
     * UBWC/tiled output on this device: the first run (plain
     * AImageReader_new) produced vendor format 0x7F000789 whose
     * AImage_getPlaneData is compressed bytes, not pixels.  This mirrors the
     * usage accel_dmabuf.c allocates with, which yields linear NV12. */
    AImageReader *reader = NULL;
    media_status_t ms = AImageReader_newWithUsage(
        W, H, AIMAGE_FORMAT_YUV_420_888,
        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
        4, &reader);
    CHECK(ms == AMEDIA_OK, "AImageReader_newWithUsage CPU_READ|GPU_SAMPLED");
    if (ms != AMEDIA_OK) {
        ms = AImageReader_new(W, H, AIMAGE_FORMAT_YUV_420_888, 4, &reader);
        CHECK(ms == AMEDIA_OK, "fallback AImageReader_new");
    }
    if (ms != AMEDIA_OK) return 2;

    ANativeWindow *win = NULL;
    ms = AImageReader_getWindow(reader, &win);
    CHECK(ms == AMEDIA_OK && win, "AImageReader_getWindow");
    if (ms != AMEDIA_OK || !win) return 2;

    AMediaFormat *fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, W);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, H);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH, W);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT, H);
    /* P0-C experiment: the codec allocates UBWC output on this device
     * (AHB format 0x7F000789); try the documented QC switch to force linear.
     * Ignored keys are harmless - the AHB format printed in the summary
     * tells us whether it took. */
    AMediaFormat_setInt32(fmt, "vendor.qti-vdec-ubwc", 0);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 19);

    AMediaCodec *codec = AMediaCodec_createDecoderByType("video/avc");
    CHECK(codec != NULL, "createDecoderByType video/avc");
    if (!codec) return 2;
    ms = AMediaCodec_configure(codec, fmt, win, NULL, 0);
    CHECK(ms == AMEDIA_OK, "configure(Surface=ImageReader window)");
    if (ms != AMEDIA_OK) return 2;
    ms = AMediaCodec_start(codec);
    CHECK(ms == AMEDIA_OK, "start");
    if (ms != AMEDIA_OK) return 2;

    int base_fds = count_fds();
    printf("baseline fds: %d\n", base_fds);

    /* ---- feed + drain + acquire loop ---- */
    size_t in_pos = first_slice;      /* input cursor (CSD sent separately) */
    long frames = 0, fed = 0;
    int csd_sent = 0;
    uint64_t pts = 0;
    void *buf_ptrs[64];
    int n_ptrs = 0;
    int dma_checks = 0, dma_ok = 0;
    int luma_checked = 0, luma_ok = 0;
    int min_fds = base_fds, max_fds = base_fds;
    int acq_polls = 0, acq_poll_ok = 0;
    uint8_t *ref = NULL;
    size_t ref_len = 0, n_refs = 0;
    if (ref_path) {
        ref = slurp(ref_path, &ref_len);
        if (ref && ref_len >= (size_t)W * H)
            n_refs = ref_len / ((size_t)W * H);
        printf("ref: %s (%zu frames)\n", ref_path, n_refs);
    }

    time_t t_start = time(NULL);
    time_t t_last_frame = t_start;
    while (frames < target) {
        if (time(NULL) - t_start > GLOBAL_DEADLINE_S) {
            fprintf(stderr, "global deadline (%ds) exceeded\n",
                    GLOBAL_DEADLINE_S);
            n_fail++;
            break;
        }
        if (frames > 0 &&
            time(NULL) - t_last_frame > NO_PROGRESS_S) {
            fprintf(stderr, "no new frame for %ds: codec stalled\n",
                    NO_PROGRESS_S);
            n_fail++;
            break;
        }
        /* Feed.  The CSD goes out as its OWN buffer with BUFFER_FLAG_CODEC_
         * CONFIG - merging it into the first slice would make MediaCodec
         * swallow the IDR as configuration data and every following P frame
         * decodes to black (measured, first run). */
        if (!csd_sent) {
            ssize_t idx = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (idx >= 0) {
                size_t cap = 0;
                uint8_t *ib = AMediaCodec_getInputBuffer(codec,
                                                         (size_t)idx, &cap);
                size_t len = first_slice < cap ? first_slice : cap;
                memcpy(ib, bit, len);
                AMediaCodec_queueInputBuffer(codec, (size_t)idx, 0, len,
                                             pts, /*CODEC_CONFIG*/
                                             AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG);
                csd_sent = 1;
            }
        } else if (in_pos < n) {
            ssize_t idx = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (idx >= 0) {
                size_t cap = 0;
                uint8_t *ib = AMediaCodec_getInputBuffer(codec,
                                                         (size_t)idx, &cap);
                size_t sc = next_start(bit, n, in_pos);
                if (sc != in_pos) { fprintf(stderr, "cursor desync\n"); break; }
                size_t nxt = next_start(bit, n, in_pos + 4);
                size_t len = nxt - in_pos;
                if (len > cap) {
                    fprintf(stderr, "NAL at %zu is %zu B > input buffer "
                            "%zu B: refusing to truncate\n",
                            in_pos, len, cap);
                    n_fail++;
                    break;
                }
                memcpy(ib, bit + in_pos, len);
                AMediaCodec_queueInputBuffer(codec, (size_t)idx, 0, len,
                                             pts += 33000, 0);
                in_pos = nxt;
                if (in_pos >= n && fed < target * 4) { in_pos = first_slice; }
                fed++;
            }
        }

        AMediaCodecBufferInfo info;
        ssize_t oidx = AMediaCodec_dequeueOutputBuffer(codec, &info, 2000);
        if (oidx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *of = AMediaCodec_getOutputFormat(codec);
            int32_t w = 0, h = 0, stride = 0, sh = 0, cf = 0;
            AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_WIDTH, &w);
            AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_HEIGHT, &h);
            int has_stride = AMediaFormat_getInt32(of,
                AMEDIAFORMAT_KEY_STRIDE, &stride);
            int has_sh = AMediaFormat_getInt32(of,
                AMEDIAFORMAT_KEY_SLICE_HEIGHT, &sh);
            int has_cf = AMediaFormat_getInt32(of,
                "color-format", &cf);
            printf("output format: %dx%d stride=%d(%s) slice_h=%d(%s) "
                   "color=%d(%s)\n", w, h, stride,
                   has_stride ? "set" : "absent", sh, has_sh ? "set" : "absent",
                   cf, has_cf ? "set" : "absent");
            AMediaFormat_delete(of);
        }
        if (oidx >= 0)
            AMediaCodec_releaseOutputBuffer(codec, (size_t)oidx, 1 /*render*/);

        /* acquire whatever the reader has (non-blocking-ish deadline) */
        for (;;) {
            AImage *img = NULL;
            int acq_fence = -1;
            ms = AImageReader_acquireNextImageAsync(reader, &img,
                                                    &acq_fence);
            if (ms != AMEDIA_OK) break;
            /* P0-B2: the acquire fence signals when the content is ready.
             * Consumer contract: poll it, then close it.  Record the wait. */
            if (acq_fence >= 0) {
                struct pollfd p = { acq_fence, POLLOUT, 0 };
                int pr = poll(&p, 1, 2000);
                int ms_lat = -1;
                /* no clock here beyond coarse time(); presence of a fence
                 * that polls ready is the evidence we need */
                if (pr > 0) ms_lat = 0;
                acq_polls++; acq_poll_ok += (pr > 0);
                if (acq_polls <= 3)
                    printf("acquire fence %d: poll=%d%s\n", acq_fence, pr,
                           pr > 0 ? " (signaled)" : " TIMEOUT");
                close(acq_fence);
                (void)ms_lat;
            }
            AHardwareBuffer *b = NULL;
            if (AImage_getHardwareBuffer(img, &b) == AMEDIA_OK && b) {
                frames++;
                t_last_frame = time(NULL);
                if (n_ptrs < 64) {
                    int seen = 0;
                    for (int i = 0; i < n_ptrs; i++)
                        if (buf_ptrs[i] == (void *)b) { seen = 1; break; }
                    if (!seen) buf_ptrs[n_ptrs++] = (void *)b;
                }
                if (frames == 1) {
                    AHardwareBuffer_Desc dd;
                    memset(&dd, 0, sizeof dd);
                    AHardwareBuffer_describe(b, &dd);
                    printf("AHB[0]: %ux%u format=%u stride=%u usage=0x%llx\n",
                           dd.width, dd.height, dd.format, dd.stride,
                           (unsigned long long)dd.usage);
                    if (dd.format == QC_UBWC_FMT) {
                        fprintf(stderr, "HARD FAIL: codec output is UBWC "
                                "(0x7F000789); linear output is a hard "
                                "acceptance condition\n");
                        n_fail++;
                    }
                }
                if (frames == 1 || frames % 64 == 0) {
                    /* dma-buf fd via SCM_RIGHTS self-pair */
                    int sv[2];
                    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 &&
                        AHardwareBuffer_sendHandleToUnixSocket(b, sv[0]) == 0) {
                        char c1;
                        struct iovec io = { &c1, 1 };
                        char cb[CMSG_SPACE(sizeof(int) * 8)];
                        struct msghdr m; memset(&m, 0, sizeof m);
                        m.msg_iov = &io; m.msg_iovlen = 1;
                        m.msg_control = cb; m.msg_controllen = sizeof cb;
                        ssize_t r = recvmsg(sv[1], &m, MSG_CMSG_CLOEXEC);
                        int fd = -1;
                        if (r > 0) {
                            for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c;
                                 c = CMSG_NXTHDR(&m, c)) {
                                if (c->cmsg_level != SOL_SOCKET ||
                                    c->cmsg_type != SCM_RIGHTS)
                                    continue;
                                size_t n_in = (c->cmsg_len - CMSG_LEN(0)) /
                                              sizeof(int);
                                for (size_t k = 0; k < n_in; k++) {
                                    int tf;
                                    memcpy(&tf, CMSG_DATA(c) +
                                           k * sizeof(int), sizeof tf);
                                    if (fd < 0) fd = tf; else close(tf);
                                }
                            }
                        }
                        if (fd >= 0) {
                            struct stat sb;
                            char lk[64], tg[256] = {0};
                            snprintf(lk, sizeof lk, "/proc/self/fd/%d", fd);
                            readlink(lk, tg, sizeof tg - 1);
                            int ok = fstat(fd, &sb) == 0 && sb.st_size > 0 &&
                                     strstr(tg, "dmabuf") != NULL;
                            dma_checks++; dma_ok += ok;
                            if (ok && (frames == 1 || frames % 512 == 0))
                                printf("dma-buf fd@frame %ld: size=%lld "
                                       "target=%s\n", frames,
                                       (long long)sb.st_size, tg);
                            close(fd);
                        }
                        close(sv[0]); close(sv[1]);
                    }
                }
                /* Ordered compare: acquireNextImage preserves render order
                 * and this IPPP stream has no B frames, so acquired frame j
                 * is display frame j.  Compare against ref frame j % nrefs. */
                if (frames == 1) {
                    uint8_t *ydata = NULL;
                    int ylen = 0, ystride = 0;
                    if (AImage_getPlaneData(img, 0, &ydata, &ylen) ==
                            AMEDIA_OK && ydata) {
                        FILE *df = fopen("/data/data/com.termux/files/"
                                         "usr/tmp/probe_y0.raw", "wb");
                        if (df) { fwrite(ydata, 1, (size_t)ylen, df);
                                  fclose(df);
                                  printf("dumped Y plane frame 1: len=%d "
                                         "stride=", ylen);
                                  AImage_getPlaneRowStride(img, 0, &ystride);
                                  printf("%d\n", ystride); }
                    }
                }
                if (ref && n_refs &&
                    (frames <= 5 || frames % 32 == 0)) {
                    uint8_t *ydata = NULL;
                    int ylen = 0, ystride = 0;
                    if (AImage_getPlaneRowStride(img, 0, &ystride) ==
                            AMEDIA_OK &&
                        AImage_getPlaneData(img, 0, &ydata, &ylen) ==
                            AMEDIA_OK && ydata && ystride >= W) {
                        size_t ridx = ((frames - 1) % n_refs) *
                                      (size_t)W * H;
                        long bad = 0;
                        for (int y = 0; y < H; y++)
                            for (int x = 0; x < W; x++)
                                if (ydata[(size_t)y * ystride + x] !=
                                    ref[ridx + (size_t)y * W + x])
                                    bad++;
                        luma_checked++;
                        luma_ok += (bad == 0);
                        if (frames <= 5 || !luma_ok ||
                            frames % (target <= 5 ? 1 : 96) == 0)
                            printf("Y compare frame %ld vs ref %zu: "
                                   "stride=%d mismatched=%ld -> %s\n",
                                   frames, ridx / ((size_t)W * H), ystride,
                                   bad, bad ? "DIFF" : "MATCH");
                    }
                }
            }
            AImage_delete(img);
            if (ms != AMEDIA_OK) break;
        }

        int f = count_fds();
        if (f > max_fds) max_fds = f;
        if (f < min_fds) min_fds = f;
        if (frames >= target) break;
    }

    /* teardown first: the leak verdict is measured AFTER it */
    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaFormat_delete(fmt);
    AImageReader_delete(reader);
    int end_fds = count_fds();

    printf("\n--- summary ---\n");
    printf("images acquired : %ld (target %ld)\n", frames, target);
    printf("distinct AHB    : %d\n", n_ptrs);
    printf("dma-buf fd check: %d/%d ok\n", dma_ok, dma_checks);
    printf("acquire fences   : %d/%d polled ready (%s)\n", acq_poll_ok,
           acq_polls,
           acq_polls == 0 ? "device returns none: acquire is internally "
                          "synced" : "fences provided");
    printf("luma vs software: %s\n",
           !ref_path ? "no reference given"
           : !luma_checked ? "not performed"
           : luma_ok == luma_checked ? "ALL MATCH"
           : (luma_ok ? "PARTIAL MATCH" : "DIFF"));
    printf("fds             : base %d, min %d, max %d (run), after-teardown %d\n",
           base_fds, min_fds, max_fds, end_fds);

    CHECK(frames >= target, "acquired the target frame count");
    CHECK(n_ptrs >= 3, "codec cycled multiple distinct hardware buffers");
    CHECK(dma_checks > 0 && dma_ok == dma_checks,
          "sampled exports are real dma-buf fds");
    CHECK(ref_path != NULL, "luma reference file was provided");
    CHECK(luma_checked >= 5 && luma_ok == luma_checked,
          "sampled frames match software decode byte-exactly");
    CHECK(acq_poll_ok == acq_polls,
          "acquire fences polled ready (absent = internally synced)");
    CHECK(end_fds <= base_fds, "no fd left after teardown (leak = growth)");

    free(bit);
    free(ref);

    if (n_fail) { printf("\nRESULT: FAIL (%d)\n", n_fail); return 1; }
    printf("\nRESULT: PASS\n");
    return 0;
}
