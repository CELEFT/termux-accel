/*
 * tva_va_smoke.c - drive a real decode through the public VA-API
 *
 * SPDX-License-Identifier: MIT
 *
 * This is the acceptance instrument for the bridge.  It uses libva exactly as
 * ffmpeg does - vaInitialize, config, context, surfaces, one picture per
 * access unit, vaSyncSurface, then vaDeriveImage + vaMapBuffer to read the
 * pixels back - so a fault it finds is a fault a real application would hit.
 *
 * It is also the only way to see the link come up: the driver connects to the
 * daemon lazily, at the first picture, so `vainfo` alone never touches the
 * socket.
 *
 * Usage:
 *   tva_va_smoke <stream.h264> <width> <height> [h264|hevc]
 *
 * Environment:
 *   LIBVA_DRIVER_NAME=tva          select this driver
 *   LIBVA_DRIVERS_PATH=<dir>       where tva_drv_video.so lives
 *   DISPLAY=:0                     X11 is the display path that works where
 *                                  /dev/dri is denied (see tva_va.h)
 *   TVA_VA_DEBUG=1                 driver trace to stderr
 *   TERMUX_ACCEL_SOCKET=<path>     daemon socket
 *
 * Exit: 0 all pictures produced a frame, 1 some did not, 2 setup failed.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <va/va.h>
#include <va/va_x11.h>

#include <X11/Xlib.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NSURF 8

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

/* Non-zero when the access unit carries a VCL NAL, i.e. it should produce a
 * picture.  Parameter sets are still submitted (the daemon accumulates them
 * into the codec-specific data) but never have a frame to wait for. */
static int has_vcl(const unsigned char *p, size_t len, int hevc)
{
    size_t sc = (len >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0) ? 4 : 3;
    if (len <= sc) return 0;
    int t = hevc ? ((p[sc] >> 1) & 0x3f) : (p[sc] & 0x1f);
    if (hevc) return (t <= 31);
    return (t == 1 || t == 5);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <stream> <width> <height> [h264|hevc]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    unsigned int w = (unsigned int)atoi(argv[2]);
    unsigned int h = (unsigned int)atoi(argv[3]);
    int hevc = (argc > 4 && !strcmp(argv[4], "hevc"));
    VAProfile profile = hevc ? VAProfileHEVCMain : VAProfileH264High;

    size_t n = 0;
    unsigned char *buf = slurp(path, &n);
    if (!buf) return 2;
    printf("stream     %s (%zu bytes)\n", path, n);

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
        fprintf(stderr, "vaCreateConfig(%s): %s\n",
                hevc ? "HEVCMain" : "H264High", vaErrorStr(st));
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

    /* One picture per NAL unit.  A real stream may pack several slices into
     * one access unit, but the driver's path is identical per unit, and this
     * keeps the instrument readable. */
    size_t pos = find_sc(buf, n, 0);
    unsigned long units = 0, vcl = 0, submitted = 0, failed = 0;
    int frames_read = 0;
    VASurfaceID last_vcl_surf = VA_INVALID_ID;
    while (pos != (size_t)-1) {
        size_t next = find_sc(buf, n, pos + 3);
        size_t end = (next == (size_t)-1) ? n : next;
        size_t len = end - pos;
        VASurfaceID s = surf[units % NSURF];

        VABufferID b = VA_INVALID_ID;
        st = vaCreateBuffer(dpy, ctx, VASliceDataBufferType,
                            (unsigned int)len, 1, buf + pos, &b);
        if (st != VA_STATUS_SUCCESS) { failed++; pos = next; continue; }

        st = vaBeginPicture(dpy, ctx, s);
        if (st == VA_STATUS_SUCCESS)
            st = vaRenderPicture(dpy, ctx, &b, 1);
        if (st == VA_STATUS_SUCCESS)
            st = vaEndPicture(dpy, ctx);
        vaDestroyBuffer(dpy, b);

        units++;
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "picture %lu failed: %s\n", units, vaErrorStr(st));
            failed++;
        } else {
            submitted++;
            if (has_vcl(buf + pos, len, hevc)) {
                vcl++;
                last_vcl_surf = s;
            }
        }
        pos = next;
    }
    printf("submitted  %lu/%lu units (exit ok)\n", submitted, units);
    printf("vcl units  %lu\n", vcl);

    /* Read one picture back through the same path ffmpeg uses, so "it
     * decoded" means pixels, not just a successful call. */
    if (last_vcl_surf != VA_INVALID_ID) {
        st = vaSyncSurface(dpy, last_vcl_surf);
        printf("vaSyncSurface(%u) -> %s\n", last_vcl_surf, vaErrorStr(st));
        if (st == VA_STATUS_SUCCESS) {
            VAImage img;
            st = vaDeriveImage(dpy, last_vcl_surf, &img);
            printf("vaDeriveImage(%u) -> %s\n", last_vcl_surf, vaErrorStr(st));
            if (st == VA_STATUS_SUCCESS) {
                void *pix = NULL;
                st = vaMapBuffer(dpy, img.buf, &pix);
                printf("vaMapBuffer(%u) -> %s, pix=%p\n",
                       img.buf, vaErrorStr(st), pix);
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
                    frames_read = 1;
                    vaUnmapBuffer(dpy, img.buf);
                }
                vaDestroyImage(dpy, img.image_id);
            } else {
                printf("vaDeriveImage -> %s\n", vaErrorStr(st));
            }
            /* A readback that produces no pixels is a RESULT, not a detail:
             * silence here is what made the first run look like a decode
             * failure when it may have been a readback failure. */
            if (!frames_read)
                printf("readback   no pixels (surface %u)\n", last_vcl_surf);
        }
    }

    vaDestroyContext(dpy, ctx);
    vaDestroySurfaces(dpy, surf, NSURF);
    vaDestroyConfig(dpy, cfg);
    vaTerminate(dpy);
    XCloseDisplay(x);
    free(buf);

    /* The verdict must require a FRAME, not just successful calls.
     *
     * Every VA-API call in this program can return VA_STATUS_SUCCESS while the
     * pipeline is producing nothing: the daemon accepts each submission, the
     * rings stay consistent, and no pixels ever appear.  Reporting PASS on
     * that is exactly the silent-zero-frame failure this project keeps
     * refusing to ship, so a run that read no frame is a FAIL even when
     * `failed` is zero. */
    int ok = (failed == 0) && frames_read;
    printf("result     %s (%lu/%lu pictures submitted, %lu vcl, %d frame(s) read)\n",
           ok ? "PASS" : "FAIL", submitted, units, vcl, frames_read);
    if (!ok && failed == 0)
        printf("           every call succeeded but NO FRAME came back.  If the\n"
               "           daemon is running the null backend that is expected:\n"
               "           it emits ACCEL_KIND_RAW, never ACCEL_KIND_VIDEO.  A real\n"
               "           verdict needs TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec\n"
               "           on the Termux side.\n");
    if (!ok && failed)
        printf("           %lu picture(s) failed outright (see above).\n", failed);
    return ok ? 0 : 1;
}
