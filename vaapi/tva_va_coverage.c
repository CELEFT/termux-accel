/*
 * tva_va_coverage.c - VA-API surface coverage audit for the tva driver
 *
 * SPDX-License-Identifier: MIT
 *
 * Loads the tva VA-API driver (set LIBVA_DRIVERS_PATH / LIBVA_DRIVER_NAME=tva)
 * and walks the public API surface, recording which entry points are
 * IMPLEMENTED / UNIMPLEMENTED / UNSUPPORTED / FAIL.  The output is the gap
 * list that drives doc/VAAPI-FULL-AND-VKVIDEO-DESIGN.md Phase 1..3.
 *
 * Build/run (container side, needs libva + X11):
 *   make -C vaapi coverage
 *   LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 \
 *     vaapi/tva_va_coverage
 *
 * Exit code: number of FAIL rows (UNIMPLEMENTED/UNSUPPORTED are reported but
 * do not fail the run; they are the gap list).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <X11/Xlib.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
#include <va/va_x11.h>

static int n_pass, n_fail, n_unimpl, n_unsup;

static void report(const char *cat, const char *name, VAStatus st)
{
    const char *tag;
    switch (st) {
    case VA_STATUS_SUCCESS:               tag = "PASS";   n_pass++;   break;
    case VA_STATUS_ERROR_UNIMPLEMENTED:   tag = "UNIMPL"; n_unimpl++; break;
    case VA_STATUS_ERROR_UNSUPPORTED_PROFILE:
    case VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT:
    case VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT:
    case VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE:
    case VA_STATUS_ERROR_UNSUPPORTED_FILTER:
    case VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE:
    case VA_STATUS_ERROR_ATTR_NOT_SUPPORTED: tag = "UNSUPP"; n_unsup++;  break;
    default:                              tag = "FAIL";   n_fail++;   break;
    }
    printf("  %-6s %-10s %s (0x%08x)\n", tag, cat, name, (unsigned)st);
}

/* Report an int-valued capability (PASS when > 0). */
static void report_int(const char *cat, const char *name, int v)
{
    if (v > 0) {
        n_pass++;
        printf("  PASS   %-10s %s = %d\n", cat, name, v);
    } else {
        n_fail++;
        printf("  FAIL   %-10s %s = %d\n", cat, name, v);
    }
}

int main(void)
{
    Display *x = XOpenDisplay(NULL);
    if (!x) {
        fprintf(stderr, "XOpenDisplay failed (set DISPLAY)\n");
        return 2;
    }
    VADisplay dpy = vaGetDisplay(x);
    if (!dpy) {
        fprintf(stderr, "vaGetDisplay failed\n");
        XCloseDisplay(x);
        return 2;
    }

    int maj = 0, min = 0;
    VAStatus st = vaInitialize(dpy, &maj, &min);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaInitialize failed: 0x%x (is the tva driver loaded?)\n",
                (unsigned)st);
        vaTerminate(dpy);
        XCloseDisplay(x);
        return 2;
    }
    printf("vendor: %s, libva %d.%d\n\n", vaQueryVendorString(dpy), maj, min);

    /* ---- display / max numbers --------------------------------------- */
    report_int("display", "vaMaxNumProfiles", vaMaxNumProfiles(dpy));
    report_int("display", "vaMaxNumEntrypoints", vaMaxNumEntrypoints(dpy));
    report_int("display", "vaMaxNumConfigAttributes",
               vaMaxNumConfigAttributes(dpy));
    report_int("display", "vaMaxNumImageFormats", vaMaxNumImageFormats(dpy));
    report_int("display", "vaMaxNumSubpictureFormats",
               vaMaxNumSubpictureFormats(dpy));
    report_int("display", "vaMaxNumDisplayAttributes",
               vaMaxNumDisplayAttributes(dpy));

    /* ---- display attributes ------------------------------------------ */
    int nda = vaMaxNumDisplayAttributes(dpy);
    if (nda > 0) {
        VADisplayAttribute *da = calloc((size_t)nda, sizeof(*da));
        report("display", "vaQueryDisplayAttributes",
               vaQueryDisplayAttributes(dpy, da, &nda));
        if (nda > 0)
            report("display", "vaGetDisplayAttributes",
                   vaGetDisplayAttributes(dpy, da, nda));
        free(da);
    }

    /* ---- profiles and entrypoints ------------------------------------ */
    int np = vaMaxNumProfiles(dpy);
    VAProfile *profs = calloc((size_t)np + 1, sizeof(*profs));
    report("enum", "vaQueryConfigProfiles",
            vaQueryConfigProfiles(dpy, profs, &np));
    printf("  profiles: %d (", np);
    for (int i = 0; i < np; i++)
        printf("%s%d", i ? " " : "", (int)profs[i]);
    printf(")\n");

    int ne = vaMaxNumEntrypoints(dpy);
    VAEntrypoint *ents = calloc((size_t)ne + 1, sizeof(*ents));
    report("enum", "vaQueryConfigEntrypoints(h264)",
            vaQueryConfigEntrypoints(dpy, VAProfileH264Main, ents, &ne));
    printf("  entrypoints(H264Main): %d (", ne);
    for (int i = 0; i < ne; i++)
        printf("%s%d", i ? " " : "", (int)ents[i]);
    printf(")\n");

    /* ---- image formats ----------------------------------------------- */
    int nf = vaMaxNumImageFormats(dpy);
    VAImageFormat *fmts = calloc((size_t)nf + 1, sizeof(*fmts));
    report("image", "vaQueryImageFormats",
            vaQueryImageFormats(dpy, fmts, &nf));
    printf("  image formats: %d (", nf);
    for (int i = 0; i < nf; i++)
        printf("%s0x%08x", i ? " " : "", fmts[i].fourcc);
    printf(")\n");

    /* ---- decode config / surfaces / images --------------------------- */
    VAConfigID cfg = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileH264Main, VAEntrypointVLD, NULL, 0, &cfg);
    report("decode", "vaCreateConfig(H264Main/VLD)", st);
    if (st == VA_STATUS_SUCCESS) {
        int na = 0;
        st = vaQuerySurfaceAttributes(dpy, cfg, NULL, (unsigned *)&na);
        if (st == VA_STATUS_ERROR_MAX_NUM_EXCEEDED) {
            VASurfaceAttrib *sa = calloc((size_t)na, sizeof(*sa));
            unsigned u = (unsigned)na;
            st = vaQuerySurfaceAttributes(dpy, cfg, sa, &u);
            report("decode", "vaQuerySurfaceAttributes", st);
            for (unsigned i = 0; i < u && i < (unsigned)na; i++)
                printf("  surface attrib %u: type=0x%x value=0x%x flags=0x%x\n",
                       i, sa[i].type, sa[i].value.value.i, sa[i].flags);
            free(sa);
        } else {
            report("decode", "vaQuerySurfaceAttributes(count)", st);
        }

        VASurfaceID sid = VA_INVALID_SURFACE;
        st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 1280, 720, &sid, 1,
                              NULL, 0);
        report("decode", "vaCreateSurfaces(YUV420 720p)", st);
        if (st == VA_STATUS_SUCCESS) {
            VASurfaceStatus sstat = 0;
            report("decode", "vaQuerySurfaceStatus",
                   vaQuerySurfaceStatus(dpy, sid, &sstat));
            void *info = NULL;
            report("decode", "vaQuerySurfaceError",
                   vaQuerySurfaceError(dpy, sid,
                                       VA_STATUS_ERROR_DECODING_ERROR, &info));

            VAImage img;
            memset(&img, 0, sizeof(img));
            report("decode", "vaDeriveImage",
                   vaDeriveImage(dpy, sid, &img));
            if (img.image_id != VA_INVALID_ID)
                report("decode", "vaDestroyImage",
                       vaDestroyImage(dpy, img.image_id));

            /* export / handle: currently the known UNIMPLEMENTED block. */
            VADRMPRIMESurfaceDescriptor desc;
            memset(&desc, 0, sizeof(desc));
            report("export", "vaExportSurfaceHandle(DRM_PRIME_2)",
                   vaExportSurfaceHandle(dpy, sid,
                       VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                       VA_EXPORT_SURFACE_READ_ONLY |
                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                       &desc));
            report("export", "vaDestroySurfaces",
                   vaDestroySurfaces(dpy, &sid, 1));
        }

        /* buffer handle (decode buffer on the VLD config) */
        VABufferID buf = VA_INVALID_ID;
        st = vaCreateBuffer(dpy, VA_INVALID_ID, VASliceDataBufferType, 1024,
                            1, NULL, &buf);
        if (st == VA_STATUS_SUCCESS) {
            VABufferInfo bi;
            memset(&bi, 0, sizeof(bi));
            report("buffer", "vaAcquireBufferHandle",
                   vaAcquireBufferHandle(dpy, buf, &bi));
            report("buffer", "vaReleaseBufferHandle",
                   vaReleaseBufferHandle(dpy, buf));
            report("buffer", "vaDestroyBuffer", vaDestroyBuffer(dpy, buf));
        } else {
            report("buffer", "vaCreateBuffer(slice data)", st);
        }

        report("decode", "vaDestroyConfig", vaDestroyConfig(dpy, cfg));
    }

    /* ---- video processing (VPP) -------------------------------------- */
    VAConfigID vpp = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0,
                        &vpp);
    report("vpp", "vaCreateConfig(None/VideoProc)", st);
    if (st == VA_STATUS_SUCCESS) {
        VAContextID ctx = VA_INVALID_ID;
        st = vaCreateContext(dpy, vpp, 1280, 720, 0, NULL, 0, &ctx);
        report("vpp", "vaCreateContext", st);
        if (st == VA_STATUS_SUCCESS) {
            VAProcFilterType ft[VAProcFilterCount];
            unsigned nft = VAProcFilterCount;
            report("vpp", "vaQueryVideoProcFilters",
                   vaQueryVideoProcFilters(dpy, ctx, ft, &nft));
            unsigned caps = 1;
            report("vpp", "vaQueryVideoProcFilterCaps(None)",
                   vaQueryVideoProcFilterCaps(dpy, ctx, VAProcFilterNone,
                                              NULL, &caps));
            VAProcPipelineCaps pc;
            memset(&pc, 0, sizeof(pc));
            report("vpp", "vaQueryVideoProcPipelineCaps",
                   vaQueryVideoProcPipelineCaps(dpy, ctx, NULL, 0, &pc));
            report("vpp", "vaDestroyContext", vaDestroyContext(dpy, ctx));
        }
        report("vpp", "vaDestroyConfig", vaDestroyConfig(dpy, vpp));
    }

    free(profs);
    free(ents);
    free(fmts);

    report("display", "vaTerminate", vaTerminate(dpy));
    XCloseDisplay(x);

    printf("\nsummary: %d PASS, %d FAIL, %d UNIMPL, %d UNSUPP\n",
           n_pass, n_fail, n_unimpl, n_unsup);
    return n_fail;
}
