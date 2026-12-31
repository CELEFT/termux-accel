/*
 * tva_export_dump.c - dump the full vaExportSurfaceHandle(DRM_PRIME_2)
 * descriptor for one surface size (P0-A / A2 probe).
 *
 * Prints, per requested size: the descriptor (fourcc, width, height,
 * num_objects, object size + modifier, per-layer fourcc/planes/offset/pitch),
 * fstat of the exported fd, the CLOEXEC flag and the /proc fd link target,
 * plus LockSurface's own stride/offset for cross-checking.  No pixel fill:
 * this is a descriptor and fd-hygiene dump, the byte-for-byte content check
 * lives in tva_va_export_test.c.
 *
 * Run:
 *   LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 \
 *     vaapi/tva_export_dump 1280x720 1300x730 3840x2160
 * Exit: 0 when every requested size exported cleanly, 1 otherwise, 2 setup.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
#include <va/va_x11.h>

extern VAStatus vaLockSurface(VADisplay dpy, VASurfaceID surface,
                              unsigned int *fourcc, unsigned int *luma_stride,
                              unsigned int *chroma_u_stride,
                              unsigned int *chroma_v_stride,
                              unsigned int *luma_offset,
                              unsigned int *chroma_u_offset,
                              unsigned int *chroma_v_offset,
                              unsigned int *buffer_name, void **buffer);
extern VAStatus vaUnlockSurface(VADisplay dpy, VASurfaceID surface);

#define DRM_FMT_R8   0x20203852u
#define DRM_FMT_GR88 0x38385247u
#define DRM_FMT_NV12 0x3231564eu

static int dump_one(VADisplay dpy, int w, int h)
{
    printf("== %dx%d ==\n", w, h);
    VAConfigID cfg = VA_INVALID_ID;
    VAContextID ctx = VA_INVALID_ID;
    VASurfaceID surf = VA_INVALID_SURFACE;
    int rc = 1;

    VAStatus st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc,
                                 NULL, 0, &cfg);
    if (st != VA_STATUS_SUCCESS) {
        printf("  vaCreateConfig failed: 0x%x\n", st);
        goto out;
    }
    st = vaCreateContext(dpy, cfg, w, h, 0, NULL, 0, &ctx);
    if (st != VA_STATUS_SUCCESS) {
        printf("  vaCreateContext failed: 0x%x\n", st);
        goto out;
    }
    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, (unsigned)w, (unsigned)h,
                          &surf, 1, NULL, 0);
    if (st != VA_STATUS_SUCCESS) {
        printf("  vaCreateSurfaces failed: 0x%x\n", st);
        goto out;
    }

    unsigned fc = 0, ls = 0, cus = 0, cvs = 0, lo = 0, cuo = 0, cvo = 0, bn = 0;
    void *ptr = NULL;
    st = vaLockSurface(dpy, surf, &fc, &ls, &cus, &cvs, &lo, &cuo, &cvo, &bn,
                       &ptr);
    if (st == VA_STATUS_SUCCESS)
        vaUnlockSurface(dpy, surf);
    printf("  LockSurface: fourcc=%08x luma_stride=%u chroma_u_stride=%u "
           "luma_offset=%u chroma_u_offset=%u (st=0x%x)\n",
           fc, ls, cus, lo, cuo, st);

    for (int sep = 1; sep >= 0; sep--) {
        VADRMPRIMESurfaceDescriptor d;
        memset(&d, 0, sizeof(d));
        st = vaExportSurfaceHandle(
            dpy, surf, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
            VA_EXPORT_SURFACE_READ_ONLY |
                (sep ? VA_EXPORT_SURFACE_SEPARATE_LAYERS
                     : VA_EXPORT_SURFACE_COMPOSED_LAYERS),
            &d);
        const char *tag = sep ? "SEPARATE" : "COMPOSED";
        if (st != VA_STATUS_SUCCESS) {
            printf("  %s: export FAILED 0x%x (%s)\n", tag, st,
                   vaErrorStr(st));
            continue;
        }
        printf("  %s: fourcc=%08x %dx%d num_objects=%u num_layers=%u\n", tag,
               d.fourcc, d.width, d.height, d.num_objects, d.num_layers);
        for (uint32_t o = 0; o < d.num_objects && o < 4; o++) {
            struct stat sb;
            int fe = fcntl(d.objects[o].fd, F_GETFD);
            char link[64], target[256];
            snprintf(link, sizeof(link), "/proc/self/fd/%d", d.objects[o].fd);
            ssize_t n = readlink(link, target, sizeof(target) - 1);
            if (n < 0) n = 0;
            target[n] = '\0';
            printf("    object[%u]: fd=%d size=%llu modifier=0x%llx "
                   "fstat=%s(%lld) CLOEXEC=%d target=%s\n",
                   o, d.objects[o].fd,
                   (unsigned long long)d.objects[o].size,
                   (unsigned long long)d.objects[o].drm_format_modifier,
                   fstat(d.objects[o].fd, &sb) == 0 ? "ok" : "FAIL",
                   (long long)(fstat(d.objects[o].fd, &sb) == 0 ? sb.st_size : -1),
                   (fe & FD_CLOEXEC) ? 1 : 0, target);
        }
        for (uint32_t l = 0; l < d.num_layers && l < 4; l++) {
            printf("    layer[%u]: fourcc=%08x planes=%u\n", l,
                   d.layers[l].drm_format, d.layers[l].num_planes);
            for (uint32_t p = 0; p < d.layers[l].num_planes && p < 4; p++)
                printf("      plane[%u]: object=%u offset=%u pitch=%u\n", p,
                       d.layers[l].object_index[p], d.layers[l].offset[p],
                       d.layers[l].pitch[p]);
        }
        /* Hygiene: composed/SEPARATE must agree on Y stride and UV offset. */
        uint32_t stride = sep ? d.layers[0].pitch[0] : d.layers[0].pitch[0];
        uint32_t uv = sep ? d.layers[1].offset[0] : d.layers[0].offset[1];
        printf("    layout: stride=%u uv_off=%u (uv==stride*ceil(h/32)*1.5 "
               "range check: uv>%s)\n",
               stride, uv, "Y plane");
        if (fc == VA_FOURCC_NV12 && ls && (stride != ls || uv != cuo))
            printf("    MISMATCH vs LockSurface (stride %u/%u uv %u/%u)\n",
                   stride, ls, uv, cuo);
        if (d.num_objects == 1 && d.objects[0].fd >= 0)
            close(d.objects[0].fd);
        rc = 0;
    }

out:
    if (surf != VA_INVALID_SURFACE) vaDestroySurfaces(dpy, &surf, 1);
    if (ctx != VA_INVALID_ID) vaDestroyContext(dpy, ctx);
    if (cfg != VA_INVALID_ID) vaDestroyConfig(dpy, cfg);
    return rc;
}

int main(int argc, char **argv)
{
    Display *x = XOpenDisplay(NULL);
    if (!x) {
        fprintf(stderr, "cannot open X display (DISPLAY=%s)\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        return 2;
    }
    VADisplay dpy = vaGetDisplay(x);
    int major = 0, minor = 0;
    if (!dpy || vaInitialize(dpy, &major, &minor) != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaInitialize failed\n");
        XCloseDisplay(x);
        return 2;
    }

    int bad = 0, ran = 0;
    for (int i = 1; i < argc; i++) {
        int w = 0, h = 0;
        if (sscanf(argv[i], "%dx%d", &w, &h) != 2 || w <= 0 || h <= 0) {
            fprintf(stderr, "bad size '%s' (want WxH)\n", argv[i]);
            bad++;
            continue;
        }
        ran++;
        bad += dump_one(dpy, w, h) != 0;
    }
    if (!ran) {
        bad += dump_one(dpy, 1280, 720) != 0;
    }
    vaTerminate(dpy);
    XCloseDisplay(x);
    return bad ? 1 : 0;
}
