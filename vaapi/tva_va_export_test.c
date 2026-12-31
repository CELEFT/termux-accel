/*
 * tva_va_export_test.c - device test for vaExportSurfaceHandle(DRM_PRIME_2)
 *
 * SPDX-License-Identifier: MIT
 *
 * Requires a running native daemon that advertises ACCEL_CAP_DMABUF (built
 * with AHardwareBuffer support) and an X display.  Exercises the full path:
 *   surfaces created -> export triggers a session + control request -> driver
 *   upgrades surfaces to dma-buf-backed memory -> LockSurface writes a
 *   pattern -> VPP copies source to target -> exported fds are mmap'd as a
 *   separate mapping and checked byte-for-byte against the pattern.
 *
 * Run:
 *   LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 \
 *     vaapi/tva_va_export_test
 * Fallback check:
 *   TVA_VA_DMABUF=0 ... vaapi/tva_va_export_test   (expects UNSUPPORTED)
 *
 * Exit: number of failed checks (0 = PASS), 2 = setup failure.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

#define W 1300
#define H 730

static int n_pass, n_fail;

static void check(const char *name, int ok)
{
    printf("  %-6s %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) n_pass++; else n_fail++;
}

static uint8_t pat_y(int x, int y)
{
    return (uint8_t)((x * 5 + y * 3 + 17) & 0xff);
}

static uint8_t pat_uv(int x2, int y2, int c)
{
    return (uint8_t)((x2 * 7 + y2 * 11 + (c ? 0x80 : 0x20)) & 0xff);
}

static int fill_pattern(VADisplay dpy, VASurfaceID sid,
                        uint32_t *stride_out, uint32_t *uv_out)
{
    unsigned int fc = 0, ls = 0, cus = 0, cvs = 0, lo = 0, cuo = 0, cvo = 0,
                 bn = 0;
    void *ptr = NULL;
    VAStatus st = vaLockSurface(dpy, sid, &fc, &ls, &cus, &cvs, &lo, &cuo,
                                &cvo, &bn, &ptr);
    if (st != VA_STATUS_SUCCESS || !ptr || fc != VA_FOURCC_NV12 || !ls ||
        cuo != cvo)
        return -1;
    uint8_t *base = (uint8_t *)ptr;
    if ((size_t)lo + (size_t)ls * H > 0 && cuo < (size_t)ls * H)
        return -2;                      /* UV must not overlap Y rows */
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            base[(size_t)lo + (size_t)y * ls + x] = pat_y(x, y);
    for (int y = 0; y < H / 2; y++)
        for (int x = 0; x < W / 2; x++) {
            base[cuo + (size_t)y * cus + 2 * x]     = pat_uv(x, y, 0);
            base[cuo + (size_t)y * cus + 2 * x + 1] = pat_uv(x, y, 1);
        }
    *stride_out = ls;
    *uv_out = cuo;
    vaUnlockSurface(dpy, sid);
    return 0;
}

static int verify_pixels(const uint8_t *map, size_t size, uint32_t stride,
                         uint32_t uv_off)
{
    if ((size_t)uv_off + (size_t)stride * (H / 2) > size)
        return 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (map[(size_t)y * stride + x] != pat_y(x, y))
                return 0;
    for (int y = 0; y < H / 2; y++)
        for (int x = 0; x < W / 2; x++) {
            const uint8_t *p = map + uv_off + (size_t)y * stride + 2 * x;
            if (p[0] != pat_uv(x, y, 0) || p[1] != pat_uv(x, y, 1))
                return 0;
        }
    return 1;
}

static int fd_is_dmabuf(int fd)
{
    char link[64], target[256];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n <= 0)
        return 0;
    target[n] = '\0';
    return strstr(target, "dmabuf") != NULL;
}

static int run_vpp_copy(VADisplay dpy, VAContextID ctx, VASurfaceID src,
                        VASurfaceID dst)
{
    VAProcPipelineParameterBuffer p;
    memset(&p, 0, sizeof(p));
    p.surface = src;
    p.surface_color_standard = VAProcColorStandardBT601;
    p.output_color_standard = VAProcColorStandardBT601;
    p.filters = NULL;
    p.num_filters = 0;

    VAStatus st = vaBeginPicture(dpy, ctx, dst);
    if (st != VA_STATUS_SUCCESS)
        return -1;
    VABufferID pb = VA_INVALID_ID;
    st = vaCreateBuffer(dpy, ctx, VAProcPipelineParameterBufferType,
                        sizeof(p), 1, &p, &pb);
    if (st == VA_STATUS_SUCCESS)
        st = vaRenderPicture(dpy, ctx, &pb, 1);
    if (st == VA_STATUS_SUCCESS)
        st = vaEndPicture(dpy, ctx);
    if (pb != VA_INVALID_ID)
        vaDestroyBuffer(dpy, pb);
    if (st != VA_STATUS_SUCCESS)
        return -1;
    if (vaSyncSurface(dpy, dst) != VA_STATUS_SUCCESS)
        return -1;
    return 0;
}

static void check_desc_common(const char *tag,
                              const VADRMPRIMESurfaceDescriptor *d,
                              int expect_layers, uint32_t *stride_out,
                              uint32_t *uv_out)
{
    char name[128];
    struct stat st;
    snprintf(name, sizeof(name), "%s: fourcc/width/height", tag);
    check(name, d->fourcc == VA_FOURCC_NV12 && d->width == W && d->height == H);
    snprintf(name, sizeof(name), "%s: single object with valid fd", tag);
    check(name, d->num_objects == 1 && d->objects[0].fd >= 0 &&
                d->objects[0].size > 0 &&
                fstat(d->objects[0].fd, &st) == 0 &&
                st.st_size == (off_t)d->objects[0].size &&
                d->objects[0].drm_format_modifier == 0);
    snprintf(name, sizeof(name), "%s: fd is a dma-buf + CLOEXEC", tag);
    check(name, d->objects[0].fd >= 0 && fd_is_dmabuf(d->objects[0].fd) &&
                (fcntl(d->objects[0].fd, F_GETFD) & FD_CLOEXEC));
    snprintf(name, sizeof(name), "%s: layer count", tag);
    check(name, (int)d->num_layers == expect_layers);
    if (expect_layers == 2) {
        snprintf(name, sizeof(name), "%s: R8(Y)+GR88(UV) layers", tag);
        check(name, d->layers[0].drm_format == DRM_FMT_R8 &&
                    d->layers[0].num_planes == 1 &&
                    d->layers[0].object_index[0] == 0 &&
                    d->layers[0].offset[0] == 0 &&
                    d->layers[0].pitch[0] > 0 &&
                    d->layers[1].drm_format == DRM_FMT_GR88 &&
                    d->layers[1].num_planes == 1 &&
                    d->layers[1].object_index[0] == 0 &&
                    d->layers[1].offset[0] >= d->layers[0].pitch[0] * H &&
                    (d->layers[1].offset[0] & 1u) == 0 &&
                    d->layers[1].pitch[0] == d->layers[0].pitch[0]);
        *stride_out = d->layers[0].pitch[0];
        *uv_out = d->layers[1].offset[0];
    } else {
        snprintf(name, sizeof(name), "%s: composed NV12 2-plane layer", tag);
        check(name, d->layers[0].drm_format == DRM_FMT_NV12 &&
                    d->layers[0].num_planes == 2 &&
                    d->layers[0].object_index[0] == 0 &&
                    d->layers[0].object_index[1] == 0 &&
                    d->layers[0].offset[0] == 0 &&
                    d->layers[0].offset[1] >= d->layers[0].pitch[0] * H &&
                    (d->layers[0].offset[1] & 1u) == 0 &&
                    d->layers[0].pitch[0] > 0 &&
                    d->layers[0].pitch[1] == d->layers[0].pitch[0]);
        *stride_out = d->layers[0].pitch[0];
        *uv_out = d->layers[0].offset[1];
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *dm = getenv("TVA_VA_DMABUF");
    const int expect_disabled = dm && !strcmp(dm, "0");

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

    VAConfigID cfg = VA_INVALID_ID;
    VAContextID ctx = VA_INVALID_ID;
    VASurfaceID surf[2] = { VA_INVALID_SURFACE, VA_INVALID_SURFACE };
    VAStatus st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc,
                                 NULL, 0, &cfg);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateConfig(VideoProc) failed: 0x%x\n", st);
        goto setup_fail;
    }
    st = vaCreateContext(dpy, cfg, W, H, 0, NULL, 0, &ctx);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateContext failed: 0x%x\n", st);
        goto setup_fail;
    }
    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, W, H, surf, 2, NULL, 0);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateSurfaces failed: 0x%x\n", st);
        goto setup_fail;
    }

    VADRMPRIMESurfaceDescriptor sep;
    memset(&sep, 0, sizeof(sep));
    st = vaExportSurfaceHandle(dpy, surf[1],
                               VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                               VA_EXPORT_SURFACE_READ_ONLY |
                               VA_EXPORT_SURFACE_SEPARATE_LAYERS, &sep);

    if (expect_disabled) {
        check("TVA_VA_DMABUF=0: export refused with UNSUPPORTED_MEMORY_TYPE",
              st == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE &&
              sep.objects[0].fd == 0);
    } else {
        check("vaExportSurfaceHandle(DRM_PRIME_2/SEPARATE) succeeds",
              st == VA_STATUS_SUCCESS);
        if (st != VA_STATUS_SUCCESS) {
            printf("  export returned 0x%08x\n", (unsigned)st);
        } else {
            uint32_t stride = 0, uv_off = 0;
            check_desc_common("separate(initial)", &sep, 2, &stride, &uv_off);
            if (sep.objects[0].fd >= 0)
                close(sep.objects[0].fd);

            /* LockSurface must report the same layout the export descriptor
             * describes (surfaces were upgraded when the link opened). */
            unsigned int fc = 0, ls = 0, cus = 0, cvs = 0, lo = 0, cuo = 0,
                         cvo = 0, bn = 0;
            void *ptr = NULL;
            VAStatus lst = vaLockSurface(dpy, surf[1], &fc, &ls, &cus, &cvs,
                                         &lo, &cuo, &cvo, &bn, &ptr);
            check("LockSurface matches exported stride/uv_off",
                  lst == VA_STATUS_SUCCESS && ptr && fc == VA_FOURCC_NV12 &&
                  ls == stride && cuo == uv_off && cvo == uv_off && lo == 0);
            if (lst == VA_STATUS_SUCCESS)
                vaUnlockSurface(dpy, surf[1]);

            /* Fill source, run VPP 1:1 into dst, then read dst through a
             * freshly exported dma-buf fd. */
            uint32_t sstride = 0, suv = 0, dstride = 0, duv = 0;
            check("fill source surface pattern",
                  fill_pattern(dpy, surf[0], &sstride, &suv) == 0);
            check("VPP 1:1 copy source -> dst",
                  run_vpp_copy(dpy, ctx, surf[0], surf[1]) == 0);
            (void)dstride; (void)duv;

            memset(&sep, 0, sizeof(sep));
            st = vaExportSurfaceHandle(dpy, surf[1],
                                       VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY |
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &sep);
            check("export dst after VPP", st == VA_STATUS_SUCCESS);
            if (st == VA_STATUS_SUCCESS) {
                uint32_t stride2 = 0, uv2 = 0;
                check_desc_common("separate(after VPP)", &sep, 2,
                                  &stride2, &uv2);
                void *m = mmap(NULL, sep.objects[0].size,
                               PROT_READ, MAP_SHARED, sep.objects[0].fd, 0);
                check("mmap(exported fd) works", m != MAP_FAILED);
                if (m != MAP_FAILED) {
                    check("exported bytes equal VPP output pattern",
                          verify_pixels(m, sep.objects[0].size, stride2, uv2));
                    munmap(m, sep.objects[0].size);
                }
                close(sep.objects[0].fd);
            }

            /* COMPOSED_LAYERS on the same surface. */
            VADRMPRIMESurfaceDescriptor comp;
            memset(&comp, 0, sizeof(comp));
            st = vaExportSurfaceHandle(dpy, surf[1],
                                       VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY |
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &comp);
            check("export dst COMPOSED_LAYERS", st == VA_STATUS_SUCCESS);
            if (st == VA_STATUS_SUCCESS) {
                uint32_t cstride = 0, cuv = 0;
                check_desc_common("composed", &comp, 1, &cstride, &cuv);
                void *m = mmap(NULL, comp.objects[0].size, PROT_READ,
                               MAP_SHARED, comp.objects[0].fd, 0);
                check("composed mmap + pixels",
                      m != MAP_FAILED &&
                      verify_pixels(m, comp.objects[0].size, cstride, cuv));
                if (m != MAP_FAILED)
                    munmap(m, comp.objects[0].size);
                close(comp.objects[0].fd);
            }

            /* Negative cases. */
            VADRMPRIMESurfaceDescriptor bad;
            memset(&bad, 0, sizeof(bad));
            check("invalid surface -> INVALID_SURFACE",
                  vaExportSurfaceHandle(dpy, 999999,
                      VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                      VA_EXPORT_SURFACE_READ_ONLY |
                      VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                      &bad) == VA_STATUS_ERROR_INVALID_SURFACE);
            check("NULL descriptor -> INVALID_PARAMETER",
                  vaExportSurfaceHandle(dpy, surf[1],
                      VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                      VA_EXPORT_SURFACE_READ_ONLY |
                      VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                      NULL) == VA_STATUS_ERROR_INVALID_PARAMETER);
            check("unsupported mem_type -> UNSUPPORTED_MEMORY_TYPE",
                  vaExportSurfaceHandle(dpy, surf[1],
                      VA_SURFACE_ATTRIB_MEM_TYPE_VA,
                      VA_EXPORT_SURFACE_READ_ONLY |
                      VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                      &bad) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
            check("both layer flags -> INVALID_PARAMETER",
                  vaExportSurfaceHandle(dpy, surf[1],
                      VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                      VA_EXPORT_SURFACE_READ_ONLY |
                      VA_EXPORT_SURFACE_SEPARATE_LAYERS |
                      VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                      &bad) == VA_STATUS_ERROR_INVALID_PARAMETER);
        }
    }

    vaDestroySurfaces(dpy, surf, 2);
    vaDestroyContext(dpy, ctx);
    vaDestroyConfig(dpy, cfg);
    vaTerminate(dpy);
    XCloseDisplay(x);

    printf("\nexport summary: %d PASS, %d FAIL\n", n_pass, n_fail);
    return n_fail;

setup_fail:
    vaTerminate(dpy);
    XCloseDisplay(x);
    return 2;
}
