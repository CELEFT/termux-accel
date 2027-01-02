/*
 * umm_reader_probe.c - P0-C2 bridge prototype: MediaCodec -> ImageReader ->
 * AHardwareBuffer -> UMM registry (full frame lifecycle), standalone on the
 * Termux native side.  Wires into nothing (no acceld/VA changes).
 *
 * For every decoded frame this drives the daemon-side UMM registry exactly
 * like a real producer/consumer pair would:
 *
 *   AImageReader_acquireNextImageAsync  -> image + acquireFenceFd
 *   AImage_getHardwareBuffer            -> the decoder's own AHB
 *   AHardwareBuffer_sendHandleToUnixSocket (SCM_RIGHTS) -> dma-buf fd
 *   tva_hw_frame_desc_t from the AHB/plane layout (stride/offset/fourcc)
 *   accel_umm_register(client 1)        -> PRODUCER_OWNED
 *   [frame 1 only] import before publish must be rejected (-EAGAIN)
 *   accel_umm_publish(ubo, acquireFenceFd) -> READY
 *   accel_umm_import(client 2)          -> consumer dup of the dma-buf
 *   accel_umm_acquire_fence             -> consumer's own fence dup
 *   accel_umm_release_fence             -> (synthetic eventfd as release fence
 *                                           on odd frames, to exercise the
 *                                           RELEASE_PENDING path)
 *   accel_umm_release(2/1)              -> refs drop
 *   accel_umm_recycle                   -> RELEASE_PENDING -> FREE
 *
 * NOT claimed: real GPU release fences (none exists without a GPU consumer);
 * the release fence here is an eventfd stand-in that exercises the fd
 * ownership / state machinery.  The device's acquire fence is checked as it
 * really is (-1 on this QC path = internally synced, or a real fd if given).
 *
 * Build: scripts/build-ndk.sh -> build-ndk/umm-reader-probe
 * Run:   LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 \
 *          ./build-ndk/umm-reader-probe <h264> [frames=320]
 * Exit:  0 PASS; 1 any check failed; 2 setup failure.
 */
#define _GNU_SOURCE
#include "accel.h"

#include <android/hardware_buffer.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define W 1280
#define H 720
#define NV12_FOURCC 0x3231564eu
#define GLOBAL_DEADLINE_S 180
#define NO_PROGRESS_S 20

static int n_fail;

#define CHECK(cond, name) do { \
    if (cond) printf("  %-46s PASS\n", name); \
    else { printf("  %-46s FAIL\n", name); n_fail++; } \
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

static size_t next_start(const uint8_t *b, size_t n, size_t from)
{
    for (size_t i = from; i + 3 <= n; i++) {
        if (!b[i] && !b[i + 1] && b[i + 2] == 1) return i;
        if (i + 4 <= n && !b[i] && !b[i + 1] && !b[i + 2] && b[i + 3] == 1)
            return i;
    }
    return n;
}

/* AHardwareBuffer -> real dma-buf fd through a socketpair (SCM_RIGHTS). */
static int ahb_export_fd(AHardwareBuffer *b)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -1;
    int fd = -1;
    if (AHardwareBuffer_sendHandleToUnixSocket(b, sv[0]) == 0) {
        char c;
        struct iovec io = { &c, 1 };
        char cb[CMSG_SPACE(sizeof(int) * 8)];
        struct msghdr m;
        memset(&m, 0, sizeof m);
        m.msg_iov = &io; m.msg_iovlen = 1;
        m.msg_control = cb; m.msg_controllen = sizeof cb;
        ssize_t r = recvmsg(sv[1], &m, MSG_CMSG_CLOEXEC);
        if (r > 0) {
            /* drain every fd: this device delivers two dma-buf fds per
             * handle; keep the first and close the rest (the old
             * single-fd extraction leaked one fp per frame) */
            for (struct cmsghdr *cm = CMSG_FIRSTHDR(&m); cm;
                 cm = CMSG_NXTHDR(&m, cm)) {
                if (cm->cmsg_level != SOL_SOCKET ||
                    cm->cmsg_type != SCM_RIGHTS)
                    continue;
                size_t n = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (size_t k = 0; k < n; k++) {
                    int tf;
                    memcpy(&tf, CMSG_DATA(cm) + k * sizeof(int), sizeof tf);
                    if (fd < 0) fd = tf; else close(tf);
                }
            }
        }
    }
    close(sv[0]); close(sv[1]);
    return fd;
}

static int fd_is_dmabuf(int fd)
{
    char lk[64], tg[256];
    snprintf(lk, sizeof lk, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(lk, tg, sizeof tg - 1);
    if (n <= 0) return 0;
    tg[n] = '\0';
    return strstr(tg, "dmabuf") != NULL;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <h264> [frames=320]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    long target = argc > 2 ? atol(argv[2]) : 320;

    size_t n = 0;
    uint8_t *bit = slurp(path, &n);
    if (!bit || !n) { fprintf(stderr, "cannot read %s\n", path); return 2; }
    printf("stream: %s %zu bytes\n", path, n);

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
        } else pos = sc;
    }
    if (first_slice == (size_t)-1 || first_slice == 0) {
        fprintf(stderr, "no CSD/slice split found\n");
        return 2;
    }
    printf("CSD: %zu bytes, slices start at %zu\n", first_slice, first_slice);

    AImageReader *reader = NULL;
    media_status_t ms = AImageReader_newWithUsage(
        W, H, AIMAGE_FORMAT_YUV_420_888,
        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
        4, &reader);
    CHECK(ms == AMEDIA_OK, "AImageReader_newWithUsage CPU_READ|GPU_SAMPLED");
    if (ms != AMEDIA_OK) return 2;
    ANativeWindow *win = NULL;
    ms = AImageReader_getWindow(reader, &win);
    if (ms != AMEDIA_OK || !win) { CHECK(0, "getWindow"); return 2; }

    AMediaFormat *fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, W);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, H);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH, W);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT, H);
    /* linear output: the three switches from P0-C1 */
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

    accel_umm_reset();
    int base_fds = count_fds();
    printf("baseline fds: %d\n", base_fds);

    size_t in_pos = first_slice;
    long frames = 0, fed = 0;
    int csd_sent = 0;
    uint64_t pts = 0;
    int registered = 0, published = 0, imported = 0, acq_fence_seen = 0;
    int pre_publish_rejected = 0, pending_path = 0, immediate_path = 0;
    int recycled = 0, bad_import_fd = 0, bad_desc = 0;
    int release_fence_synth = 0;
    uint64_t first_ubo = 0;
    time_t t_start = time(NULL), t_last = t_start;

    while (frames < target) {
        if (time(NULL) - t_start > GLOBAL_DEADLINE_S) {
            fprintf(stderr, "global deadline (%ds) exceeded\n",
                    GLOBAL_DEADLINE_S);
            n_fail++; break;
        }
        if (frames > 0 && time(NULL) - t_last > NO_PROGRESS_S) {
            fprintf(stderr, "no frame for %ds: stalled\n", NO_PROGRESS_S);
            n_fail++; break;
        }

        if (!csd_sent) {
            ssize_t idx = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (idx >= 0) {
                size_t cap = 0;
                uint8_t *ib = AMediaCodec_getInputBuffer(codec, (size_t)idx, &cap);
                size_t len = first_slice < cap ? first_slice : cap;
                memcpy(ib, bit, len);
                AMediaCodec_queueInputBuffer(codec, (size_t)idx, 0, len, pts,
                                             AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG);
                csd_sent = 1;
            }
        } else if (in_pos < n) {
            ssize_t idx = AMediaCodec_dequeueInputBuffer(codec, 5000);
            if (idx >= 0) {
                size_t cap = 0;
                uint8_t *ib = AMediaCodec_getInputBuffer(codec, (size_t)idx, &cap);
                size_t nxt = next_start(bit, n, in_pos + 4);
                size_t len = nxt - in_pos;
                if (len > cap) {
                    fprintf(stderr, "NAL %zu B > input cap %zu B\n", len, cap);
                    n_fail++; break;
                }
                memcpy(ib, bit + in_pos, len);
                AMediaCodec_queueInputBuffer(codec, (size_t)idx, 0, len,
                                             pts += 33000, 0);
                in_pos = nxt;
                if (in_pos >= n && fed < target * 4) in_pos = first_slice;
                fed++;
            }
        }

        AMediaCodecBufferInfo info;
        ssize_t oidx = AMediaCodec_dequeueOutputBuffer(codec, &info, 2000);
        if (oidx >= 0)
            AMediaCodec_releaseOutputBuffer(codec, (size_t)oidx, 1);

        for (;;) {
            AImage *img = NULL;
            int acq_fence = -1;
            ms = AImageReader_acquireNextImageAsync(reader, &img, &acq_fence);
            if (ms != AMEDIA_OK) break;

            AHardwareBuffer *b = NULL;
            if (AImage_getHardwareBuffer(img, &b) == AMEDIA_OK && b) {
                frames++;
                t_last = time(NULL);
                if (acq_fence >= 0) {
                    acq_fence_seen++;
                    struct pollfd pf = { acq_fence, POLLIN, 0 };
                    (void)poll(&pf, 1, 2000);
                }

                AHardwareBuffer_Desc dd;
                memset(&dd, 0, sizeof dd);
                AHardwareBuffer_describe(b, &dd);
                int ystride = 0, ustride = 0;
                uint8_t *yp = NULL, *up = NULL;
                int ylen = 0, ulen = 0;
                AImage_getPlaneRowStride(img, 0, &ystride);
                AImage_getPlaneRowStride(img, 1, &ustride);
                AImage_getPlaneData(img, 0, &yp, &ylen);
                AImage_getPlaneData(img, 1, &up, &ulen);

                tva_hw_frame_desc_t desc;
                memset(&desc, 0, sizeof desc);
                desc.mem_type = TVA_MEM_DMABUF;
                desc.fourcc = NV12_FOURCC;
                desc.modifier = 0;                 /* linear */
                desc.width = dd.width;
                desc.height = dd.height;
                desc.stride[0] = (uint32_t)ystride;
                desc.stride[1] = (uint32_t)ustride;
                desc.offset[0] = 0;
                desc.offset[1] = (yp && up && up > yp)
                                     ? (uint32_t)(up - yp) : 0;
                desc.has_fence = (acq_fence >= 0) ? 1 : 0;

                int dma_fd = ahb_export_fd(b);
                if (dma_fd < 0 || !fd_is_dmabuf(dma_fd)) {
                    n_fail++;
                    printf("  frame %ld: AHB export fd invalid\n", frames);
                    if (dma_fd >= 0) close(dma_fd);
                } else {
                    uint64_t ubo = 0;
                    if (accel_umm_register(1, &desc, dma_fd, &ubo) == 0 && ubo) {
                        registered++;
                        if (!first_ubo) first_ubo = ubo;
                        if (frames == 1) {
                            /* import before publish must be rejected */
                            tva_hw_frame_desc_t od; int ofd = -1;
                            if (accel_umm_import(2, ubo, &od, &ofd) == -EAGAIN)
                                pre_publish_rejected++;
                        }
                        if (accel_umm_publish(ubo, acq_fence) == 0) {
                            published++;
                            /* consumer import */
                            tva_hw_frame_desc_t id;
                            int ifd = -1;
                            if (accel_umm_import(2, ubo, &id, &ifd) == 0 &&
                                ifd >= 0) {
                                imported++;
                                struct stat sb;
                                if (fstat(ifd, &sb) != 0 || sb.st_size <= 0 ||
                                    !fd_is_dmabuf(ifd) ||
                                    !(fcntl(ifd, F_GETFD) & FD_CLOEXEC))
                                    bad_import_fd++;
                                if (id.width != dd.width ||
                                    id.height != dd.height ||
                                    id.fourcc != NV12_FOURCC ||
                                    id.stride[0] != (uint32_t)ystride ||
                                    id.offset[1] != desc.offset[1] ||
                                    id.mem_type != TVA_MEM_DMABUF)
                                    bad_desc++;
                                /* consumer's own acquire-fence dup */
                                int cf = -1;
                                if (accel_umm_acquire_fence(ubo, &cf) == 0) {
                                    if (acq_fence >= 0 && cf < 0)
                                        n_fail++;
                                    if (cf >= 0) {
                                        struct pollfd pf = { cf, POLLIN, 0 };
                                        (void)poll(&pf, 1, 2000);
                                        close(cf);
                                    }
                                }
                                close(ifd);
                            } else {
                                n_fail++;
                                printf("  frame %ld: consumer import failed\n",
                                       frames);
                            }

                            /* release fences: synthetic eventfd on odd frames */
                            int synth = (frames & 1) ? eventfd(0, EFD_CLOEXEC) : -1;
                            if (synth >= 0 &&
                                accel_umm_release_fence(ubo, synth) == 0) {
                                release_fence_synth++;
                            }
                            if (synth >= 0) close(synth);

                            accel_umm_release(2, ubo);   /* consumer */
                            accel_umm_release(1, ubo);   /* owner */

                            accel_umm_state_t st = ACCEL_UMM_FREE;
                            if (accel_umm_state(ubo, &st) == 0) {
                                if (st == ACCEL_UMM_RELEASE_PENDING) {
                                    pending_path++;
                                    if (accel_umm_recycle(ubo) == 0)
                                        recycled++;
                                } else {
                                    immediate_path++;
                                }
                            } else {
                                /* immediate free path: state gone */
                                if (synth < 0) immediate_path++;
                            }
                        } else {
                            n_fail++;
                            printf("  frame %ld: publish failed\n", frames);
                        }
                    } else {
                        n_fail++;
                        printf("  frame %ld: register failed\n", frames);
                    }
                    close(dma_fd);
                }
            }
            AImage_delete(img);
            if (acq_fence >= 0) close(acq_fence);
            if (ms != AMEDIA_OK) break;
        }
    }

    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    AMediaFormat_delete(fmt);
    AImageReader_delete(reader);
    int end_fds = count_fds();

    accel_umm_stats_t ustats;
    accel_umm_stats(&ustats);

    printf("\n--- summary ---\n");
    printf("images acquired : %ld (target %ld)\n", frames, target);
    printf("registered      : %d  published: %d  imported: %d\n",
           registered, published, imported);
    printf("acquire fences  : %d (device returns none = internally synced)\n",
           acq_fence_seen);
    printf("pre-publish import rejected: %s\n",
           pre_publish_rejected ? "yes" : "NO");
    printf("release path    : immediate=%d pending=%d recycled=%d\n",
           immediate_path, pending_path, recycled);
    printf("bad import fd   : %d  bad desc: %d\n", bad_import_fd, bad_desc);
    printf("fds             : base %d -> end-after-teardown %d\n",
           base_fds, end_fds);
    printf("umm stats       : live=%llu created=%llu released=%llu refs=%llu "
           "cleanup=%llu\n",
           (unsigned long long)ustats.live_objects,
           (unsigned long long)ustats.total_created,
           (unsigned long long)ustats.total_released,
           (unsigned long long)ustats.total_refs,
           (unsigned long long)ustats.cleanup_dropped);

    CHECK(frames >= target, "acquired the target frame count");
    CHECK(first_ubo != 0 && registered == (int)frames &&
          published == (int)frames,
          "every frame registered and published to UMM");
    CHECK(imported == (int)frames, "every frame imported by a consumer");
    CHECK(pre_publish_rejected == 1,
          "import before publish rejected (-EAGAIN)");
    CHECK(bad_import_fd == 0, "consumer dups are valid dmabuf fds (CLOEXEC)");
    CHECK(bad_desc == 0, "consumer descriptor matches the AHB layout");
    CHECK(release_fence_synth >= (int)frames / 2 - 1 &&
          pending_path >= (int)frames / 2 - 1 &&
          recycled >= (int)frames / 2 - 1,
          "release fence -> RELEASE_PENDING -> recycle path exercised");
    CHECK(immediate_path >= (int)frames / 2 - 1,
          "no-fence path frees immediately (CPU path)");
    CHECK(ustats.live_objects == 0, "no live UBO left after the run");
    CHECK(end_fds <= base_fds, "no fd leak after teardown");

    free(bit);
    if (n_fail) { printf("\nRESULT: FAIL (%d)\n", n_fail); return 1; }
    printf("\nRESULT: PASS\n");
    return 0;
}
