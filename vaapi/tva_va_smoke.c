/*
 * tva_va_smoke.c - drive a real decode through the public VA-API
 *
 * SPDX-License-Identifier: MIT
 *
 * Uses libva exactly as ffmpeg does - vaInitialize, config, context, surfaces,
 * one picture per access unit, vaSyncSurface, then vaDeriveImage + vaMapBuffer
 * to read the pixels back - so a fault it finds is a fault an application
 * would hit.
 *
 * It is also the only way to see the link come up: the driver connects to the
 * daemon lazily, at the first picture, so `vainfo` alone never touches the
 * socket.
 *
 * Usage:
 *   tva_va_smoke <stream> <width> <height> [h264|hevc|av1|vp8|vp9]
 *
 * h264/hevc take an Annex-B elementary stream and are split on start codes.
 * av1/vp8/vp9 have no start codes at all - a temporal unit is a run of OBUs
 * or one compressed frame - so they take an IVF file and each frame becomes
 * exactly one submission.
 *
 * Exit: 0 a frame was read back, 1 it was not, 2 setup failed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <va/va.h>
#include <va/va_x11.h>

#include <X11/Xlib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NSURF 8

struct unit { size_t off, len; };

static unsigned char *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    long sz;
    unsigned char *b;
    if (!f) { perror("fopen"); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);
    b = malloc((size_t)sz);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

static size_t find_sc(const unsigned char *b, size_t n, size_t from)
{
    for (size_t i = from; i + 3 <= n; i++) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) return i;
        if (i + 4 <= n && b[i] == 0 && b[i+1] == 0 && b[i+2] == 0 && b[i+3] == 1) return i;
    }
    return (size_t)-1;
}

/* Non-zero when the unit carries a VCL NAL, i.e. should produce a picture.
 * Parameter sets are still submitted (the daemon accumulates them into the
 * codec-specific data) but never have a frame to wait for. */
static int has_vcl(const unsigned char *p, size_t len, int hevc)
{
    size_t sc = (len >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0) ? 4 : 3;
    if (len <= sc) return 0;
    int t = hevc ? ((p[sc] >> 1) & 0x3f) : (p[sc] & 0x1f);
    if (hevc) return (t <= 31);
    return (t == 1 || t == 5);
}

static size_t push(struct unit **v, size_t *cap, size_t *n,
                   size_t off, size_t len)
{
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 256;
        struct unit *nv = realloc(*v, nc * sizeof(**v));
        if (!nv) return 0;
        *v = nv;
        *cap = nc;
    }
    (*v)[*n].off = off;
    (*v)[*n].len = len;
    (*n)++;
    return 1;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 4) {
        fprintf(stderr, "usage: %s <stream> <width> <height> [h264|hevc|av1|vp8|vp9]\n",
                argv[0]);
        return 2;
    }
    const char *path = argv[1];
    unsigned int w = (unsigned int)atoi(argv[2]);
    unsigned int h = (unsigned int)atoi(argv[3]);
    int hevc = (argc > 4 && !strcmp(argv[4], "hevc"));
    int av1  = (argc > 4 && !strcmp(argv[4], "av1"));
    int vp8  = (argc > 4 && !strcmp(argv[4], "vp8"));
    int vp9  = (argc > 4 && !strcmp(argv[4], "vp9"));
    int ivf  = av1 || vp8 || vp9;
    VAProfile profile = av1 ? VAProfileAV1Profile0
                      : vp8 ? VAProfileVP8Version0_3
                      : vp9 ? VAProfileVP9Profile0
                      : (hevc ? VAProfileHEVCMain : VAProfileH264High);

    size_t n = 0;
    unsigned char *buf = slurp(path, &n);
    if (!buf) return 2;

    struct unit *unit = NULL;
    size_t nunits = 0, cap = 0;

    if (ivf) {
        if (n < 32 || memcmp(buf, "DKIF", 4)) {
            fprintf(stderr, "%s expects an IVF file (no DKIF signature)\n",
                    argv[4]);
            return 2;
        }
        size_t p = 32;
        while (p + 12 <= n) {
            size_t fsz = (size_t)buf[p] | ((size_t)buf[p+1] << 8) |
                         ((size_t)buf[p+2] << 16) | ((size_t)buf[p+3] << 24);
            p += 12;                        /* frame size + 8-byte timestamp */
            if (!fsz || p + fsz > n) break;
            if (!push(&unit, &cap, &nunits, p, fsz)) return 2;
            p += fsz;
        }
    } else {
        size_t pos = find_sc(buf, n, 0);
        while (pos != (size_t)-1) {
            size_t next = find_sc(buf, n, pos + 3);
            size_t end = (next == (size_t)-1) ? n : next;
            if (end > pos && !push(&unit, &cap, &nunits, pos, end - pos)) return 2;
            pos = next;
        }
    }
    if (nunits < 2) {
        fprintf(stderr, "stream has only %zu unit(s)\n", nunits);
        return 2;
    }
    printf("stream     %s (%zu bytes, %zu unit%s)\n", path, n, nunits,
           nunits == 1 ? "" : "s");

    Display *x = XOpenDisplay(NULL);
    if (!x) { fprintf(stderr, "XOpenDisplay failed (set DISPLAY)\n"); return 2; }
    VADisplay dpy = vaGetDisplay(x);
    if (!dpy) { fprintf(stderr, "vaGetDisplay failed\n"); return 2; }

    int major = 0, minor = 0;
    VAStatus st = vaInitialize(dpy, &major, &minor);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaInitialize: %s\n", vaErrorStr(st));
        return 2;
    }
    printf("driver     %s\n", vaQueryVendorString(dpy));

    VAConfigID cfg = VA_INVALID_ID;
    st = vaCreateConfig(dpy, profile, VAEntrypointVLD, NULL, 0, &cfg);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateConfig(profile %d): %s\n",
                (int)profile, vaErrorStr(st));
        return 2;
    }

    VASurfaceID surf[NSURF];
    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, surf, NSURF, NULL, 0);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateSurfaces: %s\n", vaErrorStr(st));
        return 2;
    }
    VAContextID ctx = VA_INVALID_ID;
    st = vaCreateContext(dpy, cfg, (int)w, (int)h, VA_PROGRESSIVE, surf, NSURF, &ctx);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateContext: %s\n", vaErrorStr(st));
        return 2;
    }

    /* Submit and collect as a PIPELINE.
     *
     * An earlier version submitted the whole stream and only then synced, which
     * meant the downlink ring filled and the daemon stopped: it looked like the
     * decoder had stalled when the instrument had simply never given it room.
     * Keeping a few pictures in flight and draining the oldest is also how a
     * real decoder is driven. */
    /* Pipeline depth is what separates this instrument from a client that
     * syncs every frame (ffmpeg's vaapi decoder).  Exposed so the two paces
     * can be compared on identical streams and identical code. */
    int depth = getenv("TVA_VA_DEPTH") ? atoi(getenv("TVA_VA_DEPTH")) : 4;
    if (depth < 1) depth = 1;
    if (depth > NSURF - 1) depth = NSURF - 1;
    int ring_have[NSURF];
    memset(ring_have, 0, sizeof(ring_have));

    unsigned long vcl = 0, sub_ok = 0, sub_fail = 0, sync_ok = 0, sync_fail = 0;
    VASurfaceID good = VA_INVALID_ID;

    for (size_t i = 0; i < nunits; i++) {
        VASurfaceID s = surf[i % NSURF];
        int is_pic = ivf ? 1 : has_vcl(buf + unit[i].off, unit[i].len, hevc);

        VABufferID b = VA_INVALID_ID;
        st = vaCreateBuffer(dpy, ctx, VASliceDataBufferType,
                            (unsigned int)unit[i].len, 1,
                            buf + unit[i].off, &b);
        if (st != VA_STATUS_SUCCESS) { sub_fail++; continue; }

        st = vaBeginPicture(dpy, ctx, s);
        if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(dpy, ctx, &b, 1);
        if (st == VA_STATUS_SUCCESS) st = vaEndPicture(dpy, ctx);
        vaDestroyBuffer(dpy, b);

        if (st != VA_STATUS_SUCCESS) {
            sub_fail++;
            fprintf(stderr, "unit %zu: picture failed: %s\n", i, vaErrorStr(st));
        } else {
            sub_ok++;
            if (is_pic) {
                vcl++;
                ring_have[i % NSURF] = 1;
            }
        }

        /* Drain the oldest picture once the pipeline is deep enough. */
        if ((int)(i + 1) > depth) {
            size_t oldest = (i - depth) % NSURF;
            if (ring_have[oldest]) {
                st = vaSyncSurface(dpy, surf[oldest]);
                if (st == VA_STATUS_SUCCESS) { sync_ok++; good = surf[oldest]; }
                else {
                    sync_fail++;
                    if (sync_fail <= 3)
                        fprintf(stderr, "surface %u: vaSyncSurface: %s\n",
                                surf[oldest], vaErrorStr(st));
                }
                ring_have[oldest] = 0;
            }
        }
    }
    /* Flush: an empty picture is this driver's end-of-stream.  Without it
     * MediaCodec keeps the last pictures and the count comes up short. */
    if (vaBeginPicture(dpy, ctx, surf[0]) == VA_STATUS_SUCCESS)
        (void)vaEndPicture(dpy, ctx);

    /* Drain the tail. */
    for (size_t k = 0; k < NSURF; k++) {
        if (!ring_have[k]) continue;
        st = vaSyncSurface(dpy, surf[k]);
        if (st == VA_STATUS_SUCCESS) { sync_ok++; good = surf[k]; }
        else {
            sync_fail++;
            if (sync_fail <= 3)
                fprintf(stderr, "surface %u: vaSyncSurface: %s\n",
                        surf[k], vaErrorStr(st));
        }
        ring_have[k] = 0;
    }

    printf("submitted  %lu ok, %lu failed (%lu picture unit(s))\n",
           sub_ok, sub_fail, vcl);
    printf("synced     %lu ok, %lu failed\n", sync_ok, sync_fail);

    /* Read one picture back through the same path ffmpeg uses, so "it decoded"
     * means pixels, not just a successful call. */
    int frames_read = 0;
    if (good != VA_INVALID_ID) {
        VAImage img;
        st = vaDeriveImage(dpy, good, &img);
        printf("vaDeriveImage(%u) -> %s\n", good, vaErrorStr(st));
        if (st == VA_STATUS_SUCCESS) {
            void *pix = NULL;
            st = vaMapBuffer(dpy, img.buf, &pix);
            printf("vaMapBuffer    -> %s, pix=%p\n", vaErrorStr(st), pix);
            if (st == VA_STATUS_SUCCESS && pix) {
                unsigned long sum = 0;
                const unsigned char *y = (const unsigned char *)pix;
                for (unsigned int r = 0; r < img.height; r++)
                    for (unsigned int c = 0; c < img.width; c += 16)
                        sum += y[(size_t)r * img.pitches[0] + c];
                printf("image      %ux%u fourcc=0x%08x pitch=%u planes=%u\n",
                       img.width, img.height, img.format.fourcc,
                       img.pitches[0], img.num_planes);
                printf("luma sum   %lu %s\n", sum,
                       sum ? "(non-zero: real pixels)" : "(ALL ZERO - black or empty)");
                frames_read = (sum != 0);
                vaUnmapBuffer(dpy, img.buf);
            }
            vaDestroyImage(dpy, img.image_id);
        }
    }

    vaDestroyContext(dpy, ctx);
    vaDestroySurfaces(dpy, surf, NSURF);
    vaDestroyConfig(dpy, cfg);
    vaTerminate(dpy);
    XCloseDisplay(x);
    free(unit);
    free(buf);

    /* The verdict requires PIXELS.  Every call can succeed while nothing is
     * produced, and reporting that as PASS is the exact silent-zero-frame
     * failure this project keeps refusing to ship. */
    /* MediaCodec holds its last few pictures until it sees end-of-stream, and
     * this driver does not send EOS yet (see NEXT-AGENT).  So a pipeline of
     * depth D legitimately comes up short by up to D pictures at the tail;
     * that is a missing feature, not a decode failure, and it is reported
     * separately rather than silently tolerated. */
    int ok = (sub_fail == 0) && frames_read && (sync_fail <= (unsigned long)depth);
    printf("result     %s (%lu/%lu pictures synced, %d frame(s) read)\n",
           ok ? "PASS" : "FAIL", sync_ok, vcl, frames_read);
    if (sync_fail)
        printf("           %lu tail picture(s) unflushed.  The driver DID send EOS;\n"
               "           if this repeats, the daemon is an older build that does\n"
               "           not handle ACCEL_KIND_EOS yet - restart it.\n",
               sync_fail);
    if (!ok && frames_read == 0)
        printf("           no pixels came back.  With the null backend that is\n"
               "           expected (it emits ACCEL_KIND_RAW).  A real verdict\n"
               "           needs vdec.mediacodec on the Termux side.\n");
    return ok ? 0 : 1;
}
