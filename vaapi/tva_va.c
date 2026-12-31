/*
 * tva_va.c - the termux-accel VA-API driver (decode side)
 *
 * SPDX-License-Identifier: MIT
 *
 * libva dlopen()s this .so, calls __vaDriverInit_1_23() and thereafter routes
 * every VA-API call here.  See tva_va.h for why the driver is standalone and
 * why it never opens /dev/dri.
 *
 * THE ONE DESIGN DECISION THAT MATTERS
 *
 * Decoded frames must be paired with the surface the application submitted
 * for them.  With B-frames, MediaCodec emits frames in DISPLAY order while
 * the application created its VA surfaces in DECODE order, so "hand back the
 * Nth output to the Nth surface" is wrong and the error only becomes visible
 * on screen.
 *
 * The protocol already solves this: the daemon passes the submission's seq to
 * MediaCodec as presentationTimeUs and reads it back off the output frame
 * (src/backend_mediacodec.c), so every ACCEL_KIND_VIDEO frame carries the seq
 * of the exact submission that produced it.  We record which surface each
 * submission belonged to and route the frame accordingly.  Pairing is exact,
 * not FIFO.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tva_va.h"
#include "tva_vp8_frame.h"
#include "tva_hevc_parse.h"
#include "tva_av1_stream.h"
#include "tva_h264_slice.h"

#include <va/va_backend_vpp.h>
#include <va/va_drmcommon.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

/* The encoder parameter buffers are PER PROFILE: H.264's sequence parameter
 * buffer counts picture size in macroblocks, HEVC's counts luma samples.  Two
 * headers, two parsers - a single generic one would silently read the wrong
 * fields and configure the codec for the wrong resolution. */
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* --------------------------------------------------------------- logging */
static int va_debug_on(void)
{
    static int d = -1;
    if (d < 0)
        d = getenv("TVA_VA_DEBUG") ? 1 : 0;
    return d;
}
#define DBG(...)                                                              \
    do {                                                                      \
        if (va_debug_on()) {                                                  \
            fprintf(stderr, "[tva-va] " __VA_ARGS__);                         \
            fputc('\n', stderr);                                              \
        }                                                                     \
    } while (0)

/* ---------------------------------------------------- profiles we expose */
/* Only profiles with a real MediaCodec decoder behind them are advertised.
 * Announcing a profile we cannot decode is worse than omitting it: the
 * application picks it and then fails at the first frame with no explanation. */
struct prof_ent { VAProfile profile; VAEntrypoint entry; };

static const struct prof_ent k_prof_entries[] = {
    { VAProfileH264ConstrainedBaseline, VAEntrypointVLD },
    { VAProfileH264Main,                VAEntrypointVLD },
    { VAProfileH264High,                VAEntrypointVLD },
    { VAProfileHEVCMain,                VAEntrypointVLD },
    { VAProfileHEVCMain10,              VAEntrypointVLD },
    { VAProfileVP8Version0_3,           VAEntrypointVLD },
    { VAProfileVP9Profile0,             VAEntrypointVLD },
    /* AV1 has no Annex-B framing: a temporal unit is a run of OBUs, so the
     * client must hand it over frame by frame and the backend feeds it
     * straight to MediaCodec.  Measured: the device reports an av01 decoder. */
    { VAProfileAV1Profile0,             VAEntrypointVLD },

    /* Encode.  Advertised only for the codecs the daemon's venc.mediacodec
     * backend actually creates (measured: createEncoderByType succeeds for
     * video/avc, video/hevc and video/x-vnd.on2.vp8 on the target device). */
    { VAProfileH264ConstrainedBaseline, VAEntrypointEncSlice },
    { VAProfileH264Main,                VAEntrypointEncSlice },
    { VAProfileH264High,                VAEntrypointEncSlice },
    { VAProfileHEVCMain,                VAEntrypointEncSlice },

    /* Video processing (NV12 scaling / crop / format-preserving CSC) runs
     * locally in the driver on the surfaces' NV12 memory: it needs no daemon
     * link and no MediaCodec decoder, which is why VAProfileNone is listed. */
    { VAProfileNone,                    VAEntrypointVideoProc },
};
#define N_PROF_ENT (sizeof(k_prof_entries) / sizeof(k_prof_entries[0]))

/* ----------------------------------------------------------------- state */
struct tva_va_surface {
    int             used;
    int             width, height;   /* visible */
    int             stride;          /* row pitch in bytes */
    size_t          uv_off;          /* byte offset of the UV plane */
    int             format;
    size_t          bytes;           /* logical visible bytes */
    uint8_t        *mem;
    size_t          map_len;         /* mmap length when dma-buf backed */
    int             dmabuf_fd;       /* owned dma-buf fd, -1 = malloc-backed */
    uint32_t        dmabuf_size;     /* total dma-buf size from fstat */
    VASurfaceStatus status;
    /* Set when this surface was handed to an encoder, so vaSyncSurface knows
     * which direction it is waiting on.  The surface id alone cannot tell:
     * the same VA surface type is used for decode output and encode input. */
    VABufferID     enc_coded;
    int            enc_pending;
    int            lock_count;       /* vaLockSurface outstanding locks */
};

struct tva_va_buffer {
    int          used;
    VABufferType type;
    size_t       size;               /* bytes */
    unsigned int num_elements;
    void        *data;
    int          aliases_surface;    /* image buffers: do not free */
    VASurfaceID  surface;
    int          coded_valid;        /* encoder output landed in here */
};

struct tva_va_image {
    int          used;
    VAImage      img;
    VASurfaceID  surface;
};

struct tva_va_config {
    int          used;
    VAProfile    profile;
    VAEntrypoint entry;
    unsigned int rt_format;
    unsigned int rc_mode;      /* VA_RC_*, encode only */
};

struct tva_va_context {
    int          used;
    VAConfigID   config;
    VAProfile    profile;
    VAEntrypoint entry;
    int          width, height;

    uint8_t     *bs;                 /* accumulated bitstream for this picture */
    size_t       bs_len, bs_cap;

    VASurfaceID  target;
    int          have_target;
    uint64_t     n_submitted;
    int          failed;

    /* ACCEL_KIND_DECCFG is sent once, before the first picture.  Until it
     * arrives the daemon has to guess the picture size, and a guess below the
     * stream's real height makes MediaCodec emit ZERO frames without an
     * error - see the struct comment in accel.h. */
    int          dec_cfg_sent;
    int          eos_sent;

    /* ffmpeg does not forward the parameter sets, only the slice.  The driver
     * rebuilds SPS/PPS from this buffer on the first picture. */
    VAPictureParameterBufferH264 pic;
    int          have_pic;
    VASliceParameterBufferH264   slice;
    int          have_slice;
    /* Two slice parameter buffers of one picture may disagree about the
     * reference-list defaults the synthetic PPS would carry.  Record the
     * first slice's values and a sticky conflict flag rather than silently
     * letting the last slice win. */
    int          slice_ref_l0, slice_ref_l1;
    int          slice_conflict;
    int          ps_sent;
    int          ps_refused;         /* sticky fail-closed until in-band PS */
    /* What the synthetic PPS currently carries: used to re-send an updated
     * PPS when a later slice reveals the real PPS default (H.264). */
    int          ps_is_synth;
    int          ps_cur_l0, ps_cur_l1, ps_cur_pps_id;

    /* VP8: ffmpeg hands over the frame data without the frame tag and the
     * key-frame header; these two VA buffers let the driver rebuild them. */
    VAPictureParameterBufferVP8 vp8_pic;
    VASliceParameterBufferVP8   vp8_slice;
    int          have_vp8_pic, have_vp8_slice;

    /* HEVC: ffmpeg's picture buffer is kept so the synthesiser can be fed
     * what VA-API actually reported, and compared with the stream's SPS. */
    VAPictureParameterBufferHEVC hevc_pic;

    /* AV1: ffmpeg submits one VA picture per CODED frame and never forwards
     * the sequence header or the frame header.  The stream's own temporal
     * units come from TVA_VA_PS_FILE (an AV1 IVF); one TU is submitted to
     * MediaCodec per DISPLAYED frame, and each output is routed back to the
     * surface of the coded frame that TU displays (tva_av1_stream.h). */
    VADecPictureParameterBufferAV1 av1_pic;
    int          have_av1_pic;
    int          av1_pic_this;       /* picture parameters came with THIS picture */
    VASliceParameterBufferAV1 av1_slice;
    int          have_av1_slice;
    struct tva_av1_stream *av1_stream;
    int          av1_stream_tried;
    const char  *av1_stream_why;
    unsigned     av1_next_coded;     /* next coded frame ffmpeg must submit */
    unsigned     av1_next_tu;        /* next temporal unit to feed MediaCodec */
    VASurfaceID *av1_surface;        /* coded frame index -> its VA surface */

    /* ---- encoder state (entry == VAEntrypointEncSlice) ------------------ */
    VABufferID   pending_coded;   /* output buffer of the picture in flight */
    int          have_coded;
    int          cfg_sent;
    uint32_t     enc_codec;       /* ACCEL_CODEC_* */
    uint32_t     enc_w, enc_h;
    uint32_t     enc_bitrate, enc_fps, enc_gop;
    uint32_t     enc_profile, enc_level, enc_rc;

    /* ---- VPP (VAEntrypointVideoProc) parameters of the current picture ----
     * RenderPicture deep-copies surface_region / output_region out of the
     * caller's VAProcPipelineParameterBuffer so EndPicture never follows a
     * pointer whose lifetime ended with the caller's stack frame. */
    int          vpp_have_pipe;
    VASurfaceID  vpp_src_surface;
    int          vpp_has_src_rect;
    VARectangle  vpp_src_rect;
    int          vpp_has_dst_rect;
    VARectangle  vpp_dst_rect;
    uint32_t     vpp_bg_color;
    uint32_t     vpp_pipeline_flags;
    uint32_t     vpp_filter_flags;
};

/* submission seq -> the surface whose picture it belongs to */
#define TVA_VA_MAX_PEND 256
struct tva_va_pend {
    uint64_t    seq;
    VASurfaceID surface;    /* decode: where the frame must land   */
    VABufferID  coded;      /* encode: where the bitstream must go */
    int         is_encode;
    int         used;
};

struct tva_va_driver {
    struct tva_va_link link;
    int                link_tried;

    struct tva_va_config  cfg[TVA_VA_MAX_CONFIGS];
    struct tva_va_context ctx[TVA_VA_MAX_CONTEXTS];
    struct tva_va_surface surf[TVA_VA_MAX_SURFACES];
    struct tva_va_buffer  buf[TVA_VA_MAX_BUFFERS];
    struct tva_va_image   img[TVA_VA_MAX_IMAGES];
    struct tva_va_pend    pend[TVA_VA_MAX_PEND];

    struct accel_video_fmt fmt;      /* newest geometry from the decoder */
    int                    have_fmt;

    /* Receive scratch.  Resident on purpose: a frame is up to ~3 MB at 1080p
     * and malloc/free of that on every vaSyncSurface would show up as real
     * time in a decoder that is otherwise just copying. */
    uint8_t               *scratch;
    size_t                 scratch_cap;
};

static struct tva_va_driver *D(VADriverContextP ctx)
{
    return (struct tva_va_driver *)ctx->pDriverData;
}

/* --------------------------------------------------------- handle lookup */
static struct tva_va_config *cfg_get(struct tva_va_driver *d, VAConfigID id)
{
    if (id == 0 || id > TVA_VA_MAX_CONFIGS) return NULL;
    struct tva_va_config *c = &d->cfg[id - 1];
    return c->used ? c : NULL;
}
static struct tva_va_context *ctx_get(struct tva_va_driver *d, VAContextID id)
{
    if (id == 0 || id > TVA_VA_MAX_CONTEXTS) return NULL;
    struct tva_va_context *c = &d->ctx[id - 1];
    return c->used ? c : NULL;
}
static struct tva_va_surface *surf_get(struct tva_va_driver *d, VASurfaceID id)
{
    if (id == 0 || id > TVA_VA_MAX_SURFACES) return NULL;
    struct tva_va_surface *s = &d->surf[id - 1];
    return s->used ? s : NULL;
}
static struct tva_va_buffer *buf_get(struct tva_va_driver *d, VABufferID id)
{
    if (id == 0 || id > TVA_VA_MAX_BUFFERS) return NULL;
    struct tva_va_buffer *b = &d->buf[id - 1];
    return b->used ? b : NULL;
}
static struct tva_va_image *img_get(struct tva_va_driver *d, VAImageID id)
{
    if (id == 0 || id > TVA_VA_MAX_IMAGES) return NULL;
    struct tva_va_image *i = &d->img[id - 1];
    return i->used ? i : NULL;
}

static int id_alloc_cfg(struct tva_va_driver *d)
{
    for (int i = 0; i < TVA_VA_MAX_CONFIGS; i++)
        if (!d->cfg[i].used) { d->cfg[i].used = 1; return i + 1; }
    return 0;
}
static int id_alloc_ctx(struct tva_va_driver *d)
{
    for (int i = 0; i < TVA_VA_MAX_CONTEXTS; i++)
        if (!d->ctx[i].used) { memset(&d->ctx[i], 0, sizeof(d->ctx[i])); d->ctx[i].used = 1; return i + 1; }
    return 0;
}
static int id_alloc_surf(struct tva_va_driver *d)
{
    for (int i = 0; i < TVA_VA_MAX_SURFACES; i++)
        if (!d->surf[i].used) {
            memset(&d->surf[i], 0, sizeof(d->surf[i]));
            d->surf[i].dmabuf_fd = -1;
            d->surf[i].used = 1;
            return i + 1;
        }
    return 0;
}
static int id_alloc_buf(struct tva_va_driver *d)
{
    for (int i = 0; i < TVA_VA_MAX_BUFFERS; i++)
        if (!d->buf[i].used) { memset(&d->buf[i], 0, sizeof(d->buf[i])); d->buf[i].used = 1; return i + 1; }
    return 0;
}
static int id_alloc_img(struct tva_va_driver *d)
{
    for (int i = 0; i < TVA_VA_MAX_IMAGES; i++)
        if (!d->img[i].used) { memset(&d->img[i], 0, sizeof(d->img[i])); d->img[i].used = 1; return i + 1; }
    return 0;
}

/* --------------------------------------------------------- pending pairs */
static void pend_add(struct tva_va_driver *d, uint64_t seq, VASurfaceID s)
{
    for (int i = 0; i < TVA_VA_MAX_PEND; i++) {
        if (!d->pend[i].used) {
            d->pend[i].used = 1; d->pend[i].seq = seq; d->pend[i].surface = s;
            d->pend[i].is_encode = 0;
            return;
        }
    }
    /* Table full: the application is far ahead of the decoder.  Overwrite the
     * oldest entry rather than dropping the mapping, and say so. */
    DBG("pending table full, overwriting oldest (codec is behind)");
    d->pend[0].used = 1; d->pend[0].seq = seq; d->pend[0].surface = s;
    d->pend[0].is_encode = 0;
}

static void pend_add_coded(struct tva_va_driver *d, uint64_t seq, VABufferID b)
{
    for (int i = 0; i < TVA_VA_MAX_PEND; i++) {
        if (!d->pend[i].used) {
            d->pend[i].used = 1; d->pend[i].seq = seq; d->pend[i].coded = b;
            d->pend[i].is_encode = 1;
            return;
        }
    }
    DBG("pending table full, overwriting oldest (encoder is behind)");
    d->pend[0].used = 1; d->pend[0].seq = seq; d->pend[0].coded = b;
    d->pend[0].is_encode = 1;
}
static int pend_take(struct tva_va_driver *d, uint64_t seq, VASurfaceID *out)
{
    for (int i = 0; i < TVA_VA_MAX_PEND; i++) {
        if (d->pend[i].used && !d->pend[i].is_encode && d->pend[i].seq == seq) {
            *out = d->pend[i].surface;
            d->pend[i].used = 0;
            return 0;
        }
    }
    return -1;
}

static int pend_take_coded(struct tva_va_driver *d, uint64_t seq, VABufferID *out)
{
    for (int i = 0; i < TVA_VA_MAX_PEND; i++) {
        if (d->pend[i].used && d->pend[i].is_encode && d->pend[i].seq == seq) {
            *out = d->pend[i].coded;
            d->pend[i].used = 0;
            return 0;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ link */
static void surf_upgrade_all_dmabuf(struct tva_va_driver *d);

static struct tva_va_link *link_of(struct tva_va_driver *d,
                                   enum tva_va_intent intent)
{
    if (!d->link_tried) {
        d->link_tried = 1;
        if (tva_va_link_open(&d->link, intent) == 0) {
            DBG("connected: %s backend=%s v%u caps=0x%x down=%zu up=%zu",
                d->link.path, d->link.backend[0] ? d->link.backend : "?",
                d->link.version, d->link.caps,
                (size_t)tva_ring_of(d->link.ch, TVA_RING_DOWN)->slot_size,
                d->link.up_slot);
            /* Existing surfaces were created before the session existed (and
             * therefore malloc-backed); upgrade them now that the daemon can
             * hand out dma-buf fds. */
            if (d->link.caps & ACCEL_CAP_DMABUF)
                surf_upgrade_all_dmabuf(d);
        } else {
            DBG("no daemon: %s", d->link.why);
        }
    }
    return d->link.ch ? &d->link : NULL;
}

/* Ensure the link exists; returns the link or NULL (and leaves l->why set).
 *
 * The intent is only used the FIRST time: the hello is sent once and the
 * daemon picks its backend from it.  A driver instance that decoded and then
 * encoded would keep the decode session, which is why a mixed session needs a
 * fresh driver instance rather than a re-negotiation. */
static struct tva_va_link *link_require(struct tva_va_driver *d,
                                        enum tva_va_intent intent)
{
    return link_of(d, intent);
}

/* ------------------------------------------------------------- surfaces */
#define TVA_DRM_FORMAT_R8   0x20203852u
#define TVA_DRM_FORMAT_GR88 0x38385247u
#define TVA_DRM_FORMAT_NV12 0x3231564eu

static int dmabuf_enabled(void)
{
    const char *e = getenv("TVA_VA_DMABUF");
    return !(e && *e && !strcmp(e, "0"));
}

static void surf_free_mem(struct tva_va_surface *s)
{
    if (!s)
        return;
    if (s->dmabuf_fd >= 0) {
        if (s->mem && s->map_len)
            munmap(s->mem, s->map_len);
        close(s->dmabuf_fd);
    } else {
        free(s->mem);
    }
    s->mem = NULL;
    s->map_len = 0;
    s->dmabuf_fd = -1;
    s->dmabuf_size = 0;
    s->bytes = 0;
    s->uv_off = 0;
    s->stride = 0;
}

static int surf_alloc_mem(struct tva_va_surface *s, int w, int h)
{
    /* Even dimensions: YUV420 has no representation for an odd chroma plane,
     * and rounding here is better than letting a later copy run off the end. */
    if (w & 1) w++;
    if (h & 1) h++;
    s->width  = w;
    s->height = h;
    s->stride = (w + 63) & ~63;
    s->uv_off = (size_t)s->stride * (size_t)h;
    s->bytes  = s->uv_off + (size_t)s->stride * (size_t)(h / 2);
    s->mem    = calloc(1, s->bytes);
    s->map_len = 0;
    s->dmabuf_fd = -1;
    s->dmabuf_size = 0;
    if (!s->mem) { s->bytes = 0; s->uv_off = 0; s->stride = 0; return -1; }
    return 0;
}

static int surf_has_aliased_buffer(struct tva_va_driver *d, VASurfaceID sid)
{
    for (int i = 0; i < TVA_VA_MAX_BUFFERS; i++)
        if (d->buf[i].used && d->buf[i].aliases_surface &&
            d->buf[i].surface == sid)
            return 1;
    return 0;
}

static int surf_attach_dmabuf(struct tva_va_surface *s,
                              const struct tva_ctl_alloc_resp *info, int fd)
{
    if (!s || !s->mem || s->dmabuf_fd >= 0 || fd < 0 || !info)
        return -1;
    size_t stride = info->stride;
    size_t uv_off = info->uv_offset;
    if (stride < (size_t)s->width || (stride & 1u) || stride > 65536)
        return -1;
    if ((uv_off & 1u) || uv_off > info->size)
        return -1;
    if (uv_off < stride * (size_t)s->height)
        return -1;
    size_t bytes = uv_off + stride * (size_t)(s->height / 2);
    if (bytes > info->size)
        return -1;

    void *m = mmap(NULL, info->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED)
        return -1;

    uint8_t *old = s->mem;
    int old_stride = s->stride;
    size_t old_uv = s->uv_off;
    for (int y = 0; y < s->height; y++)
        memcpy((uint8_t *)m + (size_t)y * stride,
               old + (size_t)y * (size_t)old_stride, (size_t)s->width);
    for (int y = 0; y < s->height / 2; y++)
        memcpy((uint8_t *)m + uv_off + (size_t)y * stride,
               old + old_uv + (size_t)y * (size_t)old_stride,
               (size_t)s->width);
    free(old);

    s->mem = m;
    s->stride = (int)stride;
    s->uv_off = uv_off;
    s->bytes = bytes;
    s->map_len = info->size;
    s->dmabuf_size = info->size;
    s->dmabuf_fd = fd;
    return 0;
}

/* Upgrade up to n same-sized surfaces in one control request (chunked to
 * TVA_CTL_MAX_FDS).  Returns the number upgraded. */
static int surf_try_dmabuf_batch(struct tva_va_driver *d,
                                 struct tva_va_surface **list, int n)
{
    if (n <= 0 || !d || !dmabuf_enabled() || !d->link.ch ||
        !(d->link.caps & ACCEL_CAP_DMABUF))
        return 0;

    int done = 0;
    for (int off = 0; off < n; ) {
        struct tva_va_surface *chunk[TVA_CTL_MAX_FDS];
        int cn = 0;
        int w = list[off]->width, h = list[off]->height;
        while (off < n && cn < (int)TVA_CTL_MAX_FDS) {
            struct tva_va_surface *s = list[off++];
            if (!s || !s->mem || s->dmabuf_fd >= 0 ||
                s->width != w || s->height != h)
                continue;
            if (surf_has_aliased_buffer(d, (VASurfaceID)(s - d->surf + 1)))
                continue;
            chunk[cn++] = s;
        }
        if (!cn)
            continue;

        struct tva_ctl_alloc_resp resp;
        int fds[TVA_CTL_MAX_FDS];
        for (int i = 0; i < (int)TVA_CTL_MAX_FDS; i++)
            fds[i] = -1;
        if (tva_va_link_alloc_dmabufs(&d->link, (uint32_t)w, (uint32_t)h,
                                      (uint32_t)cn, &resp, fds) < 0) {
            for (int i = 0; i < cn; i++)
                if (fds[i] >= 0)
                    close(fds[i]);
            DBG("dmabuf alloc for %ux%u x%d failed: %s", w, h, cn,
                d->link.why);
            break;
        }
        int okc = 0;
        for (int i = 0; i < cn; i++) {
            if (fds[i] >= 0 &&
                surf_attach_dmabuf(chunk[i], &resp, fds[i]) == 0) {
                okc++;
            } else if (fds[i] >= 0) {
                close(fds[i]);
            }
        }
        done += okc;
        if (okc < cn)
            break;
    }
    if (done)
        DBG("upgraded %d surface(s) to dma-buf", done);
    return done;
}

static void surf_upgrade_all_dmabuf(struct tva_va_driver *d)
{
    if (!dmabuf_enabled() || !d->link.ch ||
        !(d->link.caps & ACCEL_CAP_DMABUF))
        return;
    for (;;) {
        int first = -1;
        for (int i = 0; i < TVA_VA_MAX_SURFACES; i++) {
            struct tva_va_surface *s = &d->surf[i];
            if (s->used && s->mem && s->dmabuf_fd < 0 &&
                !surf_has_aliased_buffer(d, (VASurfaceID)(i + 1))) {
                first = i;
                break;
            }
        }
        if (first < 0)
            return;
        int w = d->surf[first].width, h = d->surf[first].height;
        struct tva_va_surface *list[TVA_VA_MAX_SURFACES];
        int n = 0;
        for (int i = first; i < TVA_VA_MAX_SURFACES; i++) {
            struct tva_va_surface *s = &d->surf[i];
            if (s->used && s->mem && s->dmabuf_fd < 0 &&
                s->width == w && s->height == h &&
                !surf_has_aliased_buffer(d, (VASurfaceID)(i + 1)))
                list[n++] = s;
        }
        int done = surf_try_dmabuf_batch(d, list, n);
        if (done <= 0 || done < n)
            return;
    }
}

static int driver_has_encode_target(struct tva_va_driver *d)
{
    for (int i = 0; i < TVA_VA_MAX_CONTEXTS; i++)
        if (d->ctx[i].used && d->ctx[i].entry == VAEntrypointEncSlice)
            return 1;
    for (int i = 0; i < TVA_VA_MAX_CONFIGS; i++)
        if (d->cfg[i].used && d->cfg[i].entry == VAEntrypointEncSlice)
            return 1;
    return 0;
}

static int surf_ensure_dmabuf(struct tva_va_driver *d, struct tva_va_surface *s,
                              VASurfaceID sid)
{
    if (!s || !s->mem)
        return 0;
    if (s->dmabuf_fd >= 0)
        return 1;
    if (!dmabuf_enabled())
        return 0;
    if (surf_has_aliased_buffer(d, sid))
        return 0;
    if (!d->link.ch) {
        /* Do not hijack an encode session: only open a decode session for
         * export when no encoder was configured on this driver instance. */
        if (driver_has_encode_target(d))
            return 0;
        (void)link_of(d, TVA_VA_DECODE);
    }
    if (d->link.ch && (d->link.caps & ACCEL_CAP_DMABUF)) {
        struct tva_va_surface *one = s;
        (void)surf_try_dmabuf_batch(d, &one, 1);
    }
    return s->dmabuf_fd >= 0;
}

/* Store one decoder frame into a surface, repacking from the decoder's
 * geometry into ours.  MediaCodec hands back a buffer whose stride and slice
 * height are the hardware's (Qualcomm aligns width to 128 and height to 32),
 * and the interleaved UV plane starts at stride * slice_height - NOT at
 * stride * height.  Reading it from the wrong offset yields chroma lifted out
 * of luma, which looks like a green smear rather than an error. */
static int surf_store_frame(struct tva_va_driver *d, VASurfaceID sid,
                            const uint8_t *src, size_t len)
{
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s || !s->mem)
        return -1;

    int w = s->width, h = s->height;
    int stride = s->width, slice = s->height;

    if (d->have_fmt && d->fmt.stride) {
        stride = (int)d->fmt.stride;
        slice  = (int)(d->fmt.slice_height ? d->fmt.slice_height : (uint32_t)h);
        if (d->fmt.width)  w = (int)d->fmt.width;
        if (d->fmt.height) h = (int)d->fmt.height;
        /* The crop rectangle is the visible region; trust it when present. */
        if (d->fmt.crop_r > d->fmt.crop_l) w = d->fmt.crop_r - d->fmt.crop_l + 1;
        if (d->fmt.crop_b > d->fmt.crop_t) h = d->fmt.crop_b - d->fmt.crop_t + 1;
    }
    if (w > s->width)  w = s->width;
    if (h > s->height) h = s->height;
    if (w <= 0 || h <= 0)
        return -1;

    size_t uv_off = (size_t)stride * (size_t)slice;
    if (uv_off + (size_t)stride * (size_t)(h / 2) > len + (size_t)stride) {
        /* Not enough data for the geometry we were told.  Refuse rather than
         * read past the end and produce a plausible-looking wrong picture. */
        DBG("frame too short: %zu bytes, need ~%zu (stride=%d slice=%d %dx%d)",
            len, uv_off + (size_t)stride * (size_t)(h / 2), stride, slice, w, h);
        return -1;
    }

    for (int y = 0; y < h; y++) {
        size_t so = (size_t)y * (size_t)stride;
        if (so + (size_t)w > len) return -1;
        memcpy(s->mem + (size_t)y * (size_t)s->stride, src + so, (size_t)w);
    }
    uint8_t *dst_uv = s->mem + s->uv_off;
    for (int y = 0; y < h / 2; y++) {
        size_t so = uv_off + (size_t)y * (size_t)stride;
        if (so + (size_t)w > len) return -1;
        memcpy(dst_uv + (size_t)y * (size_t)s->stride, src + so, (size_t)w);
    }
    s->status = VASurfaceReady;
    return 0;
}

/* Land one encoder bitstream in the app's VAEncCodedBufferType buffer.
 *
 * The application reads this through vaMapBuffer and expects a
 * VACodedBufferSegment chain at the front, with segment.buf pointing at the
 * bytes.  So the segment header and the payload share one allocation, and
 * vaMapBuffer needs no special case: it already returns b->data. */
static void coded_store(struct tva_va_driver *d, VABufferID id,
                        const uint8_t *bits, size_t len)
{
    struct tva_va_buffer *b = buf_get(d, id);
    if (!b || !b->data)
        return;

    const size_t hdr = sizeof(VACodedBufferSegment);
    if (hdr + len > b->size) {
        /* Truncating is better than refusing: the caller can still see that a
         * frame arrived, and the log says exactly how much was lost.  A
         * silently short bitstream would decode to a torn picture. */
        DBG("bitstream %zu B does not fit coded buffer %zu B - truncated",
            len, b->size);
        len = b->size > hdr ? b->size - hdr : 0;
    }

    VACodedBufferSegment seg;
    memset(&seg, 0, sizeof(seg));
    seg.size       = (uint32_t)len;
    seg.bit_offset = 0;
    seg.status     = 0;
    seg.buf        = (uint8_t *)b->data + hdr;
    seg.next       = NULL;

    memcpy(b->data, &seg, sizeof(seg));
    if (len)
        memcpy((uint8_t *)b->data + hdr, bits, len);
    b->coded_valid = 1;
}

/* Drain finished work and file it under the submission that caused it.
 *
 * `encode` selects which pairing table is consulted, because the two
 * directions land their results in different objects: a decoded frame goes
 * into a VA surface, an encoded bitstream into a VA buffer.  Both use the seq
 * the daemon carries through the codec, so neither depends on output order.
 *
 * Returns the number of results stored; *hit is set when `want` was among
 * them. */
static int drain_once(struct tva_va_driver *d, int encode, uint32_t want,
                      int *hit, uint32_t timeout_ms)
{
    int stored = 0;
    if (hit) *hit = 0;

    struct tva_va_link *l = link_of(d, encode ? TVA_VA_ENCODE : TVA_VA_DECODE);
    if (!l)
        return -1;

    if (d->scratch_cap < tva_ring_of(l->ch, TVA_RING_DOWN)->slot_size) {
        size_t cap = (size_t)tva_ring_of(l->ch, TVA_RING_DOWN)->slot_size;
        uint8_t *nb = realloc(d->scratch, cap);
        if (!nb) return -1;
        d->scratch = nb;
        d->scratch_cap = cap;
    }
    uint8_t *scratch = d->scratch;

    uint64_t deadline = tva_now_ns() + (uint64_t)timeout_ms * 1000000ull;
    for (;;) {
        size_t len = 0;
        uint64_t seq = 0;
        uint64_t left = 0;
        uint64_t now = tva_now_ns();
        if (now < deadline) left = (deadline - now) / 1000000ull;
        int kind = tva_va_link_recv(l, scratch, d->scratch_cap, &len, &seq,
                                   (uint32_t)left);
        if (kind == -1 || kind == -2)
            break;

        if (kind == ACCEL_KIND_FORMAT) {
            if (len >= sizeof(struct accel_video_fmt)) {
                memcpy(&d->fmt, scratch, sizeof(d->fmt));
                d->have_fmt = 1;
                DBG("geometry %ux%u buf %ux%u stride %u slice %u crop %d,%d,%d,%d",
                    d->fmt.width, d->fmt.height, d->fmt.buf_w, d->fmt.buf_h,
                    d->fmt.stride, d->fmt.slice_height,
                    d->fmt.crop_l, d->fmt.crop_t, d->fmt.crop_r, d->fmt.crop_b);
            }
            continue;
        }

        if (kind == ACCEL_KIND_ENCBITS) {
            VABufferID coded = 0;
            if (pend_take_coded(d, seq, &coded) < 0) {
                DBG("bitstream seq=%llu has no coded buffer",
                    (unsigned long long)seq);
                continue;
            }
            coded_store(d, coded, scratch, len);
            stored++;
            if (hit && encode && coded == (VABufferID)want) *hit = 1;
            if (hit && *hit) break;
            continue;
        }

        if (kind != ACCEL_KIND_VIDEO)
            continue;                     /* echo/EOS/unknown: nothing to store */

        VASurfaceID sid = 0;
        if (pend_take(d, seq, &sid) < 0) {
            DBG("frame seq=%llu has no surface (already taken?)",
                (unsigned long long)seq);
            continue;
        }
        if (surf_store_frame(d, sid, scratch, len) == 0) {
            DBG("stored frame seq=%llu -> surface %u (%zu bytes, %ux%u)",
                (unsigned long long)seq, sid, len,
                d->have_fmt ? d->fmt.width : 0u, d->have_fmt ? d->fmt.height : 0u);
            stored++;
            if (hit && !encode && sid == (VASurfaceID)want) *hit = 1;
        }
        if (hit && *hit)
            break;                        /* the caller only waits for one */
    }
    return stored;
}

/* Defined in the decode-helper section below; needed by submit_picture. */
static uint32_t codec_of_profile(VAProfile p);

/* tva_h264_sps.c: rebuild an Annex-B SPS+PPS pair from the picture parameters.
 * Returns 0 when the parameters are outside what the builder models. */
size_t tva_h264_build_sps_pps(const VAPictureParameterBufferH264 *pic,
                              int num_ref_l0_default_minus1,
                              int num_ref_l1_default_minus1,
                              VAProfile profile, uint8_t *out, size_t cap);

/* ------------------------------------------------------- NAL submission */
static size_t find_start_code(const uint8_t *b, size_t n, size_t from)
{
    for (size_t i = from; i + 3 <= n; i++) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
            return i;
        if (i + 4 <= n && b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 0 && b[i + 3] == 1)
            return i;
    }
    return (size_t)-1;
}

/* Submit one unit, guaranteeing it starts with a start code.
 *
 * ONE UNIT PER SUBMISSION IS LOAD BEARING, not tidiness.  The daemon's
 * MediaCodec backend decides what a submission IS by looking at its first NAL
 * after the start code: parameter sets accumulate into the codec-specific
 * data, anything else is fed to the decoder.  Batching SPS+PPS+slice into one
 * submission therefore makes the whole batch look like a parameter set, the
 * slice is swallowed into CSD, and the decoder produces ZERO frames while
 * reporting no error at all. */
static int submit_unit(struct tva_va_driver *d, const uint8_t *p, size_t len,
                       VASurfaceID surf, int need_sc)
{
    struct tva_va_link *l = link_require(d, TVA_VA_DECODE);
    if (!l) return -1;

    static const uint8_t sc4[4] = { 0, 0, 0, 1 };
    uint8_t *tmp = NULL;
    const uint8_t *data = p;
    size_t total = len;

    if (need_sc) {
        if (len + 4 > TVA_VA_MAX_NAL) return -1;
        tmp = malloc(len + 4);
        if (!tmp) return -1;
        memcpy(tmp, sc4, 4);
        memcpy(tmp + 4, p, len);
        data = tmp;
        total = len + 4;
    }

    uint64_t seq = 0;
    int rc = tva_va_link_submit(l, data, total, &seq);

    /* Uplink full is BACKPRESSURE, not an error.  MediaCodec only frees input
     * buffers once its output has been collected, so the answer is to drain
     * the downlink and let the daemon run - and then to keep doing it.
     *
     * The retry has to outlast the daemon's poll period.  acceld never calls
     * tva_notify() on either ring; it sits in tva_wait(ch, ring, 50) and wakes
     * on the 50 ms timeout.  A driver that drained once and retried
     * immediately therefore always saw the ring still full and gave up -
     * measured: the session stalled after exactly one ring's worth of
     * submissions (8) while the daemon reported "session end: 8 results,
     * 8 submissions".  Waiting past one poll period per attempt is what makes
     * progress instead of a livelock. */
    for (int tries = 0; rc < 0 && tries < 64; tries++) {
        (void)drain_once(d, 0, 0, NULL, 0);
        (void)tva_wait(l->ch, TVA_RING_UP, 60);
        rc = tva_va_link_submit(l, data, total, &seq);
    }
    free(tmp);
    if (rc < 0) {
        DBG("uplink still full after %d retries (%zu bytes)", 64, total);
        return -1;
    }
    pend_add(d, seq, surf);
    return 0;
}

static int submit_picture(struct tva_va_driver *d, struct tva_va_context *c)
{
    /* Only H.264 and HEVC frame the bitstream with Annex-B start codes.  VP8,
     * VP9 and AV1 carry whole frames / OBUs and MUST NOT have one prepended:
     * a literal 00 00 00 01 in front of an OBU is corrupt data, and MediaCodec
     * answers with no frame and no error - the familiar silent shape. */
    const uint32_t vcodec = codec_of_profile(c->profile);
    const int nal_codec = (vcodec == ACCEL_CODEC_H264 ||
                           vcodec == ACCEL_CODEC_HEVC);
    if (!c->bs_len) {
        DBG("EndPicture: nothing accumulated (RenderPicture saw no slice data)");
        return 0;
    }
    DBG("EndPicture: %zu bitstream bytes, first=%02x%02x%02x%02x",
        c->bs_len, c->bs[0], c->bs[1], c->bs[2], c->bs[3]);

    const uint8_t *b = c->bs;
    size_t n = c->bs_len;
    if (vcodec == ACCEL_CODEC_VP8 && c->have_vp8_pic && c->have_vp8_slice) {
        /* ffmpeg's VP8 VA-API path starts the slice data at the uncompressed
         * data chunk: no frame tag, no key-frame start code, no dimensions.
         * MediaCodec answers a frame without them with zero output.
         *
         * A client that submits no slice-parameter buffer (tva_va_smoke
         * feeds whole IVF frames) has the prefix already and must not have
         * the builder applied to it - that path falls through to the raw
         * submit below. */
        if (c->bs_len != c->vp8_slice.slice_data_size) {
            DBG("VP8: slice data %zu B != slice_data_size %u",
                c->bs_len, (unsigned)c->vp8_slice.slice_data_size);
            return -1;
        }
        tva_vp8_frame_extras ex;
        memset(&ex, 0, sizeof ex);
        /* VA-API has no show_frame field; every picture ffmpeg submits here
         * is a frame to display.  No upscaling is signalled either. */
        ex.show_frame = 1;
        size_t cap = TVA_VP8_PREFIX_MAX + c->bs_len;
        uint8_t *frame = malloc(cap);
        if (!frame)
            return -1;
        size_t fn = tva_vp8_build_frame(&c->vp8_pic, &c->vp8_slice, &ex,
                                        c->bs, c->bs_len, frame, cap);
        if (!fn) {
            DBG("VP8 frame rebuild refused: slice data %zu B, slice_data_size %u",
                c->bs_len, (unsigned)c->vp8_slice.slice_data_size);
            free(frame);
            return -1;
        }
        int rc = submit_unit(d, frame, fn, c->target, 0);
        free(frame);
        return rc;
    }
    /* A3: AV1 / VP8 / VP9 are complete payloads, not Annex-B NAL streams.
     * Scanning them for start codes is wrong twice over: an OBU can contain
     * 00 00 01 by chance, which would split one picture into several bogus
     * units, and nothing should ever prepend a start code to an OBU. */
    if (!nal_codec)
        return submit_unit(d, b, n, c->target, 0);

    size_t pos = find_start_code(b, n, 0);

    if (pos == (size_t)-1) {
        /* No Annex-B framing at all (VP8/VP9/AV1 carry whole frames).  Hand
         * the unit over as-is; the backend feeds it straight to the codec. */
        return submit_unit(d, b, n, c->target, nal_codec);
    }

    /* Bytes before the first start code are a NAL that lost its prefix; give
     * it one rather than discarding data the decoder needs. */
    if (pos > 0 && submit_unit(d, b, pos, c->target, 1) < 0)
        return -1;

    while (pos != (size_t)-1) {
        size_t next = find_start_code(b, n, pos + 3);
        size_t end = (next == (size_t)-1) ? n : next;
        if (end > pos) {
            size_t sc = (b[pos + 2] == 1) ? 3 : 4;
            unsigned t = 0;
            if (pos + sc < end) {
                unsigned h = b[pos + sc];
                t = (c->profile == VAProfileHEVCMain ||
                     c->profile == VAProfileHEVCMain10) ? ((h >> 1) & 0x3f)
                                                       : (h & 0x1f);
            }
            DBG("  NAL len=%zu type=%u", end - pos, t);
            if (submit_unit(d, b + pos, end - pos, c->target, 0) < 0)
                return -1;
        }
        pos = next;
    }
    return 0;
}

/* ============================== decode helpers ========================== */

/* Tell the daemon the stream ended.
 *
 * VA-API has no end-of-stream call, so this driver defines an EMPTY PICTURE -
 * vaBeginPicture followed by vaEndPicture with no vaRenderPicture - as the
 * flush.  ffmpeg does exactly that when it drains a decoder, and our smoke
 * instrument does it explicitly. */
static int dec_send_eos(struct tva_va_driver *d, struct tva_va_context *c)
{
    (void)c;                      /* EOS is session-wide, not per context */
    struct tva_va_link *l = link_require(d, TVA_VA_DECODE);
    if (!l)
        return -1;
    int rc = tva_va_link_submit_iov(l, ACCEL_KIND_EOS, NULL, 0, NULL, 0, NULL);
    for (int tries = 0; rc < 0 && tries < 64; tries++) {
        (void)drain_once(d, 0, 0, NULL, 0);
        (void)tva_wait(l->ch, TVA_RING_UP, 60);
        rc = tva_va_link_submit_iov(l, ACCEL_KIND_EOS, NULL, 0, NULL, 0, NULL);
    }
    if (rc < 0) {
        DBG("could not send EOS: uplink full");
        return -1;
    }
    DBG("sent EOS");
    return 0;
}

static uint32_t codec_of_profile(VAProfile p)
{
    switch (p) {
    case VAProfileH264ConstrainedBaseline:
    case VAProfileH264Main:
    case VAProfileH264High:            return ACCEL_CODEC_H264;
    case VAProfileHEVCMain:
    case VAProfileHEVCMain10:          return ACCEL_CODEC_HEVC;
    case VAProfileVP8Version0_3:       return ACCEL_CODEC_VP8;
    case VAProfileVP9Profile0:
    case VAProfileVP9Profile1:
    case VAProfileVP9Profile2:
    case VAProfileVP9Profile3:         return ACCEL_CODEC_VP9;
    case VAProfileAV1Profile0:
    case VAProfileAV1Profile1:         return ACCEL_CODEC_AV1;
    default:                           return ACCEL_CODEC_UNKNOWN;
    }
}

/* Tell the decoder what it is about to be fed: codec and picture size.
 *
 * The size is the one the application gave vaCreateContext, which for every
 * real decoder is the SPS-derived size - so this is the earliest point in the
 * VA-API flow where the truth is available, and it is before any slice is
 * submitted. */
static int dec_submit_cfg(struct tva_va_driver *d, struct tva_va_context *c)
{
    struct tva_va_link *l = link_require(d, TVA_VA_DECODE);
    if (!l)
        return -1;

    struct accel_dec_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec   = codec_of_profile(c->profile);
    cfg.width   = (uint32_t)(c->width  > 0 ? c->width  : 0);
    cfg.height  = (uint32_t)(c->height > 0 ? c->height : 0);
    cfg.profile = (uint32_t)c->profile;

    uint64_t seq = 0;
    int rc = tva_va_link_submit_iov(l, ACCEL_KIND_DECCFG,
                                    &cfg, sizeof(cfg), NULL, 0, &seq);
    for (int tries = 0; rc < 0 && tries < 64; tries++) {
        (void)drain_once(d, 0, 0, NULL, 0);
        (void)tva_wait(l->ch, TVA_RING_UP, 60);
        rc = tva_va_link_submit_iov(l, ACCEL_KIND_DECCFG,
                                    &cfg, sizeof(cfg), NULL, 0, &seq);
    }
    if (rc < 0) {
        DBG("could not send decoder setup: uplink full");
        return -1;
    }
    DBG("declared to daemon: codec=%u %ux%u profile=%u",
        cfg.codec, cfg.width, cfg.height, cfg.profile);
    return 0;
}

/* ============================== encode helpers ========================== */

/* Read the per-profile sequence parameter buffer.  The two profiles do NOT
 * share a layout: H.264 counts the picture in MACROBLOCKS (16 pixels each),
 * HEVC in luma samples.  Treating them alike configures the codec for a
 * resolution 16x too small, which the encoder then happily accepts. */
static void enc_read_seq(struct tva_va_context *c, const void *data, size_t len)
{
    const int hevc = (c->profile == VAProfileHEVCMain ||
                      c->profile == VAProfileHEVCMain10);
    if (hevc) {
        if (len < sizeof(VAEncSequenceParameterBufferHEVC)) return;
        const VAEncSequenceParameterBufferHEVC *p = data;
        c->enc_w       = p->pic_width_in_luma_samples;
        c->enc_h       = p->pic_height_in_luma_samples;
        c->enc_bitrate = p->bits_per_second;
        c->enc_level   = p->general_level_idc;
        c->enc_codec   = ACCEL_CODEC_HEVC;
        /* intra_period is in FRAMES; MediaCodec's i-frame-interval is in
         * SECONDS.  Assume 30 fps when the caller never told us: a GOP that is
         * off by a factor is a quality knob, a GOP of zero is every frame an
         * IDR and a bitrate blowout. */
        c->enc_gop = p->intra_period ? (p->intra_period + 29u) / 30u : 1u;
    } else {
        if (len < sizeof(VAEncSequenceParameterBufferH264)) return;
        const VAEncSequenceParameterBufferH264 *p = data;
        c->enc_w       = (uint32_t)p->picture_width_in_mbs * 16u;
        c->enc_h       = (uint32_t)p->picture_height_in_mbs * 16u;
        c->enc_bitrate = p->bits_per_second;
        c->enc_level   = p->level_idc;
        c->enc_codec   = ACCEL_CODEC_H264;
        c->enc_gop = p->intra_period ? (p->intra_period + 29u) / 30u : 1u;
    }
    c->enc_profile = (uint32_t)c->profile;
    if (c->enc_gop == 0) c->enc_gop = 1;
    DBG("encode seq: codec=%u %ux%u %u bps gop=%us level=%u",
        c->enc_codec, c->enc_w, c->enc_h, c->enc_bitrate, c->enc_gop,
        c->enc_level);
}

/* The picture parameter buffer is where the driver learns WHICH output buffer
 * the bitstream must land in: both profiles carry a `coded_buf` field of type
 * VAEncCodedBufferType. */
static void enc_read_pic(struct tva_va_context *c, const void *data, size_t len)
{
    const int hevc = (c->profile == VAProfileHEVCMain ||
                      c->profile == VAProfileHEVCMain10);
    VABufferID coded = VA_INVALID_ID;
    if (hevc) {
        if (len < sizeof(VAEncPictureParameterBufferHEVC)) return;
        coded = ((const VAEncPictureParameterBufferHEVC *)data)->coded_buf;
    } else {
        if (len < sizeof(VAEncPictureParameterBufferH264)) return;
        coded = ((const VAEncPictureParameterBufferH264 *)data)->coded_buf;
    }
    if (coded != VA_INVALID_ID) {
        c->pending_coded = coded;
        c->have_coded = 1;
    }
}

/* Submit an encode unit, surviving backpressure.
 *
 * Identical discipline to the decode side, and for the same measured reason:
 * acceld never notifies, it wakes on a 50 ms poll, so a retry that does not
 * outlast one poll period sees the ring still full and gives up. */
static int enc_submit(struct tva_va_driver *d, struct tva_va_link *l,
                      struct tva_va_context *c, uint32_t kind,
                      const void *a, size_t alen,
                      const void *b, size_t blen, uint64_t *seq_out)
{
    int rc = tva_va_link_submit_iov(l, kind, a, alen, b, blen, seq_out);
    for (int tries = 0; rc < 0 && tries < 64; tries++) {
        (void)drain_once(d, 1, 0, NULL, 0);
        (void)tva_wait(l->ch, TVA_RING_UP, 60);
        rc = tva_va_link_submit_iov(l, kind, a, alen, b, blen, seq_out);
    }
    if (rc < 0) {
        DBG("uplink still full for an encode unit (%zu + %zu bytes)",
            alen, blen);
        c->failed = 1;
    }
    return rc;
}

/* Whole encode picture: configuration on first use, then the raw frame.
 * Returns a VAStatus. */
static VAStatus enc_end_picture(struct tva_va_driver *d, struct tva_va_context *c)
{
    if (!c->have_target)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    struct tva_va_surface *s = surf_get(d, c->target);
    if (!s || !s->mem) {
        c->have_target = 0;
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    struct tva_va_link *l = link_require(d, TVA_VA_ENCODE);
    if (!l) {
        /* No daemon: fail loudly.  Handing back an empty coded buffer with
         * VA_STATUS_SUCCESS is the silent-zero-output failure this project
         * keeps refusing to produce. */
        c->failed = 1;
        c->have_target = 0;
        s->enc_pending = 0;
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    if (!c->have_coded) {
        DBG("encode picture with no coded_buf: the picture parameter buffer "
            "was never submitted");
        c->failed = 1;
        c->have_target = 0;
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (!c->enc_w || !c->enc_h) {
        DBG("encode picture with no sequence parameter buffer");
        c->failed = 1;
        c->have_target = 0;
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if ((uint32_t)s->width != c->enc_w || (uint32_t)s->height != c->enc_h)
        DBG("encode geometry mismatch: surface %dx%d, stream %ux%u "
            "(sending the surface, which is what actually holds pixels)",
            s->width, s->height, c->enc_w, c->enc_h);

    if (!c->cfg_sent) {
        struct accel_enc_cfg cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.codec       = c->enc_codec;
        cfg.width       = c->enc_w;
        cfg.height      = c->enc_h;
        cfg.bitrate     = c->enc_bitrate ? c->enc_bitrate : 4000000u;
        cfg.framerate   = c->enc_fps ? c->enc_fps : 30u;
        cfg.gop_seconds = c->enc_gop ? c->enc_gop : 1u;
        cfg.profile     = c->enc_profile;
        cfg.level       = c->enc_level;
        cfg.rc_mode     = c->enc_rc;
        if (enc_submit(d, l, c, ACCEL_KIND_ENCCFG, &cfg, sizeof(cfg),
                       NULL, 0, NULL) < 0) {
            c->have_target = 0;
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        c->cfg_sent = 1;
        DBG("encoder configured: %s %ux%u %u bps",
            c->enc_codec == ACCEL_CODEC_HEVC ? "HEVC" : "H.264",
            c->enc_w, c->enc_h, cfg.bitrate);
    }

    struct accel_enc_frame fh;
    memset(&fh, 0, sizeof(fh));
    fh.width  = (uint32_t)s->width;
    fh.height = (uint32_t)s->height;
    fh.stride = (uint32_t)s->stride;
    fh.layout = ACCEL_LAYOUT_NV12;
    fh.uv_offset = (uint32_t)s->uv_off;

    uint64_t seq = 0;
    if (enc_submit(d, l, c, ACCEL_KIND_ENCFRAME, &fh, sizeof(fh),
                   s->mem, s->bytes, &seq) < 0) {
        c->have_target = 0;
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    pend_add_coded(d, seq, c->pending_coded);
    s->enc_coded   = c->pending_coded;
    s->enc_pending = 1;
    s->status      = VASurfaceRendering;

    c->have_coded  = 0;
    c->have_target = 0;
    c->n_submitted++;
    return VA_STATUS_SUCCESS;
}

/* ============================== libva entry points ====================== */

static VAStatus tva_Terminate(VADriverContextP ctx)
{
    struct tva_va_driver *d = D(ctx);
    if (!d) return VA_STATUS_SUCCESS;
    for (int i = 0; i < TVA_VA_MAX_SURFACES; i++)
        if (d->surf[i].used)
            surf_free_mem(&d->surf[i]);
    for (int i = 0; i < TVA_VA_MAX_BUFFERS; i++)
        if (!d->buf[i].aliases_surface)
            free(d->buf[i].data);
    for (int i = 0; i < TVA_VA_MAX_CONTEXTS; i++) {
        free(d->ctx[i].bs);
        free(d->ctx[i].av1_surface);
        tva_av1_stream_free(d->ctx[i].av1_stream);
    }
    free(d->scratch);
    tva_va_link_close(&d->link);
    free(d);
    ctx->pDriverData = NULL;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_QueryConfigProfiles(VADriverContextP ctx,
                                        VAProfile *list, int *num)
{
    if (!list || !num) return VA_STATUS_ERROR_INVALID_PARAMETER;
    int n = 0;
    for (size_t i = 0; i < N_PROF_ENT; i++) {
        int seen = 0;
        for (int j = 0; j < n; j++)
            if (list[j] == k_prof_entries[i].profile) { seen = 1; break; }
        if (!seen) list[n++] = k_prof_entries[i].profile;
    }
    *num = n;
    (void)ctx;
    DBG("QueryConfigProfiles -> %d", n);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_QueryConfigEntrypoints(VADriverContextP ctx,
                                           VAProfile profile,
                                           VAEntrypoint *list, int *num)
{
    if (!list || !num) return VA_STATUS_ERROR_INVALID_PARAMETER;
    int n = 0;
    for (size_t i = 0; i < N_PROF_ENT; i++)
        if (k_prof_entries[i].profile == profile)
            list[n++] = k_prof_entries[i].entry;
    *num = n;
    (void)ctx;
    if (!n) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_GetConfigAttributes(VADriverContextP ctx, VAProfile profile,
                                        VAEntrypoint entry,
                                        VAConfigAttrib *list, int num)
{
    if (!list) return VA_STATUS_ERROR_INVALID_PARAMETER;
    for (int i = 0; i < num; i++) {
        switch (list[i].type) {
        case VAConfigAttribRTFormat:
            list[i].value = VA_RT_FORMAT_YUV420;
            break;
        case VAConfigAttribMaxPictureWidth:
            list[i].value = 4096;
            break;
        case VAConfigAttribMaxPictureHeight:
            list[i].value = 4096;
            break;
        case VAConfigAttribRateControl:
            /* Only an encoder has a rate controller.  Reporting it for VLD
             * would let a client ask a decoder for CBR and get silence. */
            list[i].value = (entry == VAEntrypointEncSlice)
                                ? (VA_RC_CBR | VA_RC_VBR)
                                : VA_ATTRIB_NOT_SUPPORTED;
            break;
        default:
            list[i].value = VA_ATTRIB_NOT_SUPPORTED;
            break;
        }
    }
    (void)ctx; (void)profile;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_CreateConfig(VADriverContextP ctx, VAProfile profile,
                                 VAEntrypoint entry, VAConfigAttrib *list,
                                 int num, VAConfigID *out)
{
    struct tva_va_driver *d = D(ctx);
    if (!out) return VA_STATUS_ERROR_INVALID_PARAMETER;

    int ok = 0;
    for (size_t i = 0; i < N_PROF_ENT; i++)
        if (k_prof_entries[i].profile == profile && k_prof_entries[i].entry == entry)
            ok = 1;
    if (!ok) return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;

    int id = id_alloc_cfg(d);
    if (!id) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    struct tva_va_config *c = &d->cfg[id - 1];
    c->profile = profile;
    c->entry   = entry;
    c->rt_format = VA_RT_FORMAT_YUV420;
    for (int i = 0; i < num; i++) {
        if (list[i].type == VAConfigAttribRTFormat && list[i].value)
            c->rt_format = list[i].value;
        if (list[i].type == VAConfigAttribRateControl && list[i].value)
            c->rc_mode = list[i].value;
    }

    *out = (VAConfigID)id;
    DBG("CreateConfig profile=%d entry=%d -> id=%d", profile, entry, id);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_DestroyConfig(VADriverContextP ctx, VAConfigID id)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_config *c = cfg_get(d, id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONFIG;
    c->used = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_QueryConfigAttributes(VADriverContextP ctx, VAConfigID id,
                                          VAProfile *profile,
                                          VAEntrypoint *entry,
                                          VAConfigAttrib *list, int *num)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_config *c = cfg_get(d, id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONFIG;
    if (profile) *profile = c->profile;
    if (entry)   *entry   = c->entry;
    if (!num) return VA_STATUS_ERROR_INVALID_PARAMETER;
    /* The caller sizes the array from vaMaxNumConfigAttributes() and passes
     * the count uninitialised (libva does not preset it); report the one
     * attribute every config has: the RT format.  Chrome refuses a profile
     * whose config reports no RTFormat at all (FillProfileInfo_Locked). */
    int n = 0;
    if (list) {
        list[n].type  = VAConfigAttribRTFormat;
        list[n].value = VA_RT_FORMAT_YUV420;
        n++;
    }
    *num = n;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_CreateContext(VADriverContextP ctx, VAConfigID cfg_id,
                                  int width, int height, int flag,
                                  VASurfaceID *targets, int num_targets,
                                  VAContextID *out)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_config *c = cfg_get(d, cfg_id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONFIG;
    if (!out) return VA_STATUS_ERROR_INVALID_PARAMETER;

    int id = id_alloc_ctx(d);
    if (!id) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    struct tva_va_context *x = &d->ctx[id - 1];
    x->config  = cfg_id;
    x->profile = c->profile;
    x->entry   = c->entry;
    x->width   = width;
    x->height  = height;
    x->enc_rc  = c->rc_mode;
    x->enc_profile = (uint32_t)c->profile;
    x->enc_codec = (c->profile == VAProfileHEVCMain ||
                    c->profile == VAProfileHEVCMain10)
                       ? ACCEL_CODEC_HEVC : ACCEL_CODEC_H264;
    (void)flag; (void)targets; (void)num_targets;

    *out = (VAContextID)id;
    DBG("CreateContext cfg=%d %dx%d -> id=%d", cfg_id, width, height, id);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_DestroyContext(VADriverContextP ctx, VAContextID id)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_context *x = ctx_get(d, id);
    if (!x) return VA_STATUS_ERROR_INVALID_CONTEXT;
    free(x->bs);
    free(x->av1_surface);
    tva_av1_stream_free(x->av1_stream);
    memset(x, 0, sizeof(*x));
    return VA_STATUS_SUCCESS;
}

static VAStatus make_surfaces(struct tva_va_driver *d, unsigned int format,
                              unsigned int width, unsigned int height,
                              VASurfaceID *surfaces, unsigned int num)
{
    if (!surfaces || !num) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (format != VA_RT_FORMAT_YUV420)
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;

    unsigned int made = 0;
    for (; made < num; made++) {
        int id = id_alloc_surf(d);
        if (!id) break;
        struct tva_va_surface *s = &d->surf[id - 1];
        s->format = (int)format;
        s->status = VASurfaceReady;
        if (surf_alloc_mem(s, (int)width, (int)height) < 0) {
            s->used = 0;
            break;
        }
        surfaces[made] = (VASurfaceID)id;
    }
    if (made < num) {
        for (unsigned int i = 0; i < made; i++) {
            struct tva_va_surface *s = surf_get(d, surfaces[i]);
            if (s) { surf_free_mem(s); memset(s, 0, sizeof(*s)); s->dmabuf_fd = -1; }
        }
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    if (made && d->link.ch && (d->link.caps & ACCEL_CAP_DMABUF) &&
        dmabuf_enabled()) {
        struct tva_va_surface *list[TVA_VA_MAX_SURFACES];
        if (made <= TVA_VA_MAX_SURFACES) {
            for (unsigned int i = 0; i < made; i++)
                list[i] = surf_get(d, surfaces[i]);
            (void)surf_try_dmabuf_batch(d, list, (int)made);
        }
    }
    DBG("CreateSurfaces %ux%u x%u", width, height, num);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_CreateSurfaces(VADriverContextP ctx, int width, int height,
                                   int format, int num, VASurfaceID *surfaces)
{
    return make_surfaces(D(ctx), (unsigned int)format, (unsigned int)width,
                         (unsigned int)height, surfaces, (unsigned int)num);
}

static VAStatus tva_CreateSurfaces2(VADriverContextP ctx, unsigned int format,
                                    unsigned int width, unsigned int height,
                                    VASurfaceID *surfaces, unsigned int num,
                                    VASurfaceAttrib *attribs,
                                    unsigned int num_attribs)
{
    /* VA_SURFACE_ATTRIB_PIXEL_FORMAT carries a FOURCC (VA_FOURCC_NV12), NOT an
     * RT format (VA_RT_FORMAT_*).  Conflating the two is a real bug that cost
     * a debugging session: ffmpeg's AVHWFramesContext calls this with
     * format=VA_RT_FORMAT_YUV420 AND lists NV12 as an attribute, so assigning
     * the fourcc over `format` turned a perfectly valid request into
     * "Failed to create surface: 22" and made ffmpeg silently fall back to
     * software decoding.
     *
     * The attribute is validated, not applied: every surface this driver
     * allocates is NV12, because that is what the decoder hands back. */
    for (unsigned int i = 0; i < num_attribs; i++) {
        if (attribs[i].flags != VA_SURFACE_ATTRIB_SETTABLE)
            continue;
        if (attribs[i].type == VASurfaceAttribPixelFormat) {
            unsigned int fourcc = (unsigned int)attribs[i].value.value.i;
            DBG("CreateSurfaces2 pixel format fourcc=0x%08x", fourcc);
            switch (fourcc) {
            case VA_FOURCC_NV12:
            case VA_FOURCC_I420:
            case VA_FOURCC_YV12:
            case VA_FOURCC_NV21:
                break;              /* all stored as NV12 here */
            default:
                DBG("CreateSurfaces2: unsupported fourcc 0x%08x", fourcc);
                return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
            }
        }
    }
    DBG("CreateSurfaces2 format=0x%x %ux%u x%u, %u attrib(s)",
        format, width, height, num, num_attribs);
    if (format == 0)
        format = VA_RT_FORMAT_YUV420;
    return make_surfaces(D(ctx), format, width, height, surfaces, num);
}

static VAStatus tva_DestroySurfaces(VADriverContextP ctx, VASurfaceID *list,
                                    int num)
{
    struct tva_va_driver *d = D(ctx);
    if (!list) return VA_STATUS_ERROR_INVALID_PARAMETER;
    VAStatus rc = VA_STATUS_SUCCESS;
    for (int i = 0; i < num; i++) {
        struct tva_va_surface *s = surf_get(d, list[i]);
        if (!s) continue;
        if (s->lock_count > 0) {
            rc = VA_STATUS_ERROR_SURFACE_BUSY;
            continue;
        }
        surf_free_mem(s);
        memset(s, 0, sizeof(*s));
        s->dmabuf_fd = -1;
    }
    return rc;
}

static VAStatus tva_QuerySurfaceAttributes(VADriverContextP ctx, VAConfigID cfg,
                                           VASurfaceAttrib *list,
                                           unsigned int *num)
{
    (void)ctx; (void)cfg;
    if (!num) return VA_STATUS_ERROR_INVALID_PARAMETER;
    DBG("QuerySurfaceAttributes list=%p in_num=%u", (void *)list, *num);
    static const unsigned int supported[] = {
        VASurfaceAttribPixelFormat, VASurfaceAttribMinWidth,
        VASurfaceAttribMaxWidth, VASurfaceAttribMinHeight,
        VASurfaceAttribMaxHeight, VASurfaceAttribMemoryType,
    };
    unsigned int n = 0;
    if (!list) { *num = (unsigned int)(sizeof(supported)/sizeof(supported[0])); return VA_STATUS_SUCCESS; }
    for (unsigned int i = 0; i < sizeof(supported)/sizeof(supported[0]); i++) {
        if (n >= *num) break;
        memset(&list[n], 0, sizeof(list[n]));
        list[n].type = supported[i];
        list[n].flags = VA_SURFACE_ATTRIB_GETTABLE;
        switch (supported[i]) {
        case VASurfaceAttribPixelFormat:
            list[n].value.type = VAGenericValueTypeInteger;
            list[n].value.value.i = VA_FOURCC_NV12;
            break;
        case VASurfaceAttribMinWidth:  case VASurfaceAttribMinHeight:
            list[n].value.type = VAGenericValueTypeInteger;
            list[n].value.value.i = 16;
            break;
        case VASurfaceAttribMaxWidth:  case VASurfaceAttribMaxHeight:
            list[n].value.type = VAGenericValueTypeInteger;
            list[n].value.value.i = 4096;
            break;
        case VASurfaceAttribMemoryType:
            list[n].value.type = VAGenericValueTypeInteger;
            list[n].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
            break;
        default: break;
        }
        n++;
    }
    *num = n;
    DBG("QuerySurfaceAttributes -> %u", *num);
    return VA_STATUS_SUCCESS;
}

/* -------------------------------------------------------------- buffers */
static VAStatus tva_CreateBuffer(VADriverContextP ctx, VAContextID ctx_id,
                                 VABufferType type, unsigned int size,
                                 unsigned int num_elements, void *data,
                                 VABufferID *out)
{
    struct tva_va_driver *d = D(ctx);
    if (!out) return VA_STATUS_ERROR_INVALID_PARAMETER;
    /* A decode context is not required for every buffer type (image buffers
     * and the encode parameter buffers are created against a context too, but
     * libva passes VA_INVALID_ID for the picture-level ones). */
    if (ctx_id != VA_INVALID_ID && !ctx_get(d, ctx_id))
        return VA_STATUS_ERROR_INVALID_CONTEXT;

    size_t bytes = (size_t)size * (size_t)(num_elements ? num_elements : 1);
    if (bytes == 0) bytes = 1;

    int id = id_alloc_buf(d);
    if (!id) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    struct tva_va_buffer *b = &d->buf[id - 1];
    b->type = type;
    b->size = bytes;
    b->num_elements = num_elements ? num_elements : 1;
    b->data = calloc(1, bytes);
    if (!b->data) { b->used = 0; return VA_STATUS_ERROR_ALLOCATION_FAILED; }
    if (data) memcpy(b->data, data, bytes);

    *out = (VABufferID)id;
    DBG("CreateBuffer type=%d size=%u n=%u -> id=%d", type, size,
        num_elements, id);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_DestroyBuffer(VADriverContextP ctx, VABufferID id)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_buffer *b = buf_get(d, id);
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!b->aliases_surface)
        free(b->data);
    memset(b, 0, sizeof(*b));
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_BufferSetNumElements(VADriverContextP ctx, VABufferID id,
                                         unsigned int n)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_buffer *b = buf_get(d, id);
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    b->num_elements = n ? n : 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_MapBuffer(VADriverContextP ctx, VABufferID id, void **ptr);

/* libva 2.19+ uses BUFFER INFO to validate a buffer id before it lets the
 * application map it.  Leaving this as the generated stub made vaMapBuffer()
 * return VA_STATUS_ERROR_UNIMPLEMENTED (20, "the requested function is not
 * implemented") without ever reaching the driver - measured: a real decode
 * stored 82 frames and the read-back still reported "not implemented".  The
 * stub was the whole bug. */
static VAStatus tva_BufferInfo(VADriverContextP ctx, VABufferID id,
                               VABufferType *type, unsigned int *size,
                               unsigned int *num_elements)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_buffer *b = buf_get(d, id);
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (type) *type = b->type;
    if (size) *size = (unsigned int)b->size;
    if (num_elements) *num_elements = b->num_elements;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_MapBuffer2(VADriverContextP ctx, VABufferID id,
                               void **ptr, uint32_t flags)
{
    (void)flags;
    return tva_MapBuffer(ctx, id, ptr);
}

static VAStatus tva_MapBuffer(VADriverContextP ctx, VABufferID id, void **ptr)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_buffer *b = buf_get(d, id);
    DBG("MapBuffer id=%u -> %s (%p)", id, b && b->data ? "ok" : "miss",
        b ? b->data : NULL);
    if (!b || !ptr) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (b->aliases_surface && !surf_get(d, b->surface))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    *ptr = b->data;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_UnmapBuffer(VADriverContextP ctx, VABufferID id)
{
    struct tva_va_driver *d = D(ctx);
    if (!buf_get(d, id)) return VA_STATUS_ERROR_INVALID_BUFFER;
    return VA_STATUS_SUCCESS;
}

/* --------------------------------------------------------------- images */
static VAStatus tva_QueryImageFormats(VADriverContextP ctx, VAImageFormat *list,
                                      int *num)
{
    if (!num) return VA_STATUS_ERROR_INVALID_PARAMETER;
    static const VAImageFormat nv12 = {
        .fourcc = VA_FOURCC_NV12,
        .byte_order = VA_LSB_FIRST,
        .bits_per_pixel = 12,
    };
    if (list) list[0] = nv12;
    *num = 1;
    (void)ctx;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_CreateImage(VADriverContextP ctx, VAImageFormat *format,
                                int width, int height, VAImage *image)
{
    struct tva_va_driver *d = D(ctx);
    if (!format || !image) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (format->fourcc != VA_FOURCC_NV12)
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;

    int w = (width + 63) & ~63;
    size_t bytes = (size_t)w * (size_t)height * 3 / 2;

    int bid = id_alloc_buf(d);
    if (!bid) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    struct tva_va_buffer *b = &d->buf[bid - 1];
    b->type = VAImageBufferType;
    b->size = bytes;
    b->num_elements = 1;
    b->data = calloc(1, bytes);
    if (!b->data) { b->used = 0; return VA_STATUS_ERROR_ALLOCATION_FAILED; }

    int iid = id_alloc_img(d);
    if (!iid) { free(b->data); b->used = 0; return VA_STATUS_ERROR_MAX_NUM_EXCEEDED; }
    struct tva_va_image *im = &d->img[iid - 1];
    memset(&im->img, 0, sizeof(im->img));
    im->img.image_id = (VAImageID)iid;
    im->img.buf      = (VABufferID)bid;
    im->img.format   = *format;
    im->img.width    = (unsigned int)width;
    im->img.height   = (unsigned int)height;
    im->img.data_size = (unsigned int)bytes;
    im->img.num_planes = 2;
    im->img.pitches[0] = (unsigned int)w;
    im->img.pitches[1] = (unsigned int)w;
    im->img.offsets[0] = 0;
    im->img.offsets[1] = (unsigned int)((size_t)w * (size_t)height);
    *image = im->img;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_DeriveImage(VADriverContextP ctx, VASurfaceID sid,
                                VAImage *image)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s || !image) return VA_STATUS_ERROR_INVALID_SURFACE;

    int iid = id_alloc_img(d);
    if (!iid) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    int bid = id_alloc_buf(d);
    if (!bid) { d->img[iid - 1].used = 0; return VA_STATUS_ERROR_MAX_NUM_EXCEEDED; }

    /* The derived image ALIASES the surface memory: vaMapBuffer on it must
     * hand back the pixels with no copy and no second buffer to keep in sync.
     * That is why tva_va_buffer has an aliases_surface flag. */
    struct tva_va_buffer *b = &d->buf[bid - 1];
    b->type = VAImageBufferType;
    b->size = s->bytes;
    b->num_elements = 1;
    b->data = s->mem;
    b->aliases_surface = 1;
    b->surface = sid;

    struct tva_va_image *im = &d->img[iid - 1];
    memset(&im->img, 0, sizeof(im->img));
    im->img.image_id   = (VAImageID)iid;
    im->img.buf        = (VABufferID)bid;
    im->img.format.fourcc = VA_FOURCC_NV12;
    im->img.format.byte_order = VA_LSB_FIRST;
    im->img.format.bits_per_pixel = 12;
    im->img.width      = (unsigned int)s->width;
    im->img.height     = (unsigned int)s->height;
    im->img.data_size  = (unsigned int)s->bytes;
    im->img.num_planes = 2;
    im->img.pitches[0] = (unsigned int)s->stride;
    im->img.pitches[1] = (unsigned int)s->stride;
    im->img.offsets[0] = 0;
    im->img.offsets[1] = (unsigned int)s->uv_off;
    im->surface = sid;
    *image = im->img;
    DBG("DeriveImage surface=%u -> image=%u buf=%u (aliases surface memory)",
        sid, im->img.image_id, im->img.buf);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_DestroyImage(VADriverContextP ctx, VAImageID id)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_image *im = img_get(d, id);
    if (!im) return VA_STATUS_ERROR_INVALID_IMAGE;
    struct tva_va_buffer *b = buf_get(d, im->img.buf);
    if (b) {
        if (!b->aliases_surface) free(b->data);
        memset(b, 0, sizeof(*b));
    }
    memset(im, 0, sizeof(*im));
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_GetImage(VADriverContextP ctx, VASurfaceID sid,
                             int x, int y, unsigned int w, unsigned int h,
                             VAImageID image_id)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    struct tva_va_image *im = img_get(d, image_id);
    if (!im) return VA_STATUS_ERROR_INVALID_IMAGE;
    struct tva_va_buffer *b = buf_get(d, im->img.buf);
    if (!b || !s->mem || !b->data) return VA_STATUS_ERROR_INVALID_BUFFER;

    /* va.h: PutImage/GetImage against the surface an image was derived from
     * return VA_STATUS_ERROR_SURFACE_BUSY. */
    if (im->surface && im->surface == sid)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (im->img.format.fourcc != VA_FOURCC_NV12)
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    if (x < 0 || y < 0 || !w || !h ||
        (size_t)x + w > (size_t)s->width || (size_t)y + h > (size_t)s->height ||
        w > im->img.width || h > im->img.height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;

    uint8_t *dst = b->data;
    for (unsigned int r = 0; r < h; r++) {
        size_t doff = im->img.offsets[0] + (size_t)r * im->img.pitches[0];
        size_t soff = (size_t)(y + (int)r) * (size_t)s->stride + (size_t)x;
        if (doff + w > b->size) return VA_STATUS_ERROR_INVALID_PARAMETER;
        memcpy(dst + doff, s->mem + soff, w);
    }
    unsigned int cw = (w + 1) & ~1u, ch = (h + 1) / 2;
    unsigned int cx = (unsigned int)x & ~1u, cy = (unsigned int)y & ~1u;
    for (unsigned int r = 0; r < ch; r++) {
        size_t doff = im->img.offsets[1] + (size_t)r * im->img.pitches[1];
        size_t soff = s->uv_off + (size_t)(cy / 2 + r) * (size_t)s->stride + cx;
        if (doff + cw > b->size) return VA_STATUS_ERROR_INVALID_PARAMETER;
        memcpy(dst + doff, s->mem + soff, cw);
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_PutImage(VADriverContextP ctx, VASurfaceID sid,
                             VAImageID iid, int sx, int sy,
                             unsigned int sw, unsigned int sh,
                             int dx, int dy,
                             unsigned int dw, unsigned int dh)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    struct tva_va_image *im = img_get(d, iid);
    if (!im) return VA_STATUS_ERROR_INVALID_IMAGE;
    struct tva_va_buffer *b = buf_get(d, im->img.buf);
    if (!b || !s->mem || !b->data) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (im->surface && im->surface == sid)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (im->img.format.fourcc != VA_FOURCC_NV12)
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;

    /* No scaling on vaPutImage: scale with VPP instead.  Default 0 extents to
     * the remaining source/destination dimensions per libva convention. */
    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 || (unsigned int)sx >= im->img.width ||
        (unsigned int)sy >= im->img.height || (unsigned int)dx >= (unsigned int)s->width ||
        (unsigned int)dy >= (unsigned int)s->height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (sw == 0) sw = im->img.width - (unsigned int)sx;
    if (sh == 0) sh = im->img.height - (unsigned int)sy;
    if (dw == 0) dw = (unsigned int)(s->width - dx);
    if (dh == 0) dh = (unsigned int)(s->height - dy);
    if (sw != dw || sh != dh || !sw || !sh ||
        (size_t)sx + sw > im->img.width || (size_t)sy + sh > im->img.height ||
        (size_t)dx + dw > (size_t)s->width || (size_t)dy + dh > (size_t)s->height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;

    const uint8_t *src = b->data;
    for (unsigned int r = 0; r < sh; r++) {
        size_t soff = im->img.offsets[0] + (size_t)(sy + (int)r) * im->img.pitches[0] + (size_t)sx;
        size_t doff = (size_t)(dy + (int)r) * (size_t)s->stride + (size_t)dx;
        if (soff + sw > b->size) return VA_STATUS_ERROR_INVALID_PARAMETER;
        memcpy(s->mem + doff, src + soff, sw);
    }
    unsigned int cw = (dw + 1) & ~1u, ch = (sh + 1) / 2;
    unsigned int scx = (unsigned int)sx & ~1u, scy = (unsigned int)sy / 2;
    unsigned int dcx = (unsigned int)dx & ~1u, dcy = (unsigned int)dy / 2;
    for (unsigned int r = 0; r < ch; r++) {
        size_t soff = im->img.offsets[1] + (size_t)(scy + r) * im->img.pitches[1] + scx;
        size_t doff = s->uv_off + (size_t)(dcy + r) * (size_t)s->stride + dcx;
        if (soff + cw > b->size) return VA_STATUS_ERROR_INVALID_PARAMETER;
        memcpy(s->mem + doff, src + soff, cw);
    }
    s->status = VASurfaceReady;
    return VA_STATUS_SUCCESS;
}

/* --------------------------------------------------------------- decode */
static VAStatus tva_BeginPicture(VADriverContextP ctx, VAContextID id,
                                 VASurfaceID target)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_context *c = ctx_get(d, id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!surf_get(d, target)) return VA_STATUS_ERROR_INVALID_SURFACE;
    c->target = target;
    c->have_target = 1;
    c->bs_len = 0;
    c->failed = 0;
    /* Slice parameters belong to one picture.  Without this a picture that
     * never received a VASliceParameterBufferH264 would inherit the previous
     * picture's num_ref_idx values and the synthetic PPS would be built from
     * data that describes a different picture - exactly what fail-closed is
     * supposed to prevent.  have_pic is NOT cleared: VA-API clients may send
     * the picture parameters once for a sequence, and that lifetime is not yet
     * measured. */
    c->have_slice = 0;
    c->slice_conflict = 0;
    c->have_vp8_slice = 0;
    c->av1_pic_this = 0;
    c->have_av1_slice = 0;
    c->vpp_have_pipe = 0;
    struct tva_va_surface *s = surf_get(d, target);
    s->status = VASurfaceRendering;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_RenderPicture(VADriverContextP ctx, VAContextID id,
                                  VABufferID *buffers, int num)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_context *c = ctx_get(d, id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;

    for (int i = 0; i < num; i++) {
        struct tva_va_buffer *b = buf_get(d, buffers[i]);
        if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;

        DBG("RenderPicture buf[%d] type=%d size=%zu first=%02x%02x%02x%02x",
            i, (int)b->type, b->size,
            b->size > 0 ? ((uint8_t *)b->data)[0] : 0,
            b->size > 1 ? ((uint8_t *)b->data)[1] : 0,
            b->size > 2 ? ((uint8_t *)b->data)[2] : 0,
            b->size > 3 ? ((uint8_t *)b->data)[3] : 0);

        if (c->entry == VAEntrypointEncSlice) {
            /* Encoder parameter buffers describe the picture; they are not
             * bitstream and must never be accumulated as if they were. */
            if (b->type == VAEncSequenceParameterBufferType)
                enc_read_seq(c, b->data, b->size);
            else if (b->type == VAEncPictureParameterBufferType)
                enc_read_pic(c, b->data, b->size);
            continue;
        }

        if (c->entry == VAEntrypointVideoProc) {
            if (b->type != VAProcPipelineParameterBufferType)
                continue;
            if (b->size < sizeof(VAProcPipelineParameterBuffer))
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            VAProcPipelineParameterBuffer p;
            memcpy(&p, b->data, sizeof(p));
            if (p.pipeline_flags & VA_PROC_PIPELINE_SUBPICTURES)
                return VA_STATUS_ERROR_FLAG_NOT_SUPPORTED;
            /* Filter chain: this driver performs scaling/crop directly in
             * the pipeline and supports no filter modules, so any filter
             * other than VAProcFilterNone is refused here, as va_vpp.h
             * specifies for vaRenderPicture(). */
            for (uint32_t k = 0; k < p.num_filters; k++) {
                if (!p.filters) return VA_STATUS_ERROR_INVALID_PARAMETER;
                struct tva_va_buffer *fb = buf_get(d, p.filters[k]);
                if (!fb) return VA_STATUS_ERROR_INVALID_BUFFER;
                if (fb->type != VAProcFilterParameterBufferType ||
                    fb->size < sizeof(VAProcFilterParameterBufferBase))
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                VAProcFilterParameterBufferBase fbase;
                memcpy(&fbase, fb->data, sizeof(fbase));
                if (fbase.type != VAProcFilterNone)
                    return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
            }
            if (!surf_get(d, p.surface))
                return VA_STATUS_ERROR_INVALID_SURFACE;
            c->vpp_src_surface = p.surface;
            c->vpp_has_src_rect = p.surface_region != NULL;
            if (p.surface_region) c->vpp_src_rect = *p.surface_region;
            c->vpp_has_dst_rect = p.output_region != NULL;
            if (p.output_region) c->vpp_dst_rect = *p.output_region;
            c->vpp_bg_color = p.output_background_color;
            c->vpp_pipeline_flags = p.pipeline_flags;
            c->vpp_filter_flags = p.filter_flags;
            c->vpp_have_pipe = 1;
            continue;
        }

        switch (b->type) {
        case VAPictureParameterBufferType:
            /* Keep the newest picture parameters; the SPS/PPS builder needs
             * them and ffmpeg supplies them in decoded form. */
            if ((c->profile == VAProfileAV1Profile0 ||
                 c->profile == VAProfileAV1Profile1)) {
                /* AV1 first: its picture buffer is larger than H.264's, so
                 * the H.264 branch below would otherwise swallow it whole.
                 * It is also the marker that distinguishes ffmpeg's AV1
                 * path (which needs the IVF stream) from the smoke tool's
                 * raw whole-TU submission (which must keep working). */
                if (b->size >= sizeof(VADecPictureParameterBufferAV1)) {
                    memcpy(&c->av1_pic, b->data, sizeof(c->av1_pic));
                    c->have_av1_pic = 1;
                    c->av1_pic_this = 1;
                }
            } else if (b->size >= sizeof(VAPictureParameterBufferH264) &&
                c->profile != VAProfileHEVCMain &&
                c->profile != VAProfileHEVCMain10) {
                memcpy(&c->pic, b->data, sizeof(c->pic));
                c->have_pic = 1;
            } else if ((c->profile == VAProfileHEVCMain ||
                        c->profile == VAProfileHEVCMain10) &&
                       b->size >= sizeof(VAPictureParameterBufferHEVC)) {
                memcpy(&c->hevc_pic, b->data, sizeof(c->hevc_pic));
                c->have_pic = 1;
            } else if (c->profile == VAProfileVP8Version0_3 &&
                       b->size >= sizeof(VAPictureParameterBufferVP8)) {
                memcpy(&c->vp8_pic, b->data, sizeof(c->vp8_pic));
                c->have_vp8_pic = 1;
            }
            break;
        case VASliceParameterBufferType:
            /* num_ref_idx_l0/l1 belong to the slice buffer, and its header
             * documents them as the PPS defaults when the override flag is
             * clear - which is exactly what the synthetic PPS has to carry. */
            if ((c->profile == VAProfileAV1Profile0 ||
                 c->profile == VAProfileAV1Profile1)) {
                if (b->size >= sizeof(VASliceParameterBufferAV1)) {
                    memcpy(&c->av1_slice, b->data, sizeof(c->av1_slice));
                    c->have_av1_slice = 1;
                }
            } else if (b->size >= sizeof(VASliceParameterBufferH264) &&
                c->profile != VAProfileHEVCMain &&
                c->profile != VAProfileHEVCMain10) {
                const VASliceParameterBufferH264 *sp = b->data;
                if (!c->have_slice) {
                    c->slice_ref_l0 = sp->num_ref_idx_l0_active_minus1;
                    c->slice_ref_l1 = sp->num_ref_idx_l1_active_minus1;
                } else if (c->slice_ref_l0 != sp->num_ref_idx_l0_active_minus1 ||
                           c->slice_ref_l1 != sp->num_ref_idx_l1_active_minus1) {
                    c->slice_conflict = 1;
                }
                memcpy(&c->slice, b->data, sizeof(c->slice));
                c->have_slice = 1;
            } else if (c->profile == VAProfileVP8Version0_3 &&
                       b->size >= sizeof(VASliceParameterBufferVP8)) {
                memcpy(&c->vp8_slice, b->data, sizeof(c->vp8_slice));
                c->have_vp8_slice = 1;
            }
            break;
        case VASliceDataBufferType:
        case VAEncCodedBufferType: {
            /* Only slice DATA is bitstream.  Slice PARAMETER buffers describe
             * the slices but carry no codec bytes; feeding them to MediaCodec
             * would corrupt the stream. */
            if (c->bs_len + b->size > c->bs_cap) {
                size_t cap = c->bs_cap ? c->bs_cap : 65536;
                while (cap < c->bs_len + b->size) cap *= 2;
                if (cap > TVA_VA_MAX_NAL) cap = TVA_VA_MAX_NAL;
                if (cap < c->bs_len + b->size) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
                uint8_t *nb = realloc(c->bs, cap);
                if (!nb) return VA_STATUS_ERROR_ALLOCATION_FAILED;
                c->bs = nb;
                c->bs_cap = cap;
            }
            memcpy(c->bs + c->bs_len, b->data, b->size);
            c->bs_len += b->size;
            break;
        }
        default:
            break;      /* parameters, IQ matrices, ... : nothing to forward */
        }
    }
    return VA_STATUS_SUCCESS;
}


/* ---------------- H.264 parameter-set file validation ------------------- */
/* What "validated" means here, exactly.
 *
 * A file that merely CONTAINS an SPS and a PPS is not a usable parameter set:
 * the PPS has to reference an SPS that is present, no NAL may be cut short,
 * and a second, conflicting definition must not be silently out-voted by
 * whichever came first.
 *
 * The file is scanned as a STREAM, PS_CHUNK bytes at a time.  The rolling
 * state keeps only the current NAL (and only its first PS_CAND_MAX bytes), so
 * parameter sets may sit anywhere in the file and file size is not a format
 * limit; PS_READ_LIMIT is a runaway guard only.  A NAL is complete when the
 * next start code or EOF is seen - both are real boundaries in Annex-B - so a
 * NAL split across two reads is never mistaken for a cut one.  A NAL still
 * open when the read guard stops the scan is dropped unvalidated.
 *
 * The scan keeps going to EOF even after both parameter sets have been found:
 * a later, conflicting definition must still be caught rather than out-voted
 * by the first one.
 *
 * The checks stop at the NAL header, the emulation-prevention bytes and the
 * leading Exp-Golomb fields:
 *   - NAL header: forbidden_zero_bit must be 0 in every NAL the stream
 *     declares; for types 7/8 nal_ref_idc must also be non-zero (parameter
 *     sets are reference NALs).  A failure is ps_nal_invalid_header.
 *   - emulation prevention: 00 00 03 is only an escape when the byte it
 *     protects is 00..03; anything else (or a dangling 03) cannot have been
 *     produced by an encoder and is ps_nal_invalid_epb.
 *   - SPS: profile_idc, the constraint flags, level_idc and
 *     seq_parameter_set_id must be readable without running past the RBSP;
 *     PPS: pic_parameter_set_id and seq_parameter_set_id likewise.
 * The REST of the SPS/PPS syntax is NOT parsed (dimensions, VUI, HRD, ...),
 * so acceptance here means the bytes examined are structurally well formed,
 * not that the parameter set is semantically correct.
 *
 * Everything below is bounds-checked. */
enum {
    PS_ERR_SYNTAX = -1,   /* field cannot be read inside the RBSP        */
    PS_ERR_EPB    = -2,   /* emulation-prevention escaping is malformed  */
    PS_ERR_HEADER = -3,   /* NAL header invalid for an SPS/PPS           */
};

/* Bounds.  A real SPS/PPS is tens of bytes; the cap keeps the rolling state
 * small and bounds the Exp-Golomb scratch buffer. */
#define PS_CAND_MAX   (1u << 10)     /* bytes kept per candidate NAL      */
#define PS_CHUNK      (64u << 10)    /* bytes read per fread()            */
#define PS_READ_LIMIT (512ull << 20) /* total scan guard, not a format rule */

/* Strip emulation prevention.
 * 1 = stripped into out, 0 = out is too small, PS_ERR_EPB = malformed. */
static int ps_unepb(const uint8_t *in, size_t n, uint8_t *out, size_t cap,
                    size_t *on)
{
    size_t o = 0; int zeros = 0;
    for (size_t i = 0; i < n; i++) {
        if (zeros >= 2 && in[i] == 3) {
            /* 00 00 03 is legal only as an escape, and the escaped byte must
             * itself be 00, 01, 02 or 03.  A trailing 03 with no protected
             * byte is likewise impossible: the encoder would have written it
             * as data, not as an escape. */
            if (i + 1 >= n || in[i + 1] > 3) return PS_ERR_EPB;
            zeros = 0;
            continue;
        }
        if (o >= cap) return 0;
        out[o++] = in[i];
        zeros = (in[i] == 0) ? zeros + 1 : 0;
    }
    *on = o;
    return 1;
}

struct ps_br { const uint8_t *p; size_t n, bit; int err; };

static unsigned ps_u(struct ps_br *r, int bits)
{
    unsigned v = 0;
    while (bits--) {
        if (r->bit / 8 >= r->n) { r->err = 1; return 0; }
        v = (v << 1) | ((r->p[r->bit / 8] >> (7 - (r->bit % 8))) & 1u);
        r->bit++;
    }
    return v;
}

/* Exp-Golomb, with both ways of overrunning the RBSP caught: ps_u() sets err
 * when a bit is read past the end, and the leading-zero count is capped at 31
 * so (1u << z) can never shift out of range.  Callers must test r.err. */
static unsigned ps_ue(struct ps_br *r)
{
    int z = 0;
    while (!r->err) {
        unsigned b = ps_u(r, 1);
        if (r->err) return 0;
        if (b) break;
        if (++z > 31) { r->err = 1; return 0; }
    }
    return (1u << z) - 1 + ps_u(r, z);
}

/* NAL header validity, shared by SPS and PPS.  Both are reference NALs, so
 * nal_ref_idc == 0 is as malformed as a set forbidden_zero_bit. */
static int ps_nal_header_ok(const uint8_t *nal, size_t len, unsigned type)
{
    if (len < 1) return 0;
    if (nal[0] & 0x80) return 0;                /* forbidden_zero_bit    */
    if (((nal[0] >> 5) & 3u) == 0) return 0;    /* SPS/PPS are references */
    return (unsigned)(nal[0] & 0x1f) == type;
}

/* SPS: profile_idc, constraint flags, level_idc, then seq_parameter_set_id. */
static int ps_sps_id(const uint8_t *nal, size_t len, unsigned *id)
{
    if (!ps_nal_header_ok(nal, len, 7)) return PS_ERR_HEADER;
    if (len < 4) return PS_ERR_SYNTAX;
    uint8_t rbsp[PS_CAND_MAX]; size_t rn = 0;
    int rc = ps_unepb(nal + 1, len - 1, rbsp, sizeof rbsp, &rn);
    if (rc == PS_ERR_EPB) return PS_ERR_EPB;
    if (rc != 1) return PS_ERR_SYNTAX;
    struct ps_br r = { rbsp, rn, 0, 0 };
    (void)ps_u(&r, 8); (void)ps_u(&r, 8); (void)ps_u(&r, 8);
    unsigned v = ps_ue(&r);
    if (r.err || v > 31) return PS_ERR_SYNTAX;
    *id = v;
    return 0;
}

/* PPS: pic_parameter_set_id then seq_parameter_set_id. */
static int ps_pps_ids(const uint8_t *nal, size_t len, unsigned *pps,
                      unsigned *sps)
{
    if (!ps_nal_header_ok(nal, len, 8)) return PS_ERR_HEADER;
    if (len < 3) return PS_ERR_SYNTAX;
    uint8_t rbsp[PS_CAND_MAX]; size_t rn = 0;
    int rc = ps_unepb(nal + 1, len - 1, rbsp, sizeof rbsp, &rn);
    if (rc == PS_ERR_EPB) return PS_ERR_EPB;
    if (rc != 1) return PS_ERR_SYNTAX;
    struct ps_br r = { rbsp, rn, 0, 0 };
    unsigned pi = ps_ue(&r);
    unsigned si = ps_ue(&r);
    if (r.err || pi > 255 || si > 31) return PS_ERR_SYNTAX;
    *pps = pi;
    *sps = si;
    return 0;
}

/* At most one definition of each kind is kept; this is the first one seen. */
struct ps_def {
    int      have;
    uint8_t  nal[PS_CAND_MAX];
    size_t   n;
    unsigned id;
};

struct ps_found {
    struct ps_def sps, pps;
    unsigned      pps_ref;   /* seq_parameter_set_id carried by the PPS */
    const char   *why;       /* first fatal reason, NULL while acceptable */
};

/* Duplicate means the same NAL BYTES, not the same id: two definitions that
 * share an id but differ are a conflict, and comparing ids alone would
 * silently pick whichever came first. */
static int ps_take_sps(struct ps_found *f, const uint8_t *nal, size_t len)
{
    unsigned id = 0;
    int rc = ps_sps_id(nal, len, &id);
    if (rc == PS_ERR_HEADER) { f->why = "ps_nal_invalid_header"; return -1; }
    if (rc == PS_ERR_EPB)    { f->why = "ps_nal_invalid_epb"; return -1; }
    if (rc < 0)              { f->why = "ps_sps_parse_failed"; return -1; }
    if (f->sps.have) {
        if (len == f->sps.n && memcmp(nal, f->sps.nal, len) == 0)
            return 0;                       /* exact duplicate: harmless */
        f->why = (id == f->sps.id) ? "ps_conflicting_sps"
                                   : "ps_multiple_sps_unsupported";
        return -1;
    }
    memcpy(f->sps.nal, nal, len);
    f->sps.n = len; f->sps.id = id; f->sps.have = 1;
    return 0;
}

static int ps_take_pps(struct ps_found *f, const uint8_t *nal, size_t len)
{
    unsigned pi = 0, si = 0;
    int rc = ps_pps_ids(nal, len, &pi, &si);
    if (rc == PS_ERR_HEADER) { f->why = "ps_nal_invalid_header"; return -1; }
    if (rc == PS_ERR_EPB)    { f->why = "ps_nal_invalid_epb"; return -1; }
    if (rc < 0)              { f->why = "ps_pps_parse_failed"; return -1; }
    if (f->pps.have) {
        if (len == f->pps.n && memcmp(nal, f->pps.nal, len) == 0)
            return 0;                       /* exact duplicate: harmless */
        f->why = (pi == f->pps.id) ? "ps_conflicting_pps"
                                   : "ps_multiple_pps_unsupported";
        return -1;
    }
    /* No assumption that the first PPS has id 0: any id is accepted, and
     * only a second, different one is refused. */
    memcpy(f->pps.nal, nal, len);
    f->pps.n = len; f->pps.id = pi; f->pps_ref = si; f->pps.have = 1;
    return 0;
}

/* Streaming Annex-B walker.  It keeps a bounded amount of state:
 *   - a run of zero bytes whose ownership is not yet known (they may be NAL
 *     data or the first bytes of the next start code),
 *   - the bytes of the NAL currently being read, up to PS_CAND_MAX,
 *   - whether that NAL overflowed the cap (then only its header is known).
 * Everything else is consumed and dropped immediately. */
struct ps_scan {
    struct ps_found *f;
    int      in_nal;   /* a start code has been seen: a NAL is open */
    size_t   zeros;    /* consecutive zero bytes not assigned yet */
    size_t   nlen;     /* bytes in the open NAL, header included */
    uint8_t  nal[PS_CAND_MAX];
};

static void ps_scan_put(struct ps_scan *s, uint8_t b)
{
    if (s->nlen < PS_CAND_MAX) s->nal[s->nlen] = b;
    s->nlen++;
}

/* Append a run of zeros; bytes past the cap are counted, not stored. */
static void ps_scan_zeros(struct ps_scan *s, size_t z)
{
    size_t room = (s->nlen < PS_CAND_MAX) ? PS_CAND_MAX - s->nlen : 0;
    size_t take = z < room ? z : room;
    if (take) memset(s->nal + s->nlen, 0, take);
    s->nlen += z;
}

/* A NAL boundary was reached.  Only a complete NAL is looked at. */
static int ps_scan_nal_done(struct ps_scan *s)
{
    if (s->nlen == 0) return 0;          /* empty NAL: skip, keep scanning */
    /* forbidden_zero_bit is "shall be zero" for every NAL unit type, so a
     * set bit is malformed syntax wherever it appears, not only on the two
     * types this reader is looking for. */
    if (s->nal[0] & 0x80) { s->f->why = "ps_nal_invalid_header"; return -1; }
    unsigned type = s->nal[0] & 0x1f;
    if (s->nlen > PS_CAND_MAX) {
        /* Too long to keep, so it cannot be judged as a whole.  If it is
         * shaped like a parameter set, refuse rather than validate a prefix. */
        if (type == 7) { s->f->why = "ps_sps_parse_failed"; return -1; }
        if (type == 8) { s->f->why = "ps_pps_parse_failed"; return -1; }
        return 0;
    }
    if (type == 7) return ps_take_sps(s->f, s->nal, s->nlen);
    if (type == 8) return ps_take_pps(s->f, s->nal, s->nlen);
    return 0;
}

static int ps_scan_byte(struct ps_scan *s, uint8_t b)
{
    if (b == 0) { s->zeros++; return 0; }

    if (b == 1 && s->zeros >= 2) {
        /* Start code.  Its prefix accounts for at most three zeros
         * (00 00 00 01); a longer zero run leaves trailing_zero_8bits on the
         * NAL side.  This is the same split the previous window scanner
         * used, so byte comparisons across chunks remain consistent. */
        if (s->in_nal) {
            ps_scan_zeros(s, s->zeros > 3 ? s->zeros - 3 : 0);
            int rc = ps_scan_nal_done(s);
            if (rc < 0) return rc;
        }
        s->zeros = 0;
        s->in_nal = 1;
        s->nlen = 0;                     /* the NAL starts after the prefix */
        return 0;
    }

    if (!s->in_nal) { s->zeros = 0; return 0; }  /* junk before first start code */

    if (s->zeros) { ps_scan_zeros(s, s->zeros); s->zeros = 0; }
    ps_scan_put(s, b);
    return 0;
}

static int ps_scan_feed(struct ps_scan *s, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int rc = ps_scan_byte(s, p[i]);
        if (rc < 0) return rc;
    }
    return 0;
}

/* EOF is a real NAL terminator: there is no start code the pending zeros
 * could belong to, so they are NAL data and the open NAL is complete. */
static int ps_scan_finish(struct ps_scan *s)
{
    if (!s->in_nal) return 0;
    ps_scan_zeros(s, s->zeros);
    s->zeros = 0;
    s->in_nal = 0;
    return ps_scan_nal_done(s);
}

/* The scan stopped at the read guard, which is NOT EOF.  The open NAL has no
 * known end, so it is dropped rather than validated on a prefix. */
static void ps_scan_abandon(struct ps_scan *s)
{
    s->in_nal = 0;
    s->zeros = 0;
    s->nlen = 0;
}

/* Returns 0 and fills out/out_len on success; on failure *why names the reason
 * and nothing is written to out. */
static int ps_load_file(const char *path, uint8_t *out, size_t cap,
                        size_t *out_len, const char **why)
{
    *out_len = 0;
    *why = "ps_file_open_failed";
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    uint8_t *chunk = malloc(PS_CHUNK);
    if (!chunk) { fclose(f); *why = "ps_file_read_failed"; return -1; }

    struct ps_found found;
    struct ps_scan scan;
    memset(&found, 0, sizeof found);
    memset(&scan, 0, sizeof scan);
    scan.f = &found;

    unsigned long long total = 0;
    int read_failed = 0, cut = 0;
    for (;;) {
        size_t got = fread(chunk, 1, PS_CHUNK, f);
        if (got) {
            total += got;
            /* Short reads are normal for stdio; only EOF/error end the loop.
             * A conflict short-circuits the scan with found.why set. */
            if (ps_scan_feed(&scan, chunk, got) < 0) break;
        }
        if (got < PS_CHUNK) {
            if (ferror(f) || (got == 0 && !feof(f))) {
                read_failed = 1;
                break;
            }
            if (feof(f)) break;
            continue;
        }
        if (total >= PS_READ_LIMIT) {
            /* Defensive guard.  If the file ends exactly here, take the EOF
             * path; otherwise stop and let the presence checks report it. */
            int c = fgetc(f);
            if (c == EOF) {
                if (ferror(f)) read_failed = 1;
                break;
            }
            cut = 1;
            break;
        }
    }
    free(chunk);
    fclose(f);

    if (read_failed) { *why = "ps_file_read_failed"; return -1; }
    if (found.why)   { *why = found.why; return -1; }
    if (cut) ps_scan_abandon(&scan);
    else if (ps_scan_finish(&scan) < 0) { *why = found.why; return -1; }
    if (total == 0) { *why = "ps_empty"; return -1; }

    /* Missing means "not in the whole file".  The only way to stop before the
     * file ends is the read guard, and then a NAL on the cut cannot be
     * trusted; ps_nal_truncated says exactly that. */
    if (!found.sps.have) {
        *why = cut ? "ps_nal_truncated" : "ps_missing_sps";
        return -1;
    }
    if (!found.pps.have) {
        *why = cut ? "ps_nal_truncated" : "ps_missing_pps";
        return -1;
    }
    if (found.pps_ref != found.sps.id) { *why = "ps_sps_id_mismatch"; return -1; }

    /* Assemble: 4-byte start code + NAL, twice. */
    size_t need = (4 + found.sps.n) + (4 + found.pps.n);
    if (need > cap) { *why = "ps_output_too_small"; return -1; }

    memcpy(out, "\x00\x00\x00\x01", 4);
    memcpy(out + 4, found.sps.nal, found.sps.n);
    memcpy(out + 4 + found.sps.n, "\x00\x00\x00\x01", 4);
    memcpy(out + 8 + found.sps.n, found.pps.nal, found.pps.n);
    *out_len = need;
    return 0;
}

/* ---------------- HEVC parameter-set file validation -------------------- */
/* Same contract as ps_load_file, for HEVC: the whole file is scanned as a
 * stream and exactly one VPS (32), SPS (33) and PPS (34) are taken from it.
 * These are NOT synthesised - HEVC has no synthesiser in this driver, and
 * VA-API cannot supply the fields one would need - they are the encoder's
 * own bytes passed through.  A second definition that differs from the
 * first is a conflict, not a replacement.
 *
 * Checked: the two-byte NAL header (forbidden_zero_bit, type, layer 0,
 * TemporalId 0) and emulation prevention across the RBSP.  The parameter-set
 * syntax is not parsed: this path forwards bytes, it does not rebuild them. */
struct ps_hevc_def {
    int      have;
    uint8_t  nal[PS_CAND_MAX];
    size_t   n;
};

struct ps_hevc_found {
    struct ps_hevc_def vps, sps, pps;
    const char *why;
};

static int ps_hevc_check(const uint8_t *nal, size_t len, unsigned type,
                         const char **why)
{
    if (len < 2) { *why = "ps_nal_invalid_header"; return -1; }
    if (nal[0] & 0x80) { *why = "ps_nal_invalid_header"; return -1; }
    if (((nal[0] >> 1) & 0x3f) != type) {
        *why = "ps_nal_invalid_header";
        return -1;
    }
    /* nuh_temporal_id_plus1 must not be 0, and a parameter set has
     * TemporalId 0, so it must be 1.  Only base-layer parameter sets
     * (nuh_layer_id == 0) are accepted. */
    if ((nal[1] & 7) != 1) { *why = "ps_nal_invalid_header"; return -1; }
    if ((((unsigned)(nal[0] & 1) << 5) | (nal[1] >> 3)) != 0) {
        *why = "ps_nal_invalid_header";
        return -1;
    }
    uint8_t rbsp[PS_CAND_MAX];
    size_t rn = 0;
    int rc = ps_unepb(nal + 2, len - 2, rbsp, sizeof rbsp, &rn);
    if (rc == PS_ERR_EPB) { *why = "ps_nal_invalid_epb"; return -1; }
    if (rc != 1) { *why = "ps_hevc_ps_too_large"; return -1; }
    return 0;
}

static int ps_hevc_take(struct ps_hevc_def *d, const uint8_t *nal, size_t len,
                        const char *conflict, const char **why)
{
    if (d->have) {
        if (len == d->n && memcmp(nal, d->nal, len) == 0)
            return 0;                       /* exact duplicate: harmless */
        *why = conflict;
        return -1;
    }
    memcpy(d->nal, nal, len);
    d->n = len;
    d->have = 1;
    return 0;
}

struct ps_hevc_scan {
    struct ps_hevc_found *f;
    int    in_nal;
    size_t zeros;
    size_t nlen;
    uint8_t nal[PS_CAND_MAX];
};

static void ps_hevc_put(struct ps_hevc_scan *s, uint8_t b)
{
    if (s->nlen < PS_CAND_MAX) s->nal[s->nlen] = b;
    s->nlen++;
}

static void ps_hevc_zeros(struct ps_hevc_scan *s, size_t z)
{
    size_t room = (s->nlen < PS_CAND_MAX) ? PS_CAND_MAX - s->nlen : 0;
    size_t take = z < room ? z : room;
    if (take) memset(s->nal + s->nlen, 0, take);
    s->nlen += z;
}

static int ps_hevc_nal_done(struct ps_hevc_scan *s)
{
    if (s->nlen == 0) return 0;
    if (s->nal[0] & 0x80) { s->f->why = "ps_nal_invalid_header"; return -1; }
    unsigned type = (s->nal[0] >> 1) & 0x3f;
    if (s->nlen > PS_CAND_MAX) {
        if (type == 32 || type == 33 || type == 34) {
            s->f->why = "ps_hevc_ps_too_large";
            return -1;
        }
        return 0;
    }
    if (type == 32 || type == 33 || type == 34) {
        if (ps_hevc_check(s->nal, s->nlen, type, &s->f->why) < 0) return -1;
        struct ps_hevc_def *d;
        const char *conflict;
        if (type == 32) { d = &s->f->vps; conflict = "ps_conflicting_vps"; }
        else if (type == 33) { d = &s->f->sps; conflict = "ps_conflicting_sps"; }
        else { d = &s->f->pps; conflict = "ps_conflicting_pps"; }
        if (ps_hevc_take(d, s->nal, s->nlen, conflict, &s->f->why) < 0)
            return -1;
    }
    return 0;
}

static int ps_hevc_scan_byte(struct ps_hevc_scan *s, uint8_t b)
{
    if (b == 0) { s->zeros++; return 0; }
    if (b == 1 && s->zeros >= 2) {
        if (s->in_nal) {
            ps_hevc_zeros(s, s->zeros > 3 ? s->zeros - 3 : 0);
            int rc = ps_hevc_nal_done(s);
            if (rc < 0) return rc;
        }
        s->zeros = 0;
        s->in_nal = 1;
        s->nlen = 0;
        return 0;
    }
    if (!s->in_nal) { s->zeros = 0; return 0; }
    if (s->zeros) { ps_hevc_zeros(s, s->zeros); s->zeros = 0; }
    ps_hevc_put(s, b);
    return 0;
}

static int ps_hevc_feed(struct ps_hevc_scan *s, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int rc = ps_hevc_scan_byte(s, p[i]);
        if (rc < 0) return rc;
    }
    return 0;
}

static int ps_hevc_finish(struct ps_hevc_scan *s)
{
    if (!s->in_nal) return 0;
    ps_hevc_zeros(s, s->zeros);
    s->zeros = 0;
    s->in_nal = 0;
    return ps_hevc_nal_done(s);
}

/* Returns 0 and fills out/out_len on success; on failure *why names the
 * reason and nothing is written to out. */
static int ps_load_hevc_file(const char *path, uint8_t *out, size_t cap,
                             size_t *out_len, const char **why)
{
    *out_len = 0;
    *why = "ps_file_open_failed";
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    uint8_t *chunk = malloc(PS_CHUNK);
    if (!chunk) { fclose(f); *why = "ps_file_read_failed"; return -1; }

    struct ps_hevc_found found;
    struct ps_hevc_scan scan;
    memset(&found, 0, sizeof found);
    memset(&scan, 0, sizeof scan);
    scan.f = &found;

    unsigned long long total = 0;
    int read_failed = 0, cut = 0;
    for (;;) {
        size_t got = fread(chunk, 1, PS_CHUNK, f);
        if (got) {
            total += got;
            if (ps_hevc_feed(&scan, chunk, got) < 0) break;
        }
        if (got < PS_CHUNK) {
            if (ferror(f) || (got == 0 && !feof(f))) {
                read_failed = 1;
                break;
            }
            if (feof(f)) break;
            continue;
        }
        if (total >= PS_READ_LIMIT) {
            int c = fgetc(f);
            if (c == EOF) {
                if (ferror(f)) read_failed = 1;
                break;
            }
            cut = 1;
            break;
        }
    }
    free(chunk);
    fclose(f);

    if (read_failed) { *why = "ps_file_read_failed"; return -1; }
    if (found.why)   { *why = found.why; return -1; }
    if (cut) { scan.in_nal = 0; scan.zeros = 0; scan.nlen = 0; }
    else if (ps_hevc_finish(&scan) < 0) { *why = found.why; return -1; }
    if (total == 0) { *why = "ps_empty"; return -1; }

    if (!found.vps.have) {
        *why = cut ? "ps_nal_truncated" : "ps_missing_vps";
        return -1;
    }
    if (!found.sps.have) {
        *why = cut ? "ps_nal_truncated" : "ps_missing_sps";
        return -1;
    }
    if (!found.pps.have) {
        *why = cut ? "ps_nal_truncated" : "ps_missing_pps";
        return -1;
    }

    size_t need = 12 + found.vps.n + found.sps.n + found.pps.n;
    if (need > cap) { *why = "ps_output_too_small"; return -1; }

    uint8_t *p = out;
    memcpy(p, "\x00\x00\x00\x01", 4); p += 4;
    memcpy(p, found.vps.nal, found.vps.n); p += found.vps.n;
    memcpy(p, "\x00\x00\x00\x01", 4); p += 4;
    memcpy(p, found.sps.nal, found.sps.n); p += found.sps.n;
    memcpy(p, "\x00\x00\x00\x01", 4); p += 4;
    memcpy(p, found.pps.nal, found.pps.n); p += found.pps.n;
    *out_len = need;
    return 0;
}

/* ---------------------------------------------------------------- AV1 ----
 *
 * ffmpeg's VA-API AV1 decoder submits ONE VA picture per CODED frame
 * (including hidden frames) but no sequence header and no frame header, and
 * it makes NO VA call at all for show_existing frames: it outputs a reference
 * frame it decoded earlier.  This driver therefore does not try to rebuild
 * the bitstream from the VA buffers.  TVA_VA_PS_FILE names the IVF being
 * decoded; the parser (tva_av1_stream.c) gives the stream's own temporal
 * units and, for each one, the coded frame it DISPLAYS.  Every TU is submitted
 * whole - the approach the smoke tool proved at 30/30 and 60/60 - when the
 * last coded frame of that TU has been submitted by ffmpeg, and MediaCodec's
 * output is routed by seq to the VA surface of the displayed coded frame.
 * That covers hidden frames displayed through show_existing, which ffmpeg
 * will sync later.
 */
static VAStatus av1_picture_failed(struct tva_va_driver *d,
                                   struct tva_va_context *c)
{
    struct tva_va_surface *s = surf_get(d, c->target);
    if (s) s->status = VASurfaceSkipped;
    c->failed = 1;
    c->have_target = 0;
    return VA_STATUS_ERROR_OPERATION_FAILED;
}

static VAStatus av1_decode_picture(struct tva_va_driver *d,
                                   struct tva_va_context *c)
{
    struct tva_av1_stream *st;
    unsigned i;

    if (!c->av1_stream_tried) {
        const char *psf = getenv("TVA_VA_PS_FILE");
        c->av1_stream_tried = 1;
        if (!psf || !psf[0]) {
            c->av1_stream_why = "TVA_VA_PS_FILE is not set";
            DBG("AV1_PS_FILE_MISSING: ffmpeg's AV1 path carries no sequence "
                "header; set TVA_VA_PS_FILE to the IVF being decoded");
        } else {
            const char *why = NULL;
            if (tva_av1_stream_load(psf, &c->av1_stream, &why) < 0) {
                c->av1_stream_why = why ? why : "stream_load_failed";
                DBG("AV1_PS_FILE_REFUSED: reason=%s path=%s",
                    c->av1_stream_why, psf);
            } else {
                st = c->av1_stream;
                c->av1_surface =
                    calloc(st->n_coded, sizeof(*c->av1_surface));
                if (!c->av1_surface) {
                    c->av1_stream_why = "alloc_failed";
                    DBG("AV1_STREAM_ALLOC_FAILED: %u coded frames",
                        st->n_coded);
                    tva_av1_stream_free(st);
                    c->av1_stream = NULL;
                } else {
                    DBG("AV1 stream %s: %ux%u profile=%u, %u temporal units, "
                        "%u coded frames", psf, st->width, st->height,
                        st->profile, st->n_tu, st->n_coded);
                }
            }
        }
    }

    st = c->av1_stream;
    if (!st) {
        DBG("AV1_PS_FILE_UNAVAILABLE: %s",
            c->av1_stream_why ? c->av1_stream_why : "no stream");
        return av1_picture_failed(d, c);
    }

    i = c->av1_next_coded;
    if (i >= st->n_coded) {
        DBG("AV1_PICTURE_EXTRA: ffmpeg submitted picture %u but the stream "
            "has only %u coded frames", i, st->n_coded);
        return av1_picture_failed(d, c);
    }

    /* The IVF and the stream ffmpeg is decoding must be the same stream.
     * Compare what ffmpeg's VA picture says about this coded frame with the
     * stream's own frame header; a mismatch would put frames on the wrong
     * surfaces, which is worse than failing. */
    if (c->av1_pic_this) {
        const VADecPictureParameterBufferAV1 *p = &c->av1_pic;
        const struct tva_av1_coded *cf = &st->coded[i];
        int type_ok =
            (unsigned)p->pic_info_fields.bits.frame_type ==
            (unsigned)cf->frame_type;
        if (p->pic_info_fields.bits.frame_type == 3 || cf->frame_type == 3)
            type_ok = 1;      /* VA-API / ffmpeg may map SWITCH to INTER */
        if (!type_ok ||
            (unsigned)p->pic_info_fields.bits.show_frame !=
                (unsigned)cf->show_frame ||
            (unsigned)p->order_hint != (unsigned)cf->order_hint ||
            (unsigned)p->frame_width_minus1 + 1 != st->width ||
            (unsigned)p->frame_height_minus1 + 1 != st->height) {
            DBG("AV1_STREAM_MISMATCH: picture %u VA[type=%u show=%u "
                "order_hint=%u %ux%u] stream[type=%u show=%u order_hint=%u "
                "%ux%u] (TVA_VA_PS_FILE is not this stream?)",
                i, (unsigned)p->pic_info_fields.bits.frame_type,
                (unsigned)p->pic_info_fields.bits.show_frame,
                (unsigned)p->order_hint,
                (unsigned)p->frame_width_minus1 + 1,
                (unsigned)p->frame_height_minus1 + 1,
                (unsigned)cf->frame_type, (unsigned)cf->show_frame,
                (unsigned)cf->order_hint, st->width, st->height);
            return av1_picture_failed(d, c);
        }
    }
    c->av1_surface[i] = c->target;

    /* Submit the TU once its last coded frame is in hand, then every
     * following show_existing-only TU: ffmpeg makes no VA call for those, so
     * this is the only place they can enter MediaCodec's queue.  Stop at the
     * next TU that contains coded frames - ffmpeg has not submitted those
     * pictures yet, so the surface its display needs may not exist. */
    {
        unsigned t = st->coded[i].tu;
        if (st->tu[t].last_coded == (int)i) {
            if (t != c->av1_next_tu) {
                DBG("AV1_TU_ORDER: expected TU %u, coded frame %u belongs "
                    "to TU %u", c->av1_next_tu, i, t);
                return av1_picture_failed(d, c);
            }
            while (c->av1_next_tu < st->n_tu) {
                const struct tva_av1_tu *cur = &st->tu[c->av1_next_tu];
                int disp = cur->display_frame;
                if (c->av1_next_tu != t && cur->first_coded >= 0)
                    break;        /* needs pictures not submitted yet */
                if (disp < 0 || (unsigned)disp >= st->n_coded ||
                    c->av1_surface[disp] == 0) {
                    DBG("AV1_SURFACE_NOT_READY: TU %u displays coded frame "
                        "%d", c->av1_next_tu, disp);
                    return av1_picture_failed(d, c);
                }
                if (submit_unit(d, cur->data, cur->len,
                                c->av1_surface[disp], 0) < 0) {
                    DBG("AV1_SUBMIT_FAILED: TU %u (%zu bytes)",
                        c->av1_next_tu, cur->len);
                    return av1_picture_failed(d, c);
                }
                DBG("AV1 TU %u -> coded %d surface %u (%zu bytes; coded "
                    "%d..%d)", c->av1_next_tu, disp,
                    c->av1_surface[disp], cur->len,
                    cur->first_coded, cur->last_coded);
                c->av1_next_tu++;
            }
        }
    }

    c->av1_next_coded = i + 1;
    /* MediaCodec holds its tail until it is told the stream ended, and
     * ffmpeg's VA-API path never sends the empty picture this driver treats
     * as a flush.  Send EOS ourselves once the last coded picture has been
     * accounted for (every TU is queued by then). */
    if (c->av1_next_coded == st->n_coded && !c->eos_sent) {
        if (dec_send_eos(d, c) < 0) {
            DBG("AV1_EOS_FAILED");
            return av1_picture_failed(d, c);
        }
        c->eos_sent = 1;
        DBG("AV1: sent EOS after the last coded frame");
    }
    c->n_submitted++;
    c->failed = 0;
    c->have_target = 0;
    return VA_STATUS_SUCCESS;
}


/* ---------------- H.264 slice / in-band PS helpers (Phase 1) ---------------- */
size_t tva_h264_build_sps_pps_ex(const VAPictureParameterBufferH264 *pic,
                                 int num_ref_l0_default_minus1,
                                 int num_ref_l1_default_minus1,
                                 unsigned int pps_id,
                                 VAProfile profile, uint8_t *out, size_t cap);

/* Fail a picture immediately and mark its target surface VASurfaceSkipped so
 * vaSyncSurface/vaSyncSurface2 return without polling for a frame that will
 * never come. */
static VAStatus pic_fail(struct tva_va_driver *d, struct tva_va_context *c)
{
    struct tva_va_surface *s = surf_get(d, c->target);
    if (s) s->status = VASurfaceSkipped;
    c->failed = 1;
    c->have_target = 0;
    return VA_STATUS_ERROR_OPERATION_FAILED;
}

/* Locate the first slice NAL (types 1..5) in the picture's slice-data bytes,
 * handling both Annex-B framing and bare NALs (ffmpeg passes a bare NAL whose
 * header is at slice_data_offset).  Bounded by slice_data_size when that is
 * known so multi-slice data never bleeds into the next NAL. */
static int h264_find_slice_nal(const uint8_t *b, size_t n,
                               const VASliceParameterBufferH264 *sp,
                               int have_slice,
                               const uint8_t **nal_out, size_t *len_out)
{
    if (!b || !n) return 0;
    size_t pos = find_start_code(b, n, 0);
    if (pos != (size_t)-1) {
        while (pos != (size_t)-1) {
            size_t next = find_start_code(b, n, pos + 3);
            size_t end = (next == (size_t)-1) ? n : next;
            size_t sc = (b[pos + 2] == 1) ? 3 : 4;
            if (pos + sc < end) {
                unsigned t = b[pos + sc] & 0x1f;
                if (t >= 1 && t <= 5) {
                    *nal_out = b + pos;
                    *len_out = end - pos;
                    return 1;
                }
            }
            pos = next;
        }
        return 0;
    }
    size_t off = 0;
    if (have_slice && sp->slice_data_offset < n) {
        unsigned t = b[sp->slice_data_offset] & 0x1f;
        if (t >= 1 && t <= 5) off = sp->slice_data_offset;
    }
    unsigned t = b[off] & 0x1f;
    if (t < 1 || t > 5) return 0;
    size_t len = n - off;
    if (have_slice && sp->slice_data_size > 0 && sp->slice_data_size < len)
        len = sp->slice_data_size;
    *nal_out = b + off;
    *len_out = len;
    return 1;
}

static void h264_scan_inband_ps(const uint8_t *b, size_t n,
                                int *has_sps, int *has_pps)
{
    *has_sps = *has_pps = 0;
    if (!b || !n) return;
    size_t pos = find_start_code(b, n, 0);
    if (pos == (size_t)-1) {
        unsigned t = b[0] & 0x1f;
        if (t == 7) *has_sps = 1;
        if (t == 8) *has_pps = 1;
        return;
    }
    while (pos != (size_t)-1) {
        size_t next = find_start_code(b, n, pos + 3);
        size_t end = (next == (size_t)-1) ? n : next;
        size_t sc = (b[pos + 2] == 1) ? 3 : 4;
        if (pos + sc < end) {
            unsigned t = b[pos + sc] & 0x1f;
            if (t == 7) *has_sps = 1;
            if (t == 8) *has_pps = 1;
        }
        pos = next;
    }
}

static void hevc_scan_inband_ps(const uint8_t *b, size_t n, int *vps, int *sps,
                                int *pps)
{
    *vps = *sps = *pps = 0;
    if (!b || !n) return;
    size_t pos = find_start_code(b, n, 0);
    if (pos == (size_t)-1) {
        unsigned t = (b[0] >> 1) & 0x3f;
        if (t == 32) *vps = 1;
        if (t == 33) *sps = 1;
        if (t == 34) *pps = 1;
        return;
    }
    while (pos != (size_t)-1) {
        size_t next = find_start_code(b, n, pos + 3);
        size_t end = (next == (size_t)-1) ? n : next;
        size_t sc = (b[pos + 2] == 1) ? 3 : 4;
        if (pos + sc < end) {
            unsigned t = (b[pos + sc] >> 1) & 0x3f;
            if (t == 32) *vps = 1;
            if (t == 33) *sps = 1;
            if (t == 34) *pps = 1;
        }
        pos = next;
    }
}

/* ----------------------------- VPP (local NV12) ------------------------------ */
static uint8_t vpp_clip_u8(int v)
{
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* Scale a source NV12 rectangle into a destination NV12 rectangle.  Bilinear
 * unless `nearest` is set.  Plane pointers and strides are explicit so cropped
 * source regions never mislocate the UV plane. */
static void nv12_scale_rect(const uint8_t *sy, const uint8_t *suv, int sstride,
                            int sx, int sy0, int sw, int sh,
                            uint8_t *dy, uint8_t *duv, int dstride,
                            int dx, int dy0, int dw, int dh, int nearest)
{
    if (sw == dw && sh == dh) {
        for (int y = 0; y < dh; y++)
            memcpy(dy + (size_t)(dy0 + y) * (size_t)dstride + (size_t)dx,
                   sy + (size_t)(sy0 + y) * (size_t)sstride + (size_t)sx,
                   (size_t)dw);
    } else {
        for (int y = 0; y < dh; y++) {
            double fy = (double)(y + 0.5) * (double)sh / (double)dh;
            if (!nearest) fy -= 0.5;
            if (fy < 0.0) fy = 0.0;
            if (fy > (double)(sh - 1)) fy = (double)(sh - 1);
            int iy0 = (int)fy;
            int iy1 = (iy0 + 1 < sh) ? iy0 + 1 : iy0;
            double wy = fy - (double)iy0;
            if (nearest) { iy1 = iy0; wy = 0.0; }
            const uint8_t *r0 = sy + (size_t)(sy0 + iy0) * (size_t)sstride + (size_t)sx;
            const uint8_t *r1 = sy + (size_t)(sy0 + iy1) * (size_t)sstride + (size_t)sx;
            uint8_t *orow = dy + (size_t)(dy0 + y) * (size_t)dstride + (size_t)dx;
            for (int x = 0; x < dw; x++) {
                double fx = (double)(x + 0.5) * (double)sw / (double)dw;
                if (!nearest) fx -= 0.5;
                if (fx < 0.0) fx = 0.0;
                if (fx > (double)(sw - 1)) fx = (double)(sw - 1);
                int ix0 = (int)fx;
                int ix1 = (ix0 + 1 < sw) ? ix0 + 1 : ix0;
                double wx = nearest ? 0.0 : (fx - (double)ix0);
                double top = r0[ix0] + wx * ((double)r0[ix1] - (double)r0[ix0]);
                double bot = r1[ix0] + wx * ((double)r1[ix1] - (double)r1[ix0]);
                double v = top + wy * (bot - top);
                orow[x] = vpp_clip_u8((int)(v + 0.5));
            }
        }
    }

    /* Chroma: 4:2:0 UV pairs. */
    int scx = sx / 2, scy = sy0 / 2, scw = (sw + 1) / 2, sch = (sh + 1) / 2;
    int dcx = dx / 2, dcy = dy0 / 2, dcw = (dw + 1) / 2, dch = (dh + 1) / 2;
    if (scw == dcw && sch == dch) {
        for (int y = 0; y < dch; y++)
            memcpy(duv + (size_t)(dcy + y) * (size_t)dstride + (size_t)(2 * dcx),
                   suv + (size_t)(scy + y) * (size_t)sstride + (size_t)(2 * scx),
                   (size_t)(2 * dcw));
        return;
    }
    for (int y = 0; y < dch; y++) {
        double fy = (double)(y + 0.5) * (double)sch / (double)dch;
        if (!nearest) fy -= 0.5;
        if (fy < 0.0) fy = 0.0;
        if (fy > (double)(sch - 1)) fy = (double)(sch - 1);
        int iy0 = (int)fy;
        int iy1 = (iy0 + 1 < sch) ? iy0 + 1 : iy0;
        double wy = nearest ? 0.0 : (fy - (double)iy0);
        if (nearest) iy1 = iy0;
        const uint8_t *r0 = suv + (size_t)(scy + iy0) * (size_t)sstride + (size_t)(2 * scx);
        const uint8_t *r1 = suv + (size_t)(scy + iy1) * (size_t)sstride + (size_t)(2 * scx);
        uint8_t *orow = duv + (size_t)(dcy + y) * (size_t)dstride + (size_t)(2 * dcx);
        for (int x = 0; x < dcw; x++) {
            double fx = (double)(x + 0.5) * (double)scw / (double)dcw;
            if (!nearest) fx -= 0.5;
            if (fx < 0.0) fx = 0.0;
            if (fx > (double)(scw - 1)) fx = (double)(scw - 1);
            int ix0 = (int)fx;
            int ix1 = (ix0 + 1 < scw) ? ix0 + 1 : ix0;
            double wx = nearest ? 0.0 : (fx - (double)ix0);
            for (int p = 0; p < 2; p++) {
                double top = r0[2 * ix0 + p] + wx * ((double)r0[2 * ix1 + p] - (double)r0[2 * ix0 + p]);
                double bot = r1[2 * ix0 + p] + wx * ((double)r1[2 * ix1 + p] - (double)r1[2 * ix0 + p]);
                orow[2 * x + p] = vpp_clip_u8((int)(top + wy * (bot - top) + 0.5));
            }
        }
    }
}

static void vpp_fill_nv12(uint8_t *y_p, uint8_t *uv_p, int stride, int w, int h,
                          uint32_t argb)
{
    int r = (int)((argb >> 16) & 0xff);
    int g = (int)((argb >> 8) & 0xff);
    int b = (int)(argb & 0xff);
    uint8_t yv = vpp_clip_u8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
    uint8_t u = vpp_clip_u8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
    uint8_t v = vpp_clip_u8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
    for (int yy = 0; yy < h; yy++)
        memset(y_p + (size_t)yy * (size_t)stride, yv, (size_t)w);
    for (int yy = 0; yy < (h + 1) / 2; yy++) {
        uint8_t *row = uv_p + (size_t)yy * (size_t)stride;
        for (int xx = 0; xx < (w + 1) / 2; xx++) {
            row[2 * xx] = u;
            row[2 * xx + 1] = v;
        }
    }
}

static VAStatus vpp_fail(struct tva_va_context *c, VAStatus st)
{
    c->failed = 1;
    c->have_target = 0;
    c->vpp_have_pipe = 0;
    return st;
}

static VAStatus tva_SyncSurface(VADriverContextP ctx, VASurfaceID sid);

static VAStatus vpp_end_picture(VADriverContextP ctx, struct tva_va_driver *d,
                                struct tva_va_context *c)
{
    struct tva_va_surface *dst = surf_get(d, c->target);
    if (!dst || !dst->mem)
        return vpp_fail(c, VA_STATUS_ERROR_INVALID_SURFACE);
    if (!c->vpp_have_pipe) {
        dst->status = VASurfaceReady;
        c->have_target = 0;
        return VA_STATUS_SUCCESS;
    }

    struct tva_va_surface *src = surf_get(d, c->vpp_src_surface);
    if (!src || !src->mem)
        return vpp_fail(c, VA_STATUS_ERROR_INVALID_SURFACE);

    /* Decode -> VPP without vaSyncSurface in between (e.g. ffmpeg with
     * -hwaccel_output_format vaapi): decoder->consumer synchronisation is
     * the driver's job.  Decode surfaces receive pixels in drain_once()
     * during SyncSurface, so sync the source surface before reading it. */
    if (src->status != VASurfaceReady) {
        if (tva_SyncSurface(ctx, c->vpp_src_surface) != VA_STATUS_SUCCESS ||
            src->status != VASurfaceReady) {
            DBG("VPP source surface %u sync failed (status=%d)",
                c->vpp_src_surface, (int)src->status);
            return vpp_fail(c, VA_STATUS_ERROR_OPERATION_FAILED);
        }
    }

    int sx = 0, sy = 0, sw = src->width, sh = src->height;
    if (c->vpp_has_src_rect) {
        sx = c->vpp_src_rect.x;
        sy = c->vpp_src_rect.y;
        sw = c->vpp_src_rect.width;
        sh = c->vpp_src_rect.height;
    }
    if (sx < 0 || sy < 0 || sw <= 0 || sh <= 0 ||
        sx + sw > src->width || sy + sh > src->height) {
        DBG("VPP invalid surface_region %d,%d %dx%d (src %dx%d)",
            sx, sy, sw, sh, src->width, src->height);
        return vpp_fail(c, VA_STATUS_ERROR_INVALID_PARAMETER);
    }

    int dx = 0, dy = 0, dw = dst->width, dh = dst->height;
    if (c->vpp_has_dst_rect) {
        dx = c->vpp_dst_rect.x;
        dy = c->vpp_dst_rect.y;
        dw = c->vpp_dst_rect.width;
        dh = c->vpp_dst_rect.height;
    }
    if (dx < 0 || dy < 0 || dw <= 0 || dh <= 0 ||
        dx + dw > dst->width || dy + dh > dst->height) {
        DBG("VPP invalid output_region %d,%d %dx%d (dst %dx%d)",
            dx, dy, dw, dh, dst->width, dst->height);
        return vpp_fail(c, VA_STATUS_ERROR_INVALID_PARAMETER);
    }

    int nearest =
        ((c->vpp_filter_flags & VA_FILTER_INTERPOLATION_MASK) ==
         VA_FILTER_INTERPOLATION_NEAREST_NEIGHBOR);

    /* In-place VPP (same source and target surface): copy source out first. */
    uint8_t *src_copy = NULL;
    const uint8_t *sy_base = src->mem;
    if (src == dst) {
        src_copy = malloc(src->bytes);
        if (!src_copy)
            return vpp_fail(c, VA_STATUS_ERROR_ALLOCATION_FAILED);
        memcpy(src_copy, src->mem, src->bytes);
        sy_base = src_copy;
    }

    /* Fill background outside output_region when requested (non-zero alpha
     * and region does not cover the whole target surface). */
    if (((c->vpp_bg_color >> 24) & 0xffu) != 0 &&
        (dx != 0 || dy != 0 || dw != dst->width || dh != dst->height)) {
        vpp_fill_nv12(dst->mem, dst->mem + dst->uv_off,
                      dst->stride, dst->width, dst->height, c->vpp_bg_color);
    }

    nv12_scale_rect(sy_base, sy_base + src->uv_off,
                    src->stride, sx, sy, sw, sh,
                    dst->mem, dst->mem + dst->uv_off,
                    dst->stride, dx, dy, dw, dh, nearest);

    free(src_copy);
    dst->status = VASurfaceReady;
    c->have_target = 0;
    c->vpp_have_pipe = 0;
    c->n_submitted++;
    DBG("VPP: surface %u (%dx%d [%d,%d %dx%d]) -> surface %u (%dx%d [%d,%d %dx%d])",
        c->vpp_src_surface, src->width, src->height, sx, sy, sw, sh,
        c->target, dst->width, dst->height, dx, dy, dw, dh);
    return VA_STATUS_SUCCESS;
}


/* VPP capability queries (ctx->vtable_vpp, allocated by libva). */
static VAStatus tva_vpp_QueryVideoProcFilters(VADriverContextP ctx,
                                              VAContextID context,
                                              VAProcFilterType *filters,
                                              unsigned int *num_filters)
{
    (void)filters;
    struct tva_va_context *c = ctx_get(D(ctx), context);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!num_filters) return VA_STATUS_ERROR_INVALID_PARAMETER;
    /* Scaling, cropping and format-preserving NV12 output are native pipeline
     * operations here, not filter modules; we advertise zero filter modules
     * so applications never put an unsupported filter in the chain. */
    *num_filters = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_vpp_QueryVideoProcFilterCaps(VADriverContextP ctx,
                                                 VAContextID context,
                                                 VAProcFilterType type,
                                                 void *filter_caps,
                                                 unsigned int *num_filter_caps)
{
    (void)type; (void)filter_caps;
    struct tva_va_context *c = ctx_get(D(ctx), context);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!num_filter_caps) return VA_STATUS_ERROR_INVALID_PARAMETER;
    *num_filter_caps = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_vpp_QueryVideoProcPipelineCaps(VADriverContextP ctx,
                                                   VAContextID context,
                                                   VABufferID *filters,
                                                   unsigned int num_filters,
                                                   VAProcPipelineCaps *pc)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_context *c = ctx_get(d, context);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!pc) return VA_STATUS_ERROR_INVALID_PARAMETER;

    for (unsigned int i = 0; i < num_filters; i++) {
        struct tva_va_buffer *fb = buf_get(d, filters ? filters[i] : VA_INVALID_ID);
        if (!fb) return VA_STATUS_ERROR_INVALID_BUFFER;
        if (fb->type != VAProcFilterParameterBufferType ||
            fb->size < sizeof(VAProcFilterParameterBufferBase))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        VAProcFilterParameterBufferBase base;
        memcpy(&base, fb->data, sizeof(base));
        if (base.type != VAProcFilterNone)
            return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    }

    static const VAProcColorStandardType k_cs[] = {
        VAProcColorStandardBT601, VAProcColorStandardBT709,
    };
    static const uint32_t k_fmt[] = { VA_FOURCC_NV12 };

    pc->pipeline_flags = 0;     /* VA_PROC_PIPELINE_SUBPICTURES unsupported */
    pc->filter_flags = VA_SRC_BT601 | VA_SRC_BT709 |
                       VA_FILTER_SCALING_DEFAULT | VA_FILTER_SCALING_FAST |
                       VA_FILTER_SCALING_HQ |
                       VA_FILTER_INTERPOLATION_DEFAULT |
                       VA_FILTER_INTERPOLATION_NEAREST_NEIGHBOR |
                       VA_FILTER_INTERPOLATION_BILINEAR;
    pc->num_forward_references = 0;
    pc->num_backward_references = 0;
    pc->rotation_flags = 0;
    pc->blend_flags = 0;
    pc->mirror_flags = 0;
    pc->num_additional_outputs = 0;
    pc->min_input_width = pc->min_input_height = 16;
    pc->min_output_width = pc->min_output_height = 16;
    pc->max_input_width = pc->max_input_height = 4096;
    pc->max_output_width = pc->max_output_height = 4096;
    memset(pc->va_reserved, 0, sizeof(pc->va_reserved));

    /* Point the caps arrays at driver-owned static storage (lifetime: whole
     * program) instead of copying into caller pointers.  Callers such as
     * ffmpeg's vaapi_vpp.c pass an uninitialised stack VAProcPipelineCaps and
     * then read caps.input_color_standards / num_* after return: copying into
     * caller pointers dereferences stack garbage, while returning static
     * pointers works for both initialised and uninitialised callers. */
    pc->input_color_standards = (VAProcColorStandardType *)k_cs;
    pc->num_input_color_standards = sizeof(k_cs) / sizeof(k_cs[0]);
    pc->output_color_standards = (VAProcColorStandardType *)k_cs;
    pc->num_output_color_standards = sizeof(k_cs) / sizeof(k_cs[0]);
    pc->input_pixel_format = (uint32_t *)k_fmt;
    pc->num_input_pixel_formats = 1;
    pc->output_pixel_format = (uint32_t *)k_fmt;
    pc->num_output_pixel_formats = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus h264_recover_ps(struct tva_va_driver *d, struct tva_va_context *c,
                                int *merged_au_out)
{
    int merged_au = 0;
            uint8_t ps[512];
            size_t n = 0;
            int n_file = 0;
            const char *psf = getenv("TVA_VA_PS_FILE");
            if (psf && psf[0]) {
                const char *why = NULL;
                if (ps_load_file(psf, ps, sizeof(ps), &n, &why) < 0) {
                    DBG("PS_FILE_REFUSED: reason=%s path=%s", why, psf);
            return pic_fail(d, c);
                }
                n_file = 1;
                DBG("loaded parameter sets from %s (%zu bytes, validated)",
                    psf, n);
            }

            if (!n_file) {
                /* Rebuild PPS from VA parameters plus exact facts recovered
                 * from the slice header itself (Phase 1):
                 *   - pic_parameter_set_id comes from slice_header() instead
                 *     of being hard-coded to 0;
                 *   - when num_ref_idx_active_override_flag == 1, the slice's
                 *     own num_ref_idx_l0/l1_active_minus1 are the exact active
                 *     counts and the PPS default is not referenced by that
                 *     slice, so they are written without ambiguity;
                 *   - when override == 0, l0 == 0 stays ambiguous (ffmpeg
                 *     reports 0 both for "default 0" and "unknown"), so it
                 *     still refuses fail-closed per TERMUX-ACCEL.md red line. */
                tva_h264_sps_info_t sps_info;
                memset(&sps_info, 0, sizeof(sps_info));
                sps_info.log2_max_frame_num_minus4 =
                    c->pic.seq_fields.bits.log2_max_frame_num_minus4;
                sps_info.pic_order_cnt_type =
                    c->pic.seq_fields.bits.pic_order_cnt_type;
                sps_info.log2_max_pic_order_cnt_lsb_minus4 =
                    c->pic.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4;
                sps_info.frame_mbs_only_flag =
                    c->pic.seq_fields.bits.frame_mbs_only_flag;
                sps_info.delta_pic_order_always_zero_flag =
                    c->pic.seq_fields.bits.delta_pic_order_always_zero_flag;
                sps_info.redundant_pic_cnt_present_flag =
                    c->pic.pic_fields.bits.redundant_pic_cnt_present_flag;

                tva_h264_slice_hdr_t sh;
                memset(&sh, 0, sizeof(sh));
                int sh_ok = 0;
                const uint8_t *snal = NULL;
                size_t snlen = 0;
                if (h264_find_slice_nal(c->bs, c->bs_len, &c->slice,
                                        c->have_slice, &snal, &snlen))
                    sh_ok = tva_h264_slice_parse(snal, snlen, &sps_info,
                                                 &sh) == 0;

                if (c->slice_conflict) {
                    DBG("H264_PPS_REBUILD_REFUSED: reason=multi_slice_conflict "
                        "first_l0=%d first_l1=%d last_l0=%d last_l1=%d",
                        c->slice_ref_l0, c->slice_ref_l1,
                        (int)c->slice.num_ref_idx_l0_active_minus1,
                        (int)c->slice.num_ref_idx_l1_active_minus1);
            return pic_fail(d, c);
                }

                int l0 = c->have_slice ? (int)c->slice.num_ref_idx_l0_active_minus1 : -1;
                int l1 = c->have_slice ? (int)c->slice.num_ref_idx_l1_active_minus1 : -1;
                unsigned int pps_id = 0;
                const char *l0_src = c->have_slice ? "vaapi_slice" : "none";

                if (sh_ok) {
                    if (sh.pic_parameter_set_id <= 255)
                        pps_id = sh.pic_parameter_set_id;
                    if ((sh.is_p || sh.is_b) && sh.has_override &&
                        sh.l0_active_minus1 >= 0 && sh.l0_active_minus1 <= 31) {
                        l0 = sh.l0_active_minus1;
                        l0_src = "slice_override";
                        if (sh.is_b && sh.l1_active_minus1 >= 0 &&
                            sh.l1_active_minus1 <= 31)
                            l1 = sh.l1_active_minus1;
                    }
                }

                const char *ovr = getenv("TVA_VA_PS_L0");
                if (ovr && ovr[0]) {
                    char *end = NULL;
                    errno = 0;
                    long v = strtol(ovr, &end, 10);
                    if (errno || !end || *end != '\0' || v < 0 || v > 31) {
                        DBG("H264_PPS_REBUILD_REFUSED: reason=bad_override value=[%s]", ovr);
            return pic_fail(d, c);
                    }
                    l0 = (int)v;
                    l0_src = "env_override";
                }

                if (l0 < 0 || l0 > 31) {
                    DBG("H264_PPS_REBUILD_REFUSED: reason=no_slice_params");
            return pic_fail(d, c);
                }
                /* I slices carry no reference list at all: the VA slice
                 * parameters leave num_ref_idx_l0/l1_active_minus1 at 0 (and
                 * Chrome submits 0 there, because the syntax element does
                 * not exist for I slices).  Only P/B slices reference the
                 * PPS defaults, so only those need the fail-closed check.
                 *
                 * For a P/B slice with num_ref_idx_active_override_flag == 0,
                 * va.h requires the client to put the PPS default into
                 * num_ref_idx_l0/l1_active_minus1.  ffmpeg's vaapi_h264.c does
                 * (sl->ref_count[0]-1 is pps->ref_count[0]-1 when the override
                 * flag is 0) and Chrome's H264 parser does.  So a reported 0
                 * there is a legitimate "default 0", not an unknown value;
                 * the refusal is kept only when the slice header could not be
                 * parsed and the override flag is therefore unknown. */
                const int is_intra_slice = sh_ok && sh.is_i;
                const int default_known =
                    sh_ok && (sh.is_p || sh.is_b) && !sh.has_override;
                if (!is_intra_slice && !default_known &&
                    !strcmp(l0_src, "vaapi_slice") && l0 == 0) {
                    DBG("H264_PPS_REBUILD_REFUSED: reason=l0_default_unavailable "
                        "reported=0 pps_id=%u override=%d source=%s",
                        pps_id, sh_ok ? (int)sh.has_override : -1, l0_src);
            return pic_fail(d, c);
                }
                if (!is_intra_slice && (l1 < 0 || l1 > 31)) {
                    DBG("H264_PPS_REBUILD_REFUSED: reason=l1_default_unavailable "
                        "reported=%d pps_id=%u source=%s", l1, pps_id, l0_src);
            return pic_fail(d, c);
                }

                n = tva_h264_build_sps_pps_ex(&c->pic, l0, l1, pps_id,
                                              c->profile, ps, sizeof(ps));
                DBG("H.264: synthesised SPS+PPS n=%zu pps_id=%u l0=%d l1=%d "
                    "l0_src=%s override=%d", n, pps_id, l0, l1, l0_src,
                    sh_ok ? (int)sh.has_override : -1);
                c->ps_cur_l0 = l0;
                c->ps_cur_l1 = l1;
                c->ps_cur_pps_id = (int)pps_id;
                c->ps_is_synth = 1;
            }

            if (n == 0) {
                DBG("H264_PPS_REBUILD_REFUSED: reason=builder_rejected path=%s",
                    n_file ? "original" : "synthetic");
            return pic_fail(d, c);
            }

            /* Optional experiment (off by default): one merged AU.  The backend
             * classifies a submission by its first NAL, so merging SPS+PPS+slice
             * into one unit makes the whole batch look like CSD; only enabled
             * when TVA_VA_AU_MERGE is explicitly set. */
            const uint8_t *b0 = c->bs;
            size_t bn = c->bs_len;
            size_t sp = bn ? find_start_code(b0, bn, 0) : (size_t)-1;
            size_t hoff = (sp == (size_t)-1) ? 0
                        : sp + ((b0[sp + 2] == 1) ? 3 : 4);
            int is_idr = bn && hoff < bn &&
                         ((b0[hoff] >> 5) & 3) != 0 &&
                         (b0[hoff] & 0x1f) == 5;
            int merge = getenv("TVA_VA_AU_MERGE") != NULL;

            if (merge && is_idr) {
                size_t pre   = (sp == (size_t)-1) ? 4 : 0;
                size_t total = n + pre + bn;
                if (total >= n && total <= 8u * 1024u * 1024u) {
                    uint8_t *au = malloc(total);
                    if (au) {
                        size_t o = 0;
                        memcpy(au, ps, n); o = n;
                        if (pre) { au[o++] = 0; au[o++] = 0;
                                   au[o++] = 0; au[o++] = 1; }
                        memcpy(au + o, b0, bn); o += bn;
                        if (submit_unit(d, au, o, c->target, 0) == 0) {
                            merged_au = 1;
                            c->ps_sent = 1;
                            DBG("merged SPS+PPS with first IDR into one unit");
                        }
                        free(au);
                    }
                }
            }

            if (!merged_au) {
                if (submit_unit(d, ps, n, c->target, 0) < 0) {
            return pic_fail(d, c);
                }
                c->ps_sent = 1;
                DBG("submitted SPS+PPS (%zu bytes, %s) after DECCFG", n,
                    n_file ? "stream" : "synthesised");
            }

    *merged_au_out = merged_au;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_EndPicture(VADriverContextP ctx, VAContextID id)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_context *c = ctx_get(d, id);
    if (!c) return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!c->have_target) return VA_STATUS_ERROR_INVALID_SURFACE;

    if (c->entry == VAEntrypointEncSlice)
        return enc_end_picture(d, c);
    if (c->entry == VAEntrypointVideoProc)
        return vpp_end_picture(ctx, d, c);

    if (!link_require(d, TVA_VA_DECODE)) {
        /* No daemon: fail the picture loudly.  Returning success here would
         * hand the application a surface full of zeros and no error, which is
         * the exact silent-failure shape this project keeps refusing to
         * produce. */
        struct tva_va_surface *s = surf_get(d, c->target);
        if (s) s->status = VASurfaceSkipped;
        c->failed = 1;
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    if (c->bs_len == 0) {
        /* No slice data: this is a flush, not a picture. */
        if (!c->eos_sent) {
            if (dec_send_eos(d, c) < 0) {
                c->failed = 1;
                c->have_target = 0;
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
            c->eos_sent = 1;
        }
        c->have_target = 0;
        return VA_STATUS_SUCCESS;
    }

    /* Declare the picture size before the first unit.  Without this the
     * daemon configures MediaCodec for a guessed 1080p and any stream taller
     * than 1088 lines decodes to zero frames and no error. */
    if (!c->dec_cfg_sent) {
        if (dec_submit_cfg(d, c) < 0) {
            struct tva_va_surface *s = surf_get(d, c->target);
            if (s) s->status = VASurfaceSkipped;
            c->failed = 1;
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        c->dec_cfg_sent = 1;
    }

    /* AV1: ffmpeg's VA buffers carry no sequence header, no frame header and
     * no show_existing units at all, so the picture is driven from the
     * stream's own TUs (TVA_VA_PS_FILE).  The marker is the AV1 picture
     * parameter buffer: the smoke tool submits raw TUs with none of it and
     * must stay on the pass-through path below. */
    if (codec_of_profile(c->profile) == ACCEL_CODEC_AV1 && c->have_av1_pic)
        return av1_decode_picture(d, c);

    /*
     * FFmpeg's VA-API path supplies H.264 picture/slice data but does not
     * forward SPS/PPS as bitstream buffers.  Submit the optional synthetic
     * parameter sets only AFTER DECCFG: the daemon recreates MediaCodec while
     * processing DECCFG and clears any previously accumulated CSD.
     *
     * Enabled by default when the bitstream carries no SPS/PPS of its own:
     * streams with in-band SPS/PPS pass straight through and never receive a
     * duplicate pair.  TVA_VA_SPS_SYNTH=0 opts out explicitly.
     */
    int merged_au = 0;
    if (codec_of_profile(c->profile) == ACCEL_CODEC_H264 &&
        !c->ps_sent && c->have_pic) {
        int has_sps = 0, has_pps = 0;
        h264_scan_inband_ps(c->bs, c->bs_len, &has_sps, &has_pps);
        const char *synth_env = getenv("TVA_VA_SPS_SYNTH");
        int ps_disabled = synth_env && !strcmp(synth_env, "0");

        if (has_sps || has_pps) {
            /* The client supplied parameter sets in-band.  submit_picture()
             * submits Annex-B NALs one by one, so SPS/PPS reach MediaCodec
             * as CSD and the slice as VCL. */
            c->ps_sent = 1;
            c->ps_refused = 0;
            DBG("H.264: in-band parameter sets present (sps=%d pps=%d), pass-through",
                has_sps, has_pps);
        } else if (ps_disabled) {
            DBG("H.264: parameter-set recovery disabled (TVA_VA_SPS_SYNTH=0)");
        } else if (c->ps_refused) {
            /* An earlier picture failed parameter-set recovery: do not inject
             * parameter sets mid-reference-chain or submit slices without CSD.
             * Refuse immediately (reset only by in-band parameter sets or
             * context destruction). */
            return pic_fail(d, c);
        } else {
            VAStatus prc = h264_recover_ps(d, c, &merged_au);
            if (prc != VA_STATUS_SUCCESS) {
                c->ps_refused = 1;
                return prc;
            }
        }
    }

    /* H.264 zero-config: the first picture is usually an I slice, which has
     * no num_ref_idx syntax at all, so the PPS synthesised from it carries
     * l0=l1=0 as a placeholder.  The first P/B slice with override=0 is where
     * the real PPS default appears (the client fills the default into the VA
     * slice parameters per va.h).  Rebuild the PPS and send it in-band with
     * that slice: the backend classifies a unit that carries both parameter
     * sets and picture data as picture data, and MediaCodec parses the
     * in-band PPS.  No TVA_VA_PS_FILE / TVA_VA_PS_L0 is needed. */
    if (codec_of_profile(c->profile) == ACCEL_CODEC_H264 && c->ps_sent &&
        c->ps_is_synth && c->have_pic && c->have_slice && !c->slice_conflict) {
        tva_h264_sps_info_t si;
        memset(&si, 0, sizeof si);
        si.log2_max_frame_num_minus4 = c->pic.seq_fields.bits.log2_max_frame_num_minus4;
        si.pic_order_cnt_type = c->pic.seq_fields.bits.pic_order_cnt_type;
        si.log2_max_pic_order_cnt_lsb_minus4 = c->pic.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4;
        si.frame_mbs_only_flag = c->pic.seq_fields.bits.frame_mbs_only_flag;
        si.delta_pic_order_always_zero_flag = c->pic.seq_fields.bits.delta_pic_order_always_zero_flag;
        si.redundant_pic_cnt_present_flag = c->pic.pic_fields.bits.redundant_pic_cnt_present_flag;
        tva_h264_slice_hdr_t sh;
        memset(&sh, 0, sizeof sh);
        const uint8_t *sn = NULL;
        size_t sl = 0;
        int sh_ok = 0;
        if (h264_find_slice_nal(c->bs, c->bs_len, &c->slice, c->have_slice, &sn, &sl))
            sh_ok = tva_h264_slice_parse(sn, sl, &si, &sh) == 0;
        if (sh_ok && (sh.is_p || sh.is_b) && !sh.has_override) {
            int nl0 = (int)c->slice.num_ref_idx_l0_active_minus1;
            int nl1 = sh.is_b ? (int)c->slice.num_ref_idx_l1_active_minus1 : 0;
            int npps = (int)sh.pic_parameter_set_id;
            if (nl0 > 31 || nl1 > 31 || npps > 255) {
                DBG("H264_PPS_UPDATE_REFUSED: reason=out_of_range l0=%d l1=%d pps=%d",
                    nl0, nl1, npps);
                return pic_fail(d, c);
            }
            if (nl0 != c->ps_cur_l0 || nl1 != c->ps_cur_l1 ||
                npps != c->ps_cur_pps_id) {
                uint8_t ps[512];
                size_t nps = tva_h264_build_sps_pps_ex(&c->pic, nl0, nl1,
                                                       (unsigned)npps, c->profile,
                                                       ps, sizeof ps);
                if (nps == 0) {
                    DBG("H264_PPS_UPDATE_REFUSED: reason=builder_rejected");
                    return pic_fail(d, c);
                }
                /* The slice data buffers do not carry a start code (the
                 * normal path lets submit_unit prepend one).  The in-band
                 * unit needs its own, or the daemon sees only SPS+PPS and
                 * files the whole unit into the CSD, picture and all. */
                size_t sc = 0;
                if (!(c->bs_len >= 3 && c->bs[0] == 0 && c->bs[1] == 0 &&
                      (c->bs[2] == 1 ||
                       (c->bs_len >= 4 && c->bs[2] == 0 && c->bs[3] == 1))))
                    sc = 4;
                size_t total = nps + sc + c->bs_len;
                uint8_t *au = malloc(total);
                if (!au) return pic_fail(d, c);
                memcpy(au, ps, nps);
                if (sc) {
                    static const uint8_t sc4[4] = { 0, 0, 0, 1 };
                    memcpy(au + nps, sc4, 4);
                }
                memcpy(au + nps + sc, c->bs, c->bs_len);
                int urc = submit_unit(d, au, total, c->target, 0);
                free(au);
                if (urc < 0) return pic_fail(d, c);
                DBG("H.264: PPS default updated in-band l0=%d l1=%d pps_id=%d "
                    "(was l0=%d l1=%d pps_id=%d)", nl0, nl1, npps,
                    c->ps_cur_l0, c->ps_cur_l1, c->ps_cur_pps_id);
                c->ps_cur_l0 = nl0;
                c->ps_cur_l1 = nl1;
                c->ps_cur_pps_id = npps;
                merged_au = 1;   /* the slice went out with the updated PPS */
            }
        }
    }

    /* HEVC: ffmpeg never forwards VPS/SPS/PPS, and HEVC parameter sets carry
     * PTL/VPS ids/VUI fields VA-API does not expose (see tva_hevc_ps.h), so
     * synthesis without extras is forbidden (fail-closed).  What we CAN do:
     *   - pass through in-band VPS/SPS/PPS NALs in the slice data;
     *   - use TVA_VA_PS_FILE (parse->build->verify, raw scan as fallback);
     *   - otherwise fail IMMEDIATELY with a reason instead of submitting bare
     *     slices that burn a 10 s SyncSurface timeout per picture. */
    if (codec_of_profile(c->profile) == ACCEL_CODEC_HEVC &&
        !c->ps_sent && c->have_pic) {
        int hv = 0, hs = 0, hp = 0;
        hevc_scan_inband_ps(c->bs, c->bs_len, &hv, &hs, &hp);
        const char *psf = getenv("TVA_VA_PS_FILE");
        if (hv || hs || hp) {
            c->ps_sent = 1;
            DBG("HEVC: in-band VPS/SPS/PPS present (vps=%d sps=%d pps=%d), pass-through",
                hv, hs, hp);
        } else if (psf && psf[0]) {
            uint8_t ps[512];
            size_t n = 0;
            const char *why = NULL;
            tva_hevc_ps_source src;
            if (tva_hevc_parse_ps_file(psf, &src, &why) == 0) {
                n = tva_hevc_build_ps(&src.pic, &src.extras, src.profile,
                                      ps, sizeof ps);
                if (n == 0) {
                    DBG("HEVC_PS_BUILD_REFUSED: parsed but the builder rejected "
                        "the inputs (path=%s)", psf);
                    c->failed = 1;
                    { struct tva_va_surface *s = surf_get(d, c->target);
                      if (s) s->status = VASurfaceSkipped; }
                    c->have_target = 0;
                    return VA_STATUS_ERROR_OPERATION_FAILED;
                }
                uint8_t va_ps[512];
                size_t vn = tva_hevc_build_ps(&c->hevc_pic, &src.extras,
                                              src.profile, va_ps, sizeof va_ps);
                if (vn != n || memcmp(va_ps, ps, n) != 0)
                    DBG("HEVC_VA_PIC_DIFFERS: VA-reported picture parameters "
                        "build %zu B vs the parsed stream %zu B (using parsed)",
                        vn, n);
                DBG("HEVC parameter sets synthesised from %s (%zu bytes)",
                    psf, n);
            } else {
                const char *raw_why = NULL;
                if (ps_load_hevc_file(psf, ps, sizeof(ps), &n, &raw_why) < 0) {
                    DBG("HEVC_PS_FILE_REFUSED: reason=%s path=%s "
                        "(synthesis: %s)",
                        raw_why, psf, why ? why : "refused");
                    c->failed = 1;
                    { struct tva_va_surface *s = surf_get(d, c->target);
                      if (s) s->status = VASurfaceSkipped; }
                    c->have_target = 0;
                    return VA_STATUS_ERROR_OPERATION_FAILED;
                }
                DBG("HEVC parameter sets taken raw from %s (%zu bytes; "
                    "synthesis refused: %s)", psf, n, why ? why : "?");
            }
            if (submit_unit(d, ps, n, c->target, 0) < 0) {
                c->failed = 1;
                { struct tva_va_surface *s = surf_get(d, c->target);
                  if (s) s->status = VASurfaceSkipped; }
                c->have_target = 0;
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
            c->ps_sent = 1;
            DBG("HEVC parameter sets from %s (%zu bytes) after DECCFG", psf, n);
        } else {
            /* Zero-config: synthesise VPS/SPS/PPS from what VA-API gives us
             * plus the documented common-stream defaults
             * (tva_hevc_auto_extras).  Streams that need syntax VA-API does
             * not expose (tiles, scaling lists, PCM, RPS tables, long-term
             * refs, non-4:2:0) are still refused by the builder. */
            tva_hevc_ps_extras ax;
            tva_hevc_auto_extras(&c->hevc_pic, c->profile, &ax);
            uint8_t ps[512];
            size_t n = tva_hevc_build_ps(&c->hevc_pic, &ax, c->profile,
                                         ps, sizeof ps);
            if (n == 0) {
                DBG("HEVC_PS_REBUILD_REFUSED: reason=ps_unavailable "
                    "hint=set TVA_VA_PS_FILE to the HEVC stream being decoded "
                    "(auto-synthesis rejected: stream needs syntax VA-API "
                    "does not expose)");
                struct tva_va_surface *s = surf_get(d, c->target);
                if (s) s->status = VASurfaceSkipped;
                c->failed = 1;
                c->have_target = 0;
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
            if (submit_unit(d, ps, n, c->target, 0) < 0) {
                struct tva_va_surface *s = surf_get(d, c->target);
                if (s) s->status = VASurfaceSkipped;
                c->failed = 1;
                c->have_target = 0;
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
            c->ps_sent = 1;
            DBG("HEVC parameter sets auto-synthesised from VA-API parameters "
                "(%zu bytes; defaults: Main/Main10 tier0 compat, ids 0, level "
                "5.1, reorder %u, VUI omitted)", n, (unsigned)ax.sps_max_num_reorder_pics);
        }
    }

    if (!merged_au && submit_picture(d, c) < 0) {
        struct tva_va_surface *s = surf_get(d, c->target);
        if (s) s->status = VASurfaceSkipped;
        c->failed = 1;
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    c->n_submitted++;
    c->have_target = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_SyncSurface(VADriverContextP ctx, VASurfaceID sid)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    /* Skipped/failed pictures will never deliver a frame: fail now instead
     * of waiting out the 2s + 8s drain budget on every refused picture. */
    if (s->status == VASurfaceSkipped) return VA_STATUS_ERROR_OPERATION_FAILED;

    /* A surface that already holds its picture IS synced.  Without this
     * short-circuit, draining for one surface stores frames for others as it
     * goes (their seqs match), and those surfaces then wait for a frame that
     * has already been consumed - measured: 90 frames stored, the last three
     * surfaces reporting "no frame arrived". */
    if (s->status == VASurfaceReady)
        return VA_STATUS_SUCCESS;

    if (s->enc_pending) {
        /* The bitstream may already be here: backpressure while submitting
         * later frames drains the downlink, and an encode result drained
         * then was stored into its coded buffer without this surface being
         * told.  Waiting for a result that has already been consumed times
         * out on a picture that is actually finished (measured: 10 frames
         * pass, 30 fail at the first vaSyncSurface). */
        struct tva_va_buffer *cb = buf_get(d, s->enc_coded);
        if (cb && cb->coded_valid) {
            s->enc_pending = 0;
            s->status = VASurfaceReady;
            return VA_STATUS_SUCCESS;
        }
        int ehit = 0;
        (void)drain_once(d, 1, s->enc_coded, &ehit, 2000);
        if (!ehit)
            (void)drain_once(d, 1, s->enc_coded, &ehit, 8000);
        if (!ehit) {
            DBG("SyncSurface(%u): no bitstream arrived for coded buffer %u",
                sid, s->enc_coded);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        s->enc_pending = 0;
        s->status = VASurfaceReady;
        return VA_STATUS_SUCCESS;
    }

    int hit = 0;
    (void)drain_once(d, 0, sid, &hit, 2000);
    if (!hit) {
        /* Either the decoder is still working or it produced nothing for this
         * picture.  Ask again once with a longer budget before declaring
         * failure: a 4K keyframe on a busy device can exceed 2 s. */
        (void)drain_once(d, 0, sid, &hit, 8000);
    }
    if (!hit) {
        DBG("SyncSurface(%u): no frame arrived", sid);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_QuerySurfaceStatus(VADriverContextP ctx, VASurfaceID sid,
                                       VASurfaceStatus *status)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s || !status) return VA_STATUS_ERROR_INVALID_SURFACE;
    /* Opportunistically collect anything ready, but never block here. */
    (void)drain_once(d, 0, sid, NULL, 0);
    *status = s->status;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_QuerySurfaceError(VADriverContextP ctx, VASurfaceID sid,
                                      VAStatus status, void **info)
{
    /* The driver ABI passes the error to report BY VALUE and asks only for the
     * detail blob, which we have none of. */
    (void)ctx; (void)sid; (void)status;
    if (info) *info = NULL;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_AcquireBufferHandle(VADriverContextP ctx, VABufferID id,
                                        VABufferInfo *info)
{
    struct tva_va_driver *d = D(ctx);
    if (!buf_get(d, id)) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!info) return VA_STATUS_ERROR_INVALID_PARAMETER;
    /* dma-buf export is not possible from here: measured on the target device,
     * every dma_heap node write-open is denied under untrusted_app_25.  Answer
     * with the documented capability code, not a fake handle and not
     * UNIMPLEMENTED (va.h lists UNSUPPORTED_MEMORY_TYPE for this). */
    return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
}

static VAStatus tva_ReleaseBufferHandle(VADriverContextP ctx, VABufferID id)
{
    struct tva_va_driver *d = D(ctx);
    if (!buf_get(d, id)) return VA_STATUS_ERROR_INVALID_BUFFER;
    /* No buffer handle was ever acquired (Acquire above always refuses). */
    return VA_STATUS_ERROR_INVALID_BUFFER;
}

static VAStatus tva_ExportSurfaceHandle(VADriverContextP ctx, VASurfaceID sid,
                                        uint32_t mem_type, uint32_t flags,
                                        void *descriptor)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    if (!descriptor) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    if ((flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) &&
        (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!surf_ensure_dmabuf(d, s, sid))
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;

    int fd = fcntl(s->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;

    VADRMPRIMESurfaceDescriptor *desc =
        (VADRMPRIMESurfaceDescriptor *)descriptor;
    memset(desc, 0, sizeof(*desc));
    desc->fourcc = VA_FOURCC_NV12;
    desc->width  = (uint32_t)s->width;
    desc->height = (uint32_t)s->height;
    desc->num_objects = 1;
    desc->objects[0].fd = fd;
    desc->objects[0].size = s->dmabuf_size;
    desc->objects[0].drm_format_modifier = 0;      /* linear */

    if (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) {
        desc->num_layers = 1;
        desc->layers[0].drm_format = TVA_DRM_FORMAT_NV12;
        desc->layers[0].num_planes = 2;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].object_index[1] = 0;
        desc->layers[0].offset[0] = 0;
        desc->layers[0].offset[1] = (uint32_t)s->uv_off;
        desc->layers[0].pitch[0] = (uint32_t)s->stride;
        desc->layers[0].pitch[1] = (uint32_t)s->stride;
    } else {
        desc->num_layers = 2;
        desc->layers[0].drm_format = TVA_DRM_FORMAT_R8;
        desc->layers[0].num_planes = 1;
        desc->layers[0].object_index[0] = 0;
        desc->layers[0].offset[0] = 0;
        desc->layers[0].pitch[0] = (uint32_t)s->stride;
        desc->layers[1].drm_format = TVA_DRM_FORMAT_GR88;
        desc->layers[1].num_planes = 1;
        desc->layers[1].object_index[0] = 0;
        desc->layers[1].offset[0] = (uint32_t)s->uv_off;
        desc->layers[1].pitch[0] = (uint32_t)s->stride;
    }
    DBG("ExportSurfaceHandle surface=%u fd=%d %ux%u stride=%d uv_off=%zu layers=%u",
        sid, fd, s->width, s->height, s->stride, s->uv_off, desc->num_layers);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_GetSurfaceAttributes(VADriverContextP ctx, VAConfigID config,
                                         VASurfaceAttrib *attrib_list,
                                         unsigned int num_attribs)
{
    struct tva_va_driver *d = D(ctx);
    if (!cfg_get(d, config)) return VA_STATUS_ERROR_INVALID_CONFIG;
    if (!attrib_list && num_attribs) return VA_STATUS_ERROR_INVALID_PARAMETER;

    VASurfaceAttrib sup[8];
    unsigned int ns = 8;
    memset(sup, 0, sizeof(sup));
    (void)tva_QuerySurfaceAttributes(ctx, config, sup, &ns);
    if (ns > 8) ns = 8;

    int bad = 0;
    for (unsigned int i = 0; i < num_attribs; i++) {
        unsigned int type = attrib_list[i].type;
        memset(&attrib_list[i], 0, sizeof(attrib_list[i]));
        attrib_list[i].type = type;
        int found = 0;
        for (unsigned int j = 0; j < ns; j++) {
            if (sup[j].type == type) {
                attrib_list[i] = sup[j];
                found = 1;
                break;
            }
        }
        if (!found) {
            attrib_list[i].value.type = VAGenericValueTypeInteger;
            attrib_list[i].value.value.i = VA_ATTRIB_NOT_SUPPORTED;
            bad = 1;
        }
    }
    return bad ? VA_STATUS_ERROR_ATTR_NOT_SUPPORTED : VA_STATUS_SUCCESS;
}

/* Display attributes: VADisplayAttribCopy is genuinely supported in
 * VA_EXEC_MODE_DEFAULT by tva_Copy below; every other attribute is reported
 * neither GETTABLE nor SETTABLE and returns ATTR_NOT_SUPPORTED. */
static VAStatus tva_QueryDisplayAttributes(VADriverContextP ctx,
                                           VADisplayAttribute *attr_list,
                                           int *num_attributes)
{
    (void)ctx;
    if (!num_attributes) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!attr_list) {
        /* Caller query-size path (not normally used; see va.h: caller passes
         * an array of vaMaxNumDisplayAttributes() entries). */
        *num_attributes = 1;
        return VA_STATUS_SUCCESS;
    }
    /* Only write the first entry; the caller allocated max_display_attributes
     * (8 in this driver) and passes *num_attributes on output, never input. */
    memset(&attr_list[0], 0, sizeof(attr_list[0]));
    attr_list[0].type = VADisplayAttribCopy;
    attr_list[0].min_value = 0;
    attr_list[0].max_value = (1 << VA_EXEC_MODE_DEFAULT);
    attr_list[0].value = (1 << VA_EXEC_MODE_DEFAULT);
    attr_list[0].flags = VA_DISPLAY_ATTRIB_GETTABLE;
    *num_attributes = 1;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_GetDisplayAttributes(VADriverContextP ctx,
                                         VADisplayAttribute *attr_list,
                                         int num_attributes)
{
    (void)ctx;
    if (!attr_list && num_attributes > 0)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    for (int i = 0; i < num_attributes; i++) {
        if (attr_list[i].type == VADisplayAttribCopy) {
            attr_list[i].min_value = 0;
            attr_list[i].max_value = (1 << VA_EXEC_MODE_DEFAULT);
            attr_list[i].value = (1 << VA_EXEC_MODE_DEFAULT);
            attr_list[i].flags = VA_DISPLAY_ATTRIB_GETTABLE;
        } else {
            attr_list[i].flags = VA_DISPLAY_ATTRIB_NOT_SUPPORTED;
            return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
        }
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_SetDisplayAttributes(VADriverContextP ctx,
                                         VADisplayAttribute *attr_list,
                                         int num_attributes)
{
    (void)ctx; (void)attr_list;
    if (num_attributes < 0) return VA_STATUS_ERROR_INVALID_PARAMETER;
    /* VADisplayAttribCopy is read-only (GETTABLE only), so nothing is
     * settable: va.h specifies VA_STATUS_ERROR_ATTR_NOT_SUPPORTED. */
    return num_attributes == 0 ? VA_STATUS_SUCCESS
                               : VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
}

static VAStatus tva_LockSurface(VADriverContextP ctx, VASurfaceID sid,
                                unsigned int *fourcc, unsigned int *luma_stride,
                                unsigned int *chroma_u_stride,
                                unsigned int *chroma_v_stride,
                                unsigned int *luma_offset,
                                unsigned int *chroma_u_offset,
                                unsigned int *chroma_v_offset,
                                unsigned int *buffer_name, void **buffer)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s || !s->mem) return VA_STATUS_ERROR_INVALID_SURFACE;
    (void)drain_once(d, 0, sid, NULL, 0);   /* pick up anything already done */
    if (fourcc) *fourcc = VA_FOURCC_NV12;
    if (luma_stride) *luma_stride = (unsigned int)s->stride;
    if (chroma_u_stride) *chroma_u_stride = (unsigned int)s->stride;
    if (chroma_v_stride) *chroma_v_stride = (unsigned int)s->stride;
    if (luma_offset) *luma_offset = 0;
    if (chroma_u_offset)
        *chroma_u_offset = (unsigned int)s->uv_off;
    if (chroma_v_offset)
        *chroma_v_offset = (unsigned int)s->uv_off;
    if (buffer_name) *buffer_name = sid;
    if (buffer) *buffer = s->mem;
    s->lock_count++;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_UnlockSurface(VADriverContextP ctx, VASurfaceID sid)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    if (s->lock_count <= 0) return VA_STATUS_ERROR_INVALID_PARAMETER;
    s->lock_count--;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_SyncSurface2(VADriverContextP ctx, VASurfaceID sid,
                                 uint64_t timeout_ns)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s) return VA_STATUS_ERROR_INVALID_SURFACE;
    if (s->status == VASurfaceSkipped) return VA_STATUS_ERROR_OPERATION_FAILED;
    if (s->status == VASurfaceReady && !s->enc_pending)
        return VA_STATUS_SUCCESS;
    if (timeout_ns == VA_TIMEOUT_INFINITE)
        return tva_SyncSurface(ctx, sid);

    uint64_t now0 = tva_now_ns();
    if (timeout_ns > UINT64_MAX - now0)
        return tva_SyncSurface(ctx, sid);
    uint64_t deadline = now0 + timeout_ns;

    if (s->enc_pending) {
        for (;;) {
            struct tva_va_buffer *cb = buf_get(d, s->enc_coded);
            if (cb && cb->coded_valid) {
                s->enc_pending = 0;
                s->status = VASurfaceReady;
                return VA_STATUS_SUCCESS;
            }
            uint64_t now = tva_now_ns();
            if (now >= deadline) return VA_STATUS_ERROR_TIMEDOUT;
            uint64_t ms = (deadline - now + 999999ull) / 1000000ull;
            if (ms > 60000ull) ms = 60000ull;
            int n = drain_once(d, 1, s->enc_coded, NULL, (uint32_t)ms);
            if (n < 0) return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }

    for (;;) {
        if (s->status == VASurfaceReady) return VA_STATUS_SUCCESS;
        uint64_t now = tva_now_ns();
        if (now >= deadline) {
            (void)drain_once(d, 0, sid, NULL, 0);
            return s->status == VASurfaceReady ? VA_STATUS_SUCCESS
                                               : VA_STATUS_ERROR_TIMEDOUT;
        }
        uint64_t ms = (deadline - now + 999999ull) / 1000000ull;
        if (ms > 60000ull) ms = 60000ull;
        int n = drain_once(d, 0, sid, NULL, (uint32_t)ms);
        if (n < 0) return VA_STATUS_ERROR_OPERATION_FAILED;
    }
}

static VAStatus tva_SyncBuffer(VADriverContextP ctx, VABufferID id,
                               uint64_t timeout_ns)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_buffer *b = buf_get(d, id);
    if (!b) return VA_STATUS_ERROR_INVALID_BUFFER;
    /* Buffers other than encoder output buffers are filled synchronously on
     * this host; no asynchronous work ever targets them. */
    if (b->type != VAEncCodedBufferType) return VA_STATUS_SUCCESS;

    if (timeout_ns == VA_TIMEOUT_INFINITE) timeout_ns = 10000000000ull;
    uint64_t now0 = tva_now_ns();
    uint64_t deadline = (timeout_ns > UINT64_MAX - now0) ? UINT64_MAX
                                                        : now0 + timeout_ns;
    for (;;) {
        if (b->coded_valid) return VA_STATUS_SUCCESS;
        uint64_t now = tva_now_ns();
        if (now >= deadline) {
            (void)drain_once(d, 1, (uint32_t)id, NULL, 0);
            return b->coded_valid ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_TIMEDOUT;
        }
        uint64_t ms = (deadline - now + 999999ull) / 1000000ull;
        if (ms > 60000ull) ms = 60000ull;
        int n = drain_once(d, 1, (uint32_t)id, NULL, (uint32_t)ms);
        if (n < 0) return VA_STATUS_ERROR_OPERATION_FAILED;
    }
}

static void nv12_copy_surface(const struct tva_va_surface *dst,
                              const struct tva_va_surface *src)
{
    for (int y = 0; y < src->height; y++)
        memcpy(dst->mem + (size_t)y * (size_t)dst->stride,
               src->mem + (size_t)y * (size_t)src->stride, (size_t)src->width);
    for (int y = 0; y < src->height / 2; y++)
        memcpy(dst->mem + dst->uv_off + (size_t)y * (size_t)dst->stride,
               src->mem + src->uv_off + (size_t)y * (size_t)src->stride,
               (size_t)src->width);
}

static VAStatus tva_Copy(VADriverContextP ctx, VACopyObject *dst,
                         VACopyObject *src, VACopyOption option)
{
    struct tva_va_driver *d = D(ctx);
    if (!dst || !src) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (option.bits.va_copy_mode != VA_EXEC_MODE_DEFAULT)
        return VA_STATUS_ERROR_FLAG_NOT_SUPPORTED;
    /* Execution here is always synchronous and completed on return; that is
     * also a valid implementation of VA_EXEC_ASYNC (destination is already
     * ready when SyncSurface/SyncBuffer runs). */

    if (dst->obj_type == VACopyObjectSurface &&
        src->obj_type == VACopyObjectSurface) {
        struct tva_va_surface *ds = surf_get(d, dst->object.surface_id);
        struct tva_va_surface *ss = surf_get(d, src->object.surface_id);
        if (!ds || !ss) return VA_STATUS_ERROR_INVALID_SURFACE;
        if (ds->width != ss->width || ds->height != ss->height)
            return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        (void)drain_once(d, 0, src->object.surface_id, NULL, 0);
        nv12_copy_surface(ds, ss);
        ds->status = VASurfaceReady;
        return VA_STATUS_SUCCESS;
    }

    if (dst->obj_type == VACopyObjectBuffer &&
        src->obj_type == VACopyObjectBuffer) {
        struct tva_va_buffer *db = buf_get(d, dst->object.buffer_id);
        struct tva_va_buffer *sb = buf_get(d, src->object.buffer_id);
        if (!db || !sb) return VA_STATUS_ERROR_INVALID_BUFFER;
        if (!db->data || !sb->data) return VA_STATUS_ERROR_INVALID_BUFFER;
        if (db->size < sb->size) return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
        if (db != sb)
            memmove(db->data, sb->data, sb->size);
        return VA_STATUS_SUCCESS;
    }

    return VA_STATUS_ERROR_INVALID_PARAMETER;
}

static int x11_nop_error(Display *dpy, XErrorEvent *ev)
{
    (void)dpy; (void)ev;
    return 0;
}

static unsigned long x11_pack_pixel(const XImage *xi, unsigned r, unsigned g,
                                    unsigned b)
{
    unsigned long pix = 0;
    unsigned masks[3] = { xi->red_mask, xi->green_mask, xi->blue_mask };
    unsigned vals[3] = { r, g, b };
    for (int i = 0; i < 3; i++) {
        unsigned m = masks[i];
        if (!m) continue;
        unsigned sh = 0;
        while (!(m & 1u)) { m >>= 1; sh++; }
        unsigned span = m;              /* width bits = span+1 values */
        pix |= (unsigned long)((vals[i] * span + 127) / 255u) << sh;
    }
    return pix;
}

static VAStatus tva_PutSurface(VADriverContextP ctx, VASurfaceID sid,
                               void *draw, short srcx, short srcy,
                               unsigned short srcw, unsigned short srch,
                               short destx, short desty, unsigned short destw,
                               unsigned short desth, VARectangle *cliprects,
                               unsigned int number_cliprects,
                               unsigned int flags)
{
    struct tva_va_driver *d = D(ctx);
    struct tva_va_surface *s = surf_get(d, sid);
    if (!s || !s->mem) return VA_STATUS_ERROR_INVALID_SURFACE;

    if (ctx->display_type != VA_DISPLAY_X11 || !ctx->native_dpy || !draw)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    if (flags & (VA_TOP_FIELD | VA_BOTTOM_FIELD | VA_TOP_FIELD_FIRST |
                 VA_BOTTOM_FIELD_FIRST))
        return VA_STATUS_ERROR_FLAG_NOT_SUPPORTED;
    if (srcx < 0 || srcy < 0) return VA_STATUS_ERROR_INVALID_PARAMETER;

    int sw = srcw ? (int)srcw : (s->width - (int)srcx);
    int sh = srch ? (int)srch : (s->height - (int)srcy);
    int dw = destw ? (int)destw : sw;
    int dh = desth ? (int)desth : sh;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 ||
        (int)srcx + sw > s->width || (int)srcy + sh > s->height)
        return VA_STATUS_ERROR_INVALID_PARAMETER;

    Display *x = (Display *)ctx->native_dpy;
    int screen = ctx->x11_screen;
    Visual *vis = XDefaultVisual(x, screen);
    int depth = XDefaultDepth(x, screen);

    /* Render scaled NV12 into a temporary image buffer first. */
    size_t tmp_bytes = (size_t)dw * (size_t)dh * 3 / 2;
    uint8_t *tmp = malloc(tmp_bytes);
    if (!tmp) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    nv12_scale_rect(s->mem, s->mem + s->uv_off,
                    s->stride, srcx, srcy, sw, sh,
                    tmp, tmp + (size_t)dw * (size_t)dh, dw,
                    0, 0, dw, dh, 0);

    XImage *xi = XCreateImage(x, vis, (unsigned int)depth, ZPixmap, 0, NULL,
                              (unsigned int)dw, (unsigned int)dh, 32, 0);
    if (!xi) {
        free(tmp);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    size_t xbytes = (size_t)xi->bytes_per_line * (size_t)xi->height;
    xi->data = malloc(xbytes);
    if (!xi->data) {
        XDestroyImage(xi);
        free(tmp);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    int bpp_bytes = xi->bits_per_pixel / 8;
    int little = (xi->byte_order == LSBFirst);
    const uint8_t *ty = tmp;
    const uint8_t *tuv = tmp + (size_t)dw * (size_t)dh;
    for (int yy = 0; yy < dh; yy++) {
        uint8_t *row = (uint8_t *)xi->data + (size_t)yy * (size_t)xi->bytes_per_line;
        const uint8_t *yr = ty + (size_t)yy * (size_t)dw;
        const uint8_t *uvr = tuv + (size_t)(yy / 2) * (size_t)dw;
        for (int xx = 0; xx < dw; xx++) {
            int c = (int)yr[xx] - 16;
            if (c < 0) c = 0;
            int u = (int)uvr[2 * (xx / 2)] - 128;
            int v = (int)uvr[2 * (xx / 2) + 1] - 128;
            int r = (298 * c + 409 * v + 128) >> 8;
            int g = (298 * c - 100 * u - 208 * v + 128) >> 8;
            int b = (298 * c + 516 * u + 128) >> 8;
            if (r < 0) r = 0; else if (r > 255) r = 255;
            if (g < 0) g = 0; else if (g > 255) g = 255;
            if (b < 0) b = 0; else if (b > 255) b = 255;
            uint32_t p = (uint32_t)x11_pack_pixel(xi, (unsigned)r, (unsigned)g,
                                                  (unsigned)b);
            uint8_t *dst = row + (size_t)xx * (size_t)bpp_bytes;
            for (int k = 0; k < bpp_bytes && k < 4; k++) {
                int idx = little ? k : (3 - k);
                dst[k] = (uint8_t)((p >> (8 * idx)) & 0xff);
            }
        }
    }
    free(tmp);

    Drawable win = (Drawable)(uintptr_t)draw;
    XGCValues gcv;
    memset(&gcv, 0, sizeof(gcv));
    GC gc = XCreateGC(x, win, 0, &gcv);

    XRectangle *xr = NULL;
    if (cliprects && number_cliprects) {
        xr = calloc(number_cliprects, sizeof(*xr));
        if (xr) {
            for (unsigned int i = 0; i < number_cliprects; i++) {
                xr[i].x = cliprects[i].x;
                xr[i].y = cliprects[i].y;
                xr[i].width = cliprects[i].width;
                xr[i].height = cliprects[i].height;
            }
            if (gc) XSetClipRectangles(x, gc, 0, 0, xr, (int)number_cliprects,
                                       Unsorted);
        }
    }

    int (*prev_handler)(Display *, XErrorEvent *) = XSetErrorHandler(x11_nop_error);
    XPutImage(x, win, gc, xi, 0, 0, destx, desty, (unsigned int)dw, (unsigned int)dh);
    XSync(x, False);
    XSetErrorHandler(prev_handler);

    free(xr);
    if (gc) XFreeGC(x, gc);
    XDestroyImage(xi);
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_CreateBuffer2(VADriverContextP ctx, VAContextID context,
                                  VABufferType type, unsigned int width,
                                  unsigned int height, unsigned int *unit_size,
                                  unsigned int *pitch, VABufferID *buf_id)
{
    (void)ctx; (void)context; (void)type; (void)width; (void)height;
    (void)unit_size; (void)pitch; (void)buf_id;
    /* vaCreateBuffer2 exists for 2D per-MB/per-LCU QP buffers, which our
     * MediaCodec backend does not consume.  Report the documented buffer
     * capability code rather than UNIMPLEMENTED. */
    return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
}

static VAStatus tva_QueryProcessingRate(VADriverContextP ctx, VAConfigID config_id,
                                        VAProcessingRateParameter *proc_buf,
                                        unsigned int *processing_rate)
{
    (void)proc_buf;
    struct tva_va_driver *d = D(ctx);
    if (!cfg_get(d, config_id)) return VA_STATUS_ERROR_INVALID_CONFIG;
    if (!processing_rate) return VA_STATUS_ERROR_INVALID_PARAMETER;
    /* Throughput is not modelled by MediaCodec in a way VA-API's MB/s figure
     * can truthfully report; do not invent a number. */
    return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
}

/* Subpictures: not supported (zero formats reported). */
static VAStatus tva_SetImagePalette(VADriverContextP ctx, VAImageID image,
                                    unsigned char *palette)
{
    (void)palette;
    struct tva_va_driver *d = D(ctx);
    if (!img_get(d, image)) return VA_STATUS_ERROR_INVALID_IMAGE;
    /* Palette images (YUV PAL formats) are not among our image formats. */
    return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
}

static VAStatus tva_QuerySubpictureFormats(VADriverContextP ctx,
                                           VAImageFormat *format_list,
                                           unsigned int *flags,
                                           unsigned int *num_formats)
{
    (void)ctx; (void)format_list;
    if (!num_formats) return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (flags) *flags = 0;
    *num_formats = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus tva_CreateSubpicture(VADriverContextP ctx, VAImageID image,
                                     VASubpictureID *subpicture)
{
    struct tva_va_driver *d = D(ctx);
    if (subpicture) *subpicture = VA_INVALID_ID;
    if (!img_get(d, image)) return VA_STATUS_ERROR_INVALID_IMAGE;
    if (!subpicture) return VA_STATUS_ERROR_INVALID_PARAMETER;
    return VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus tva_DestroySubpicture(VADriverContextP ctx, VASubpictureID sp)
{
    (void)ctx; (void)sp;
    return VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus tva_SetSubpictureImage(VADriverContextP ctx, VASubpictureID sp,
                                       VAImageID image)
{
    struct tva_va_driver *d = D(ctx);
    if (!img_get(d, image)) return VA_STATUS_ERROR_INVALID_IMAGE;
    (void)sp;
    return VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus tva_SetSubpictureChromakey(VADriverContextP ctx, VASubpictureID sp,
                                           unsigned int min_k, unsigned int max_k,
                                           unsigned int mask)
{
    (void)ctx; (void)sp; (void)min_k; (void)max_k; (void)mask;
    return VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus tva_SetSubpictureGlobalAlpha(VADriverContextP ctx,
                                             VASubpictureID sp, float alpha)
{
    (void)ctx; (void)sp; (void)alpha;
    return VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus tva_AssociateSubpicture(VADriverContextP ctx, VASubpictureID sp,
                                        VASurfaceID *targets, int num_targets,
                                        short sx, short sy, unsigned short sw,
                                        unsigned short sh, short dx, short dy,
                                        unsigned short dw, unsigned short dh,
                                        unsigned int flags)
{
    (void)ctx; (void)sp; (void)targets; (void)num_targets;
    (void)sx; (void)sy; (void)sw; (void)sh;
    (void)dx; (void)dy; (void)dw; (void)dh; (void)flags;
    return VA_STATUS_ERROR_INVALID_SUBPICTURE;
}

static VAStatus tva_DeassociateSubpicture(VADriverContextP ctx, VASubpictureID sp,
                                          VASurfaceID *targets, int num_targets)
{
    (void)ctx; (void)sp; (void)targets; (void)num_targets;
    return VA_STATUS_ERROR_INVALID_SUBPICTURE;
}


/* ------------------------------------------------------------- init/exit */
static VAStatus tva_InitContext(VADriverContextP ctx)
{
    struct tva_va_driver *d = calloc(1, sizeof(*d));
    if (!d) return VA_STATUS_ERROR_ALLOCATION_FAILED;

    ctx->pDriverData = d;
    /* calloc gives link.fd == 0, which is a VALID descriptor - stdin.
     * tva_va_link_open() sets it to -1, but it is called lazily; a context
     * that is terminated before the first link lookup used to close fd 0
     * from tva_va_link_close() (confirmed with Chrome: its close() override
     * aborts the GPU process on an fd Chrome owns). */
    d->link.fd = -1;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;

    /* libva allocates its internal arrays from these, so they must be true
     * upper bounds: returning more than max_* is a protocol violation that
     * libva cannot detect for us. */
    ctx->max_profiles            = 32;
    ctx->max_entrypoints         = 8;
    ctx->max_attributes          = 16;
    ctx->max_image_formats       = 8;
    ctx->max_subpic_formats      = 1;
    ctx->max_display_attributes  = 8;
    ctx->str_vendor              = "termux-accel VAAPI bridge (MediaCodec)";

    struct VADriverVTable *vt = calloc(1, sizeof(*vt));
    if (!vt) { free(d); ctx->pDriverData = NULL; return VA_STATUS_ERROR_ALLOCATION_FAILED; }
    /* Every hook first, then the real ones on top.  libva fails the whole
     * driver if a single entry is NULL, and it reports them one per line, so
     * starting from a complete table is what makes "add an implementation" a
     * one-line change instead of a debugging session. */
    tva_va_fill_vtable(vt);
    vt->vaTerminate             = tva_Terminate;
    vt->vaQueryConfigProfiles   = tva_QueryConfigProfiles;
    vt->vaQueryConfigEntrypoints= tva_QueryConfigEntrypoints;
    vt->vaGetConfigAttributes   = tva_GetConfigAttributes;
    vt->vaCreateConfig          = tva_CreateConfig;
    vt->vaDestroyConfig         = tva_DestroyConfig;
    vt->vaQueryConfigAttributes = tva_QueryConfigAttributes;
    vt->vaCreateSurfaces        = tva_CreateSurfaces;
    vt->vaCreateSurfaces2       = tva_CreateSurfaces2;
    vt->vaDestroySurfaces       = tva_DestroySurfaces;
    vt->vaQuerySurfaceAttributes= tva_QuerySurfaceAttributes;
    vt->vaCreateContext         = tva_CreateContext;
    vt->vaDestroyContext        = tva_DestroyContext;
    vt->vaCreateBuffer          = tva_CreateBuffer;
    vt->vaBufferSetNumElements  = tva_BufferSetNumElements;
    vt->vaBufferInfo            = tva_BufferInfo;
    vt->vaMapBuffer2            = tva_MapBuffer2;
    vt->vaMapBuffer             = tva_MapBuffer;
    vt->vaUnmapBuffer           = tva_UnmapBuffer;
    vt->vaDestroyBuffer         = tva_DestroyBuffer;
    vt->vaQueryImageFormats     = tva_QueryImageFormats;
    vt->vaCreateImage           = tva_CreateImage;
    vt->vaDeriveImage           = tva_DeriveImage;
    vt->vaDestroyImage          = tva_DestroyImage;
    vt->vaGetImage              = tva_GetImage;
    vt->vaPutImage              = tva_PutImage;
    vt->vaBeginPicture          = tva_BeginPicture;
    vt->vaRenderPicture         = tva_RenderPicture;
    vt->vaEndPicture            = tva_EndPicture;
    vt->vaSyncSurface           = tva_SyncSurface;
    vt->vaQuerySurfaceStatus    = tva_QuerySurfaceStatus;
    vt->vaQuerySurfaceError     = tva_QuerySurfaceError;
    vt->vaAcquireBufferHandle   = tva_AcquireBufferHandle;
    vt->vaReleaseBufferHandle   = tva_ReleaseBufferHandle;
    vt->vaExportSurfaceHandle   = tva_ExportSurfaceHandle;
    vt->vaGetSurfaceAttributes  = tva_GetSurfaceAttributes;
    vt->vaQueryDisplayAttributes= tva_QueryDisplayAttributes;
    vt->vaGetDisplayAttributes  = tva_GetDisplayAttributes;
    vt->vaSetDisplayAttributes  = tva_SetDisplayAttributes;
    vt->vaLockSurface           = tva_LockSurface;
    vt->vaUnlockSurface         = tva_UnlockSurface;
    vt->vaSyncSurface2          = tva_SyncSurface2;
    vt->vaSyncBuffer            = tva_SyncBuffer;
    vt->vaCopy                  = tva_Copy;
    vt->vaPutSurface            = tva_PutSurface;
    vt->vaSetImagePalette       = tva_SetImagePalette;
    vt->vaQuerySubpictureFormats= tva_QuerySubpictureFormats;
    vt->vaCreateSubpicture      = tva_CreateSubpicture;
    vt->vaDestroySubpicture     = tva_DestroySubpicture;
    vt->vaSetSubpictureImage    = tva_SetSubpictureImage;
    vt->vaSetSubpictureChromakey= tva_SetSubpictureChromakey;
    vt->vaSetSubpictureGlobalAlpha = tva_SetSubpictureGlobalAlpha;
    vt->vaAssociateSubpicture   = tva_AssociateSubpicture;
    vt->vaDeassociateSubpicture = tva_DeassociateSubpicture;
    vt->vaCreateBuffer2         = tva_CreateBuffer2;
    vt->vaQueryProcessingRate   = tva_QueryProcessingRate;
    /* Multi-frame hooks intentionally keep the generated stubs returning
     * VA_STATUS_ERROR_UNIMPLEMENTED: va.h:1967 explicitly specifies
     * UNIMPLEMENTED as the no-support return for multi-frame. */

    /* vtable_vpp is calloc()'d by libva before __vaDriverInit (and freed by
     * libva); only fill it, never allocate or free it ourselves. */
    if (ctx->vtable_vpp) {
        ctx->vtable_vpp->version = VA_DRIVER_VTABLE_VPP_VERSION;
        ctx->vtable_vpp->vaQueryVideoProcFilters =
            tva_vpp_QueryVideoProcFilters;
        ctx->vtable_vpp->vaQueryVideoProcFilterCaps =
            tva_vpp_QueryVideoProcFilterCaps;
        ctx->vtable_vpp->vaQueryVideoProcPipelineCaps =
            tva_vpp_QueryVideoProcPipelineCaps;
    }

    ctx->vtable = vt;
    ctx->vtable_glx = NULL;
    ctx->vtable_egl = NULL;
    DBG("driver initialised (VA-API %d.%d)", VA_MAJOR_VERSION, VA_MINOR_VERSION);
    return VA_STATUS_SUCCESS;
}

/* libva formats the symbol it looks for from its own VA_MAJOR/MINOR_VERSION
 * ("__vaDriverInit_%d_%d"), so the exact name is a moving target across libva
 * releases.  Export the current one plus the historical 1_0 name and the
 * version-less fallback; all three land in the same place. */
#define TVA_VA_EXPORT __attribute__((visibility("default")))

TVA_VA_EXPORT VAStatus __vaDriverInit_1_23(VADriverContextP ctx)
{
    return tva_InitContext(ctx);
}
TVA_VA_EXPORT VAStatus __vaDriverInit_1_0(VADriverContextP ctx)
{
    return tva_InitContext(ctx);
}
TVA_VA_EXPORT VAStatus __vaDriverInit(VADriverContextP ctx)
{
    return tva_InitContext(ctx);
}
