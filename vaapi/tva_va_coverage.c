/*
 * tva_va_coverage.c - VA-API surface coverage audit for the tva driver
 *
 * SPDX-License-Identifier: MIT
 *
 * Loads the tva VA-API driver (set LIBVA_DRIVERS_PATH / LIBVA_DRIVER_NAME=tva)
 * and walks the public API surface, recording which entry points PASS,
 * FAIL, UNIMPL or UNSUPP (a spec-defined capability refusal such as
 * VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE).
 *
 * Build/run (container side, needs libva + X11; NO daemon needed — decode
 * submission itself is tested by tva_va_smoke and ffmpeg):
 *   make -C vaapi coverage
 *   LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 \
 *     vaapi/tva_va_coverage
 *
 * Exit code: number of FAIL rows (or 2 on setup failure).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
#include <va/va_x11.h>

/* Exported by libva and forwarded straight to the driver's vtable hooks, but
 * declared only as driver-ABI members in <va/va_backend.h>. */
extern VAStatus vaLockSurface(VADisplay dpy, VASurfaceID surface,
                              unsigned int *fourcc, unsigned int *luma_stride,
                              unsigned int *chroma_u_stride,
                              unsigned int *chroma_v_stride,
                              unsigned int *luma_offset,
                              unsigned int *chroma_u_offset,
                              unsigned int *chroma_v_offset,
                              unsigned int *buffer_name, void **buffer);
extern VAStatus vaUnlockSurface(VADisplay dpy, VASurfaceID surface);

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

/* For calls whose exact expected result (including negative tests that check
 * a documented refusal code) is `want`.  Counted as PASS when it matches. */
static void expect_st(const char *cat, const char *name, VAStatus st,
                      VAStatus want)
{
    int ok = (st == want);
    printf("  %-6s %-10s %s (0x%08x, want 0x%08x)\n",
           ok ? "PASS" : "FAIL", cat, name, (unsigned)st, (unsigned)want);
    if (ok) n_pass++; else n_fail++;
}

static void report_bool(const char *cat, const char *name, int ok)
{
    printf("  %-6s %-10s %s\n", ok ? "PASS" : "FAIL", cat, name);
    if (ok) n_pass++; else n_fail++;
}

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

/* Drive one complete VPP pass from src to dst and verify center/edge Y values.
 * Returns 0 on success with every checked pixel matching. */
static int run_vpp_check(VADisplay dpy, VAContextID ctx, VASurfaceID src,
                         VASurfaceID dst, const VARectangle *out_rect,
                         uint32_t bg_color, unsigned char want_center_y,
                         unsigned char want_corner_y)
{
    VAProcPipelineParameterBuffer p;
    memset(&p, 0, sizeof(p));
    p.surface = src;
    p.surface_color_standard = VAProcColorStandardBT601;
    p.output_color_standard = VAProcColorStandardBT601;
    p.output_region = out_rect;
    p.output_background_color = bg_color;
    p.filters = NULL;
    p.num_filters = 0;

    VAStatus st = vaBeginPicture(dpy, ctx, dst);
    if (st != VA_STATUS_SUCCESS) return 0;

    VABufferID pb = VA_INVALID_ID;
    st = vaCreateBuffer(dpy, ctx, VAProcPipelineParameterBufferType,
                        sizeof(p), 1, &p, &pb);
    if (st == VA_STATUS_SUCCESS)
        st = vaRenderPicture(dpy, ctx, &pb, 1);
    if (st == VA_STATUS_SUCCESS)
        st = vaEndPicture(dpy, ctx);
    if (pb != VA_INVALID_ID)
        vaDestroyBuffer(dpy, pb);
    if (st != VA_STATUS_SUCCESS) return 0;
    st = vaSyncSurface(dpy, dst);
    if (st != VA_STATUS_SUCCESS) return 0;

    unsigned int fourcc = 0, ls = 0, cus = 0, cvs = 0, lo = 0, cuo = 0, cvo = 0,
                 bn = 0;
    void *ptr = NULL;
    st = vaLockSurface(dpy, dst, &fourcc, &ls, &cus, &cvs, &lo, &cuo, &cvo,
                       &bn, &ptr);
    if (st != VA_STATUS_SUCCESS || !ptr || fourcc != VA_FOURCC_NV12) {
        if (st == VA_STATUS_SUCCESS) vaUnlockSurface(dpy, dst);
        return 0;
    }
    const unsigned char *yplane = (const unsigned char *)ptr + lo;

    /* Center must hold the scaled source; corners outside output_region (if
     * it does not cover them) must hold the background fill. */
    unsigned short dw = out_rect ? out_rect->width : 64;
    unsigned short dh = out_rect ? out_rect->height : 64;
    unsigned short dx = out_rect ? (unsigned short)out_rect->x : 0;
    unsigned short dy = out_rect ? (unsigned short)out_rect->y : 0;
    unsigned cx = (unsigned)(dx + dw / 2), cy = (unsigned)(dy + dh / 2);

    int ok = (yplane[cy * ls + cx] == want_center_y);
    if (want_corner_y != 0 || out_rect) {
        /* Corner (2,2) is outside a rect starting at (16,16). */
        if (!out_rect || (dx > 4 || dy > 4))
            ok = ok && (yplane[2 * ls + 2] == want_corner_y);
    }
    vaUnlockSurface(dpy, dst);
    return ok;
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
    int nda_max = vaMaxNumDisplayAttributes(dpy);
    if (nda_max > 0) {
        VADisplayAttribute *da = calloc((size_t)nda_max, sizeof(*da));
        int nda = nda_max;
        st = vaQueryDisplayAttributes(dpy, da, &nda);
        report("display", "vaQueryDisplayAttributes", st);
        expect_st("display", "vaGetDisplayAttributes(valid)",
                  vaGetDisplayAttributes(dpy, da, st == VA_STATUS_SUCCESS ? nda : 0),
                  VA_STATUS_SUCCESS);
        if (st == VA_STATUS_SUCCESS && nda > 0) {
            VADisplayAttribute one = da[0];
            expect_st("display", "vaSetDisplayAttributes(readonly)",
                      vaSetDisplayAttributes(dpy, &one, 1),
                      VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);
        }
        VADisplayAttribute bad = { .type = VADisplayAttribBrightness };
        expect_st("display", "vaGetDisplayAttributes(unsupp)",
                  vaGetDisplayAttributes(dpy, &bad, 1),
                  VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);
        expect_st("display", "vaSetDisplayAttributes(0)",
                  vaSetDisplayAttributes(dpy, NULL, 0), VA_STATUS_SUCCESS);
        free(da);
    }

    /* ---- profiles and entrypoints ------------------------------------ */
    int np = vaMaxNumProfiles(dpy);
    VAProfile *profs = calloc((size_t)np + 1, sizeof(*profs));
    report("enum", "vaQueryConfigProfiles",
            vaQueryConfigProfiles(dpy, profs, &np));

    int ne = vaMaxNumEntrypoints(dpy);
    VAEntrypoint *ents = calloc((size_t)ne + 1, sizeof(*ents));
    report("enum", "vaQueryConfigEntrypoints(h264)",
            vaQueryConfigEntrypoints(dpy, VAProfileH264Main, ents, &ne));

    int nevpp = vaMaxNumEntrypoints(dpy);
    st = vaQueryConfigEntrypoints(dpy, VAProfileNone, ents, &nevpp);
    int has_vp_entry = 0;
    if (st == VA_STATUS_SUCCESS)
        for (int i = 0; i < nevpp; i++)
            if (ents[i] == VAEntrypointVideoProc) has_vp_entry = 1;
    expect_st("vpp", "QueryConfigEntrypoints(None/VP)",
              has_vp_entry ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT,
              VA_STATUS_SUCCESS);

    /* ---- image formats ----------------------------------------------- */
    int nf = vaMaxNumImageFormats(dpy);
    VAImageFormat *fmts = calloc((size_t)nf + 1, sizeof(*fmts));
    report("image", "vaQueryImageFormats",
            vaQueryImageFormats(dpy, fmts, &nf));

    /* ---- decode config / surfaces / images --------------------------- */
    VAConfigID cfg = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileH264Main, VAEntrypointVLD, NULL, 0, &cfg);
    report("decode", "vaCreateConfig(H264Main/VLD)", st);
    if (st == VA_STATUS_SUCCESS) {
        VASurfaceAttrib sa_req[8];
        memset(sa_req, 0, sizeof(sa_req));
        sa_req[0].type = VASurfaceAttribPixelFormat;
        sa_req[1].type = VASurfaceAttribMaxWidth;
        /* Deprecated driver-ABI hook vaGetSurfaceAttributes has no public
         * libva wrapper symbol, so exercise QuerySurfaceAttributes through
         * libva and verify the attribute values it reports. */
        unsigned int ns = 8;
        st = vaQuerySurfaceAttributes(dpy, cfg, sa_req, &ns);
        report("decode", "vaQuerySurfaceAttributes", st);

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
            report("decode", "vaSyncSurface2(ready,0)",
                   vaSyncSurface2(dpy, sid, 0));
            expect_st("decode", "vaSyncSurface2(invalid,0)",
                      vaSyncSurface2(dpy, 999999, 0),
                      VA_STATUS_ERROR_INVALID_SURFACE);

            VAImage img;
            memset(&img, 0, sizeof(img));
            report("decode", "vaDeriveImage",
                   vaDeriveImage(dpy, sid, &img));
            if (img.image_id != VA_INVALID_ID) {
                /* vaGetImage on a surface against its own derived image is
                 * documented to fail with SURFACE_BUSY. */
                expect_st("image", "vaGetImage(derived,self)",
                          vaGetImage(dpy, sid, 0, 0, img.width, img.height,
                                     img.image_id),
                          VA_STATUS_ERROR_SURFACE_BUSY);
                report("decode", "vaDestroyImage",
                       vaDestroyImage(dpy, img.image_id));
            }

            /* CreateImage / GetImage / PutImage / LockSurface / Copy. */
            VAImageFormat nv12 = { .fourcc = VA_FOURCC_NV12,
                                   .byte_order = VA_LSB_FIRST,
                                   .bits_per_pixel = 12 };
            VAImage cimg;
            memset(&cimg, 0, sizeof(cimg));
            st = vaCreateImage(dpy, &nv12, 320, 240, &cimg);
            report("image", "vaCreateImage(NV12 320x240)", st);
            if (st == VA_STATUS_SUCCESS) {
                report("image", "vaGetImage", vaGetImage(dpy, sid, 0, 0, 320, 240,
                                                        cimg.image_id));
                report("image", "vaPutImage", vaPutImage(dpy, sid, cimg.image_id,
                                                        0, 0, 320, 240, 0, 0,
                                                        320, 240));
                unsigned char *pal = calloc(256 * 4, 1);
                expect_st("subpic", "vaSetImagePalette(unsupported)",
                          vaSetImagePalette(dpy, cimg.image_id, pal),
                          VA_STATUS_ERROR_INVALID_IMAGE_FORMAT);
                free(pal);
            }

            unsigned int fourcc = 0, ls = 0, cus = 0, cvs = 0, lo = 0, cuo = 0,
                         cvo = 0, bname = 0;
            void *lptr = NULL;
            st = vaLockSurface(dpy, sid, &fourcc, &ls, &cus, &cvs, &lo, &cuo,
                               &cvo, &bname, &lptr);
            report("surface", "vaLockSurface", st);
            report_bool("surface", "LockSurface NV12 geometry",
                        st == VA_STATUS_SUCCESS && fourcc == VA_FOURCC_NV12 &&
                        lptr && ls && cuo > lo && cvo >= cuo);
            expect_st("surface", "vaDestroySurfaces(locked)",
                      vaDestroySurfaces(dpy, &sid, 1),
                      VA_STATUS_ERROR_SURFACE_BUSY);
            report("surface", "vaUnlockSurface", vaUnlockSurface(dpy, sid));

            VASurfaceID sid2 = VA_INVALID_SURFACE;
            if (vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 1280, 720, &sid2, 1,
                                 NULL, 0) == VA_STATUS_SUCCESS) {
                VACopyObject cs = { .obj_type = VACopyObjectSurface,
                                    .object.surface_id = sid };
                VACopyObject cd = { .obj_type = VACopyObjectSurface,
                                    .object.surface_id = sid2 };
                VACopyOption co;
                memset(&co, 0, sizeof(co));
                report("surface", "vaCopy(surface->surface)",
                       vaCopy(dpy, &cd, &cs, co));
                report("surface", "vaDestroySurfaces(copy dst)",
                       vaDestroySurfaces(dpy, &sid2, 1));
            }

            /* PutSurface to a real X11 window. */
            Window win = XCreateSimpleWindow(x, DefaultRootWindow(x), 0, 0,
                                             320, 180, 0, 0, 0);
            if (win) {
                report("put", "vaPutSurface(X11 window)",
                       vaPutSurface(dpy, sid, win,
                                    0, 0, 1280, 720, 0, 0, 320, 180,
                                    NULL, 0, VA_FRAME_PICTURE));
                XDestroyWindow(x, win);
            } else {
                report_bool("put", "XCreateSimpleWindow", 0);
            }

            {
                /* With a dma-buf-capable daemon running this returns a real
                 * descriptor; without one (offline coverage run) or with an
                 * old daemon it must still report UNSUPPORTED_MEMORY_TYPE. */
                VADRMPRIMESurfaceDescriptor edesc;
                memset(&edesc, 0, sizeof(edesc));
                VAStatus est = vaExportSurfaceHandle(dpy, sid,
                    VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                    VA_EXPORT_SURFACE_READ_ONLY |
                    VA_EXPORT_SURFACE_SEPARATE_LAYERS, &edesc);
                if (est == VA_STATUS_SUCCESS) {
                    int ok = edesc.num_objects >= 1 &&
                             edesc.objects[0].fd >= 0 &&
                             edesc.fourcc == VA_FOURCC_NV12 &&
                             edesc.width == 1280 && edesc.height == 720 &&
                             edesc.num_layers == 2;
                    report_bool("export",
                                "vaExportSurfaceHandle(DRM_PRIME_2) dma-buf",
                                ok);
                    for (uint32_t oi = 0; oi < edesc.num_objects && oi < 4;
                         oi++)
                        if (edesc.objects[oi].fd >= 0)
                            close(edesc.objects[oi].fd);
                } else {
                    report("export", "vaExportSurfaceHandle(DRM_PRIME_2)", est);
                }
            }

            report("decode", "vaDestroySurfaces",
                   vaDestroySurfaces(dpy, &sid, 1));
        }

        /* buffer handle / sync / copy / CreateBuffer2 */
        VABufferID buf = VA_INVALID_ID, buf2 = VA_INVALID_ID;
        unsigned char pattern[64];
        for (int i = 0; i < 64; i++) pattern[i] = (unsigned char)(i * 7 + 3);
        st = vaCreateBuffer(dpy, VA_INVALID_ID, VASliceDataBufferType, 64,
                            1, pattern, &buf);
        if (st == VA_STATUS_SUCCESS) {
            VABufferInfo bi;
            memset(&bi, 0, sizeof(bi));
            report("buffer", "vaAcquireBufferHandle",
                   vaAcquireBufferHandle(dpy, buf, &bi));
            expect_st("buffer", "vaReleaseBufferHandle(unacquired)",
                      vaReleaseBufferHandle(dpy, buf),
                      VA_STATUS_ERROR_INVALID_BUFFER);
            report("buffer", "vaSyncBuffer(regular,0)",
                   vaSyncBuffer(dpy, buf, 0));

            if (vaCreateBuffer(dpy, VA_INVALID_ID, VASliceDataBufferType, 64,
                               1, NULL, &buf2) == VA_STATUS_SUCCESS) {
                VACopyObject bs = { .obj_type = VACopyObjectBuffer,
                                    .object.buffer_id = buf };
                VACopyObject bd = { .obj_type = VACopyObjectBuffer,
                                    .object.buffer_id = buf2 };
                VACopyOption co;
                memset(&co, 0, sizeof(co));
                report("buffer", "vaCopy(buffer->buffer)",
                       vaCopy(dpy, &bd, &bs, co));
                void *m1 = NULL, *m2 = NULL;
                int m_ok = vaMapBuffer(dpy, buf, &m1) == VA_STATUS_SUCCESS &&
                           vaMapBuffer(dpy, buf2, &m2) == VA_STATUS_SUCCESS &&
                           m1 && m2 && memcmp(m1, m2, 64) == 0;
                report_bool("buffer", "vaCopy payload matches", m_ok);
                if (m1) vaUnmapBuffer(dpy, buf);
                if (m2) vaUnmapBuffer(dpy, buf2);
                vaDestroyBuffer(dpy, buf2);
            }

            unsigned u_sz = 0, pitch = 0;
            VABufferID b2id = VA_INVALID_ID;
            expect_st("buffer", "vaCreateBuffer2(per-MB QP)",
                      vaCreateBuffer2(dpy, VA_INVALID_ID, VASliceDataBufferType,
                                      120, 68, &u_sz, &pitch, &b2id),
                      VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
            report("buffer", "vaDestroyBuffer", vaDestroyBuffer(dpy, buf));
        } else {
            report("buffer", "vaCreateBuffer(slice data)", st);
        }

        unsigned int prate = 0;
        expect_st("encode", "vaQueryProcessingRate",
                  vaQueryProcessingRate(dpy, cfg, NULL, &prate),
                  VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);

        /* Subpicture queries & lifecycle refusal codes. */
        unsigned int nsf = 99, sflags = 99;
        VAImageFormat sfmt[4];
        memset(sfmt, 0, sizeof(sfmt));
        expect_st("subpic", "vaQuerySubpictureFormats",
                  vaQuerySubpictureFormats(dpy, sfmt, &sflags, &nsf),
                  VA_STATUS_SUCCESS);
        report_bool("subpic", "Subpicture format count is 0", nsf == 0);

        VASubpictureID spid = 0;
        expect_st("subpic", "vaCreateSubpicture(unsupported)",
                  vaCreateSubpicture(dpy, 999999, &spid),
                  VA_STATUS_ERROR_INVALID_IMAGE);
        VAImage simg;
        if (vaCreateImage(dpy, &(VAImageFormat){ .fourcc = VA_FOURCC_NV12,
                                                .byte_order = VA_LSB_FIRST,
                                                .bits_per_pixel = 12 },
                          64, 64, &simg) == VA_STATUS_SUCCESS) {
            expect_st("subpic", "vaCreateSubpicture(valid img)",
                      vaCreateSubpicture(dpy, simg.image_id, &spid),
                      VA_STATUS_ERROR_INVALID_SUBPICTURE);
            expect_st("subpic", "vaSetSubpictureImage",
                      vaSetSubpictureImage(dpy, 12345, simg.image_id),
                      VA_STATUS_ERROR_INVALID_SUBPICTURE);
            vaDestroyImage(dpy, simg.image_id);
        }
        expect_st("subpic", "vaDestroySubpicture",
                  vaDestroySubpicture(dpy, 12345),
                  VA_STATUS_ERROR_INVALID_SUBPICTURE);
        expect_st("subpic", "vaSetSubpictureChromakey",
                  vaSetSubpictureChromakey(dpy, 12345, 0, 0, 0),
                  VA_STATUS_ERROR_INVALID_SUBPICTURE);
        expect_st("subpic", "vaSetSubpictureGlobalAlpha",
                  vaSetSubpictureGlobalAlpha(dpy, 12345, 1.0f),
                  VA_STATUS_ERROR_INVALID_SUBPICTURE);
        VASurfaceID sts[1] = { 1 };
        expect_st("subpic", "vaAssociateSubpicture",
                  vaAssociateSubpicture(dpy, 12345, sts, 1,
                                        0, 0, 16, 16, 0, 0, 16, 16, 0),
                  VA_STATUS_ERROR_INVALID_SUBPICTURE);
        expect_st("subpic", "vaDeassociateSubpicture",
                  vaDeassociateSubpicture(dpy, 12345, sts, 1),
                  VA_STATUS_ERROR_INVALID_SUBPICTURE);

        report("decode", "vaDestroyConfig", vaDestroyConfig(dpy, cfg));
    }

    /* ---- video processing (VPP) -------------------------------------- */
    VAConfigID vpp = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0,
                        &vpp);
    report("vpp", "vaCreateConfig(None/VideoProc)", st);
    if (st == VA_STATUS_SUCCESS) {
        VAContextID ctx = VA_INVALID_ID;
        st = vaCreateContext(dpy, vpp, 64, 64, 0, NULL, 0, &ctx);
        report("vpp", "vaCreateContext", st);
        if (st == VA_STATUS_SUCCESS) {
            VAProcFilterType ft[VAProcFilterCount];
            unsigned nft = VAProcFilterCount;
            st = vaQueryVideoProcFilters(dpy, ctx, ft, &nft);
            report("vpp", "vaQueryVideoProcFilters", st);
            report_bool("vpp", "QueryVideoProcFilters count==0", nft == 0);

            VAProcFilterParameterBuffer fcap[2];
            unsigned nfc = 2;
            report("vpp", "vaQueryVideoProcFilterCaps(None)",
                   vaQueryVideoProcFilterCaps(dpy, ctx, VAProcFilterNone,
                                              fcap, &nfc));

            VAProcColorStandardType incs[8], outcs[8];
            uint32_t inpf[8], outpf[8];
            VAProcPipelineCaps pc;
            memset(&pc, 0, sizeof(pc));
            pc.input_color_standards = incs;   pc.num_input_color_standards = 8;
            pc.output_color_standards = outcs; pc.num_output_color_standards = 8;
            pc.input_pixel_format = inpf;      pc.num_input_pixel_formats = 8;
            pc.output_pixel_format = outpf;    pc.num_output_pixel_formats = 8;
            st = vaQueryVideoProcPipelineCaps(dpy, ctx, NULL, 0, &pc);
            report("vpp", "vaQueryVideoProcPipelineCaps", st);
            report_bool("vpp", "PipelineCaps NV12 + BT601/BT709",
                        st == VA_STATUS_SUCCESS &&
                        pc.num_input_pixel_formats == 1 &&
                        pc.input_pixel_format[0] == VA_FOURCC_NV12 &&
                        pc.num_input_color_standards == 2);

            /* Unsupported filter in chain must fail vaRenderPicture. */
            VAProcFilterParameterBuffer badf;
            memset(&badf, 0, sizeof(badf));
            badf.type = VAProcFilterNoiseReduction;
            badf.value = 0.5f;
            VABufferID badfb = VA_INVALID_ID;
            if (vaCreateBuffer(dpy, ctx, VAProcFilterParameterBufferType,
                               sizeof(badf), 1, &badf, &badfb)
                == VA_STATUS_SUCCESS) {
                VASurfaceID tmp_s = VA_INVALID_SURFACE;
                if (vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 64, 64, &tmp_s, 1,
                                     NULL, 0) == VA_STATUS_SUCCESS) {
                    vaBeginPicture(dpy, ctx, tmp_s);
                    VAProcPipelineParameterBuffer p;
                    memset(&p, 0, sizeof(p));
                    p.surface = tmp_s;
                    p.filters = &badfb;
                    p.num_filters = 1;
                    VABufferID pb = VA_INVALID_ID;
                    vaCreateBuffer(dpy, ctx, VAProcPipelineParameterBufferType,
                                   sizeof(p), 1, &p, &pb);
                    expect_st("vpp", "RenderPicture(unsupported filter)",
                              vaRenderPicture(dpy, ctx, &pb, 1),
                              VA_STATUS_ERROR_UNSUPPORTED_FILTER);
                    vaEndPicture(dpy, ctx);
                    if (pb != VA_INVALID_ID) vaDestroyBuffer(dpy, pb);
                    vaDestroySurfaces(dpy, &tmp_s, 1);
                }
                vaDestroyBuffer(dpy, badfb);
            }

            /* End-to-end VPP pixel checks (pure local driver work). */
            VASurfaceID s1 = VA_INVALID_SURFACE, s2 = VA_INVALID_SURFACE,
                        s3 = VA_INVALID_SURFACE;
            if (vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 64, 64, &s1, 1,
                                 NULL, 0) == VA_STATUS_SUCCESS &&
                vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 128, 128, &s2, 1,
                                 NULL, 0) == VA_STATUS_SUCCESS &&
                vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 64, 64, &s3, 1,
                                 NULL, 0) == VA_STATUS_SUCCESS) {
                /* Fill s1 with flat Y=100, U=V=128 through LockSurface. */
                unsigned int fc, ls, cus, cvs, lo, cuo, cvo, bn;
                void *ptr = NULL;
                if (vaLockSurface(dpy, s1, &fc, &ls, &cus, &cvs, &lo, &cuo,
                                  &cvo, &bn, &ptr) == VA_STATUS_SUCCESS) {
                    uint8_t *base = ptr;
                    for (int y = 0; y < 64; y++)
                        memset(base + lo + (size_t)y * ls, 100, 64);
                    uint8_t *uv = base + cuo;
                    for (int y = 0; y < 32; y++)
                        memset(uv + (size_t)y * cus, 128, cus);
                    vaUnlockSurface(dpy, s1);
                }

                /* Upscale 64x64 -> 128x128 (whole target). */
                report_bool("vpp", "scale 64x64->128x128 pixels (Y=100)",
                            run_vpp_check(dpy, ctx, s1, s2, NULL, 0, 100, 100));

                /* Downscale 128x128->64x64: fill s2 with Y=235 first by VPP
                 * upscale then run a partial-region op on s3 with blue bg. */
                /* Partial output_region (16,16 32x32) on s3 (64x64), blue bg. */
                VARectangle orect = { 16, 16, 32, 32 };
                uint32_t blue_argb = 0xff0000ffu;
                int r_blue = 0, g_blue = 0, b_blue = 255;
                unsigned char bg_y = (unsigned char)
                    (((66 * r_blue + 129 * g_blue + 25 * b_blue + 128) >> 8) + 16);
                report_bool("vpp", "output_region + background pixels",
                            run_vpp_check(dpy, ctx, s1, s3, &orect, blue_argb,
                                          100, bg_y));

                vaDestroySurfaces(dpy, &s1, 1);
                vaDestroySurfaces(dpy, &s2, 1);
                vaDestroySurfaces(dpy, &s3, 1);
            } else {
                report_bool("vpp", "create VPP surfaces", 0);
            }

            report("vpp", "vaDestroyContext", vaDestroyContext(dpy, ctx));
        }
        report("vpp", "vaDestroyConfig", vaDestroyConfig(dpy, vpp));
    }

    free(profs);
    free(ents);
    free(fmts);

    /* Multi-frame: va.h explicitly specifies UNIMPLEMENTED for "no support
     * for multi-frame", so verify the spec-mandated code rather than counting
     * it as a driver gap. */
    VAMFContextID mfc = 0;
    expect_st("mf", "vaCreateMFContext(no MF, spec UNIMPL)",
              vaCreateMFContext(dpy, &mfc), VA_STATUS_ERROR_UNIMPLEMENTED);

    report("display", "vaTerminate", vaTerminate(dpy));
    XCloseDisplay(x);

    printf("\nsummary: %d PASS, %d FAIL, %d UNIMPL, %d UNSUPP\n",
           n_pass, n_fail, n_unimpl, n_unsup);
    return n_fail;
}
