/*
 * backend_mediacodec.c - the first real backend: Android MediaCodec decode
 *
 * SPDX-License-Identifier: MIT
 *
 * Built only with HAVE_MEDIANDK=1 (NDK / on-device).  Registers itself as
 * "vdec.mediacodec"; select it with
 *
 *     TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec acceld -v -t
 *
 * Everything below is a hazard that has already cost somebody a day.  The
 * comments say which, because a bare implementation of the NDK API is a
 * correct program that produces wrong video.
 *
 * The output geometry problem, in one paragraph: MediaCodec does not hand you
 * width*height*1.5 bytes.  It hands you a buffer whose stride may be larger
 * than the width and whose slice height may be larger than the height, plus a
 * crop rectangle saying which part is actually picture.  The interleaved UV
 * plane therefore does NOT start at stride*height; it starts at
 * stride*slice_height.  Read chroma from the wrong offset and you get a
 * green smear that looks like a decoder failure but is a bookkeeping error.
 * The geometry is therefore measured from the codec, never assumed, and is
 * announced to the consumer as an ACCEL_KIND_FORMAT frame.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel.h"
#include "tva.h"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <android/hardware_buffer.h>
#include <poll.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Buffer flags.  Not every NDK version exports these, so define them rather
 * than depend on the header. */
#ifndef AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG
#define AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG 2
#endif
#ifndef AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM
#define AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM 4
#endif

/* Android colour-format values used by byte-buffer decoders.  Kept local: they
 * are not all in the NDK headers, and the wire protocol exposes exactly one
 * layout (NV12) so planar output must be normalised anyway. */
#define MC_CF_YUV420_PLANAR            0x13
#define MC_CF_YUV420_PACKED_PLANAR     0x14
#define MC_CF_YUV420_SEMIPLANAR        0x15
#define MC_CF_YUV420_PACKED_SEMIPLANAR 0x27
#define MC_CF_YUV420_FLEXIBLE          0x7f420888
#define MC_CF_QCOM_SEMIPLANAR          0x7fa30c00
#define MC_CF_QCOM_SEMIPLANAR_32M      0x7fa30c04
#define MC_CF_QCOM_SEMIPLANAR_64X32    0x7fa30c03
#define MC_CF_TI_SEMIPLANAR            0x7f000100
#define MC_CF_TI_SEMIPLANAR_ILACED     0x7f000001

#define MC_INPUT_TIMEOUT_US   5000000
#define MC_OUTPUT_TIMEOUT_US  0
#define MC_INPUT_RETRY_LIMIT  12      /* x 5 s = 60 s of backpressure */

/* Codec ids, matching what accel_hello.device does NOT carry: the *codec* is
 * chosen by the first parseable parameter set, because the transport layer
 * only knows the device class. */
enum mc_codec { MC_H264 = 0, MC_HEVC, MC_VP9, MC_VP8, MC_AV1 };

/* The wire numbering (ACCEL_CODEC_*) and the internal one (mc_codec) are NOT
 * the same: the wire orders VP8=2, VP9=3 while mc_codec has VP9=2, VP8=3.
 * H.264, HEVC and AV1 happen to coincide, which is exactly why a cast would
 * look correct until the first VP8 stream.  Map explicitly. */
static int mc_from_wire(uint32_t w)
{
    switch (w) {
    case ACCEL_CODEC_H264: return MC_H264;
    case ACCEL_CODEC_HEVC: return MC_HEVC;
    case ACCEL_CODEC_VP8:  return MC_VP8;
    case ACCEL_CODEC_VP9:  return MC_VP9;
    case ACCEL_CODEC_AV1:  return MC_AV1;
    default:               return -1;
    }
}

static const char *mc_mime(int id)
{
    switch (id) {
    case MC_H264: return "video/avc";
    case MC_HEVC: return "video/hevc";
    case MC_VP9:  return "video/x-vnd.on2.vp9";
    case MC_VP8:  return "video/x-vnd.on2.vp8";
    case MC_AV1:  return "video/av01";
    default:      return NULL;
    }
}

/* ------------------------------------------------------------------ ctx -- */
struct mc_ctx {
    AMediaCodec *codec;
    int          codec_id;
    int          w, h;
    /* Declared by the client before the first unit (ACCEL_KIND_DECCFG).
     * 0 means "not declared", and only then do we fall back to a guess. */
    int          declared_w, declared_h;
    int          declared_codec;   /* -1 = sniff */
    int          cfg_seen;

    /* geometry, measured from the codec - never assumed */
    int stride, slice_height;
    int crop_l, crop_t, crop_r, crop_b;
    int color_format;
    int layout;                  /* ACCEL_LAYOUT_* */
    int fmt_dirty;               /* a FORMAT frame is owed to the consumer */

    /* codec-specific data: SPS/PPS accumulate here and are submitted once,
     * before the first VCL unit.  Kept afterwards because a flush wipes the
     * parameter sets inside the decoder and they must be re-sent verbatim. */
    uint8_t csd[512];
    size_t  csd_len;
    size_t  csd_keep_len;
    uint8_t csd_keep[512];
    int     csd_submitted;

    uint8_t *conv;               /* I420 -> NV12 scratch */
    size_t   conv_cap;

    uint64_t gen_seq;            /* for the generator path (unused here) */
    int      eos_queued;
    int      failed;
    char     why[160];

    /* P0-C2 experimental: MediaCodec output through an ImageReader surface
     * (linear AHardwareBuffer) instead of ByteBuffer output.  Controlled by
     * TVA_MC_OUTPUT=image-reader; default (unset) is the stable ByteBuffer
     * path and nothing below is touched. */
    int      use_reader;
    AImageReader   *reader;
    ANativeWindow  *reader_win;
    uint8_t      *pend_buf;      /* serialised NV12 payload awaiting VIDEO */
    size_t        pend_len;
    uint64_t      pend_seq;
    /* last geometry announced through ACCEL_KIND_FORMAT (reader mode only) */
    int           em_w, em_h, em_stride, em_slice;
    int           em_valid;
};

/* forward declarations for the experimental reader output path */
static void mc_reader_destroy(struct mc_ctx *c);
static int  mc_reader_create(struct mc_ctx *c);

/* ------------------------------------------------------- NAL unit helpers */
/*
 * The start code may be 3 bytes (00 00 01) or 4 (00 00 00 01).  The header
 * byte must be read AFTER skipping it: with a 4-byte start code, buf[3] is
 * 0x01, so SPS(7)/PPS(8) get misread as type 1 and the CSD is never
 * recognised - the decoder then has no parameter sets and emits nothing, with
 * no error anywhere.
 */
static int nalu_header_offset(const uint8_t *b, size_t len, size_t *off_out)
{
    if (len >= 4 && b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1) {
        *off_out = 4;
        return 0;
    }
    if (len >= 3 && b[0] == 0 && b[1] == 0 && b[2] == 1) {
        *off_out = 3;
        return 0;
    }
    return -1;                     /* not Annex B */
}

/* Is this unit a parameter set, i.e. does it belong in the CSD?
 * H.264: nal_unit_type = low 5 bits, SPS=7 PPS=8
 * HEVC : nal_unit_type = bits 1..6,   VPS=32 SPS=33 PPS=34 */
/* Walk EVERY Annex-B NAL in the buffer and report what it contains.
 *
 * Looking only at the first NAL cannot tell a bare parameter-set submission
 * from an access unit that legitimately begins with SPS and then carries the
 * picture.  The old first-NAL rule classified the latter as pure CSD, so the
 * whole unit - picture and all - was folded into codec-specific data and the
 * decoder never saw a frame.  Measured: a merged SPS+PPS+IDR unit of 27,024 B
 * produced 0 queued inputs and 0 frames, while the identical slice submitted
 * on its own decoded normally.
 *
 * Returns 0 when at least one NAL was found, -1 otherwise. */
static int nal_kinds(int codec_id, const uint8_t *b, size_t len,
                     int *has_ps, int *has_vcl)
{
    size_t i = 0, n = 0;
    *has_ps = 0;
    *has_vcl = 0;

    if (codec_id != MC_H264 && codec_id != MC_HEVC)
        return -1;

    while (i + 3 <= len) {
        size_t sc = 0;
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
            sc = 3;
        else if (i + 4 <= len && b[i] == 0 && b[i + 1] == 0 &&
                 b[i + 2] == 0 && b[i + 3] == 1)
            sc = 4;
        if (!sc) { i++; continue; }

        size_t h = i + sc;
        if (h >= len)
            break;

        if (codec_id == MC_H264) {
            int t = b[h] & 0x1f;
            if (t == 7 || t == 8)          *has_ps  = 1;
            else if (t >= 1 && t <= 5)     *has_vcl = 1;
        } else {
            int t = (b[h] >> 1) & 0x3f;
            if (t == 32 || t == 33 || t == 34) *has_ps  = 1;
            else if (t <= 31)                  *has_vcl = 1;
        }
        n++;
        i = h;
    }
    return n ? 0 : -1;
}

static int is_param_set(int codec_id, const uint8_t *b, size_t len)
{
    int ps = 0, vcl = 0;
    if (nal_kinds(codec_id, b, len, &ps, &vcl) < 0)
        return 0;

    /* CSD only when the unit carries NO picture data.  A unit that mixes
     * parameter sets with VCL belongs on the decode path; the decoder parses
     * the in-band parameter sets itself. */
    return ps && !vcl;
}

/*
 * Guess the codec from the first unit, so the client does not have to
 * duplicate the container's knowledge.  HEVC and H.264 share the Annex-B
 * framing but differ in the header layout; an HEVC VPS/SPS/PPS has type
 * 32..34 in bits 1..6, which for H.264 would read as type 16..17 (reserved
 * and never emitted), so the HEVC test is specific enough to try first.
 */
static int sniff_codec(const uint8_t *b, size_t len)
{
    size_t off = 0;
    if (nalu_header_offset(b, len, &off) < 0)
        return -1;
    if (off >= len)
        return -1;

    int hevc_t = (b[off] >> 1) & 0x3f;
    if (hevc_t == 32 || hevc_t == 33 || hevc_t == 34)
        return MC_HEVC;

    int h264_t = b[off] & 0x1f;
    if (h264_t == 7 || h264_t == 8 || h264_t == 5 || h264_t == 1)
        return MC_H264;

    if (hevc_t == 0 || hevc_t == 1 || hevc_t == 19 || hevc_t == 20)
        return MC_HEVC;

    return -1;
}

/* ------------------------------------------------------- colour helpers -- */
static int cf_is_planar(int cf)
{
    return cf == MC_CF_YUV420_PLANAR || cf == MC_CF_YUV420_PACKED_PLANAR ||
           cf == MC_CF_YUV420_FLEXIBLE;
}

static int cf_is_semiplanar(int cf)
{
    switch (cf) {
    case MC_CF_YUV420_SEMIPLANAR:
    case MC_CF_YUV420_PACKED_SEMIPLANAR:
    case MC_CF_QCOM_SEMIPLANAR:
    case MC_CF_QCOM_SEMIPLANAR_32M:
    case MC_CF_QCOM_SEMIPLANAR_64X32:
    case MC_CF_TI_SEMIPLANAR:
    case MC_CF_TI_SEMIPLANAR_ILACED:
        return 1;
    default:
        return 0;
    }
}

/*
 * Linear I420 -> linear NV12, straight into the destination.
 *
 * MediaCodec's planar buffers use HALF-WIDTH chroma strides, while NV12's
 * interleaved UV plane uses the full luma stride.  The conversion therefore
 * has to re-stride, not just interleave.  Padding rows and columns are kept
 * so the consumer keeps using stride*slice_height to find UV, which means the
 * consumer needs no special case for planar sources.
 *
 * Returns 0 and sets *out_len, or -1 if the buffer does not match the
 * geometry the codec reported (which means we are misreading it and should
 * fail loudly rather than emit garbage video).
 */
static int i420_to_nv12(const struct mc_ctx *c, const uint8_t *src, size_t len,
                        uint8_t *dst, size_t dst_cap, size_t *out_len)
{
    const size_t stride = (size_t)c->stride;
    const size_t slice  = (size_t)c->slice_height;
    if (!stride || !slice)
        return -1;

    const size_t chroma_rows  = (slice + 1) / 2;
    const size_t chroma_width = ((size_t)c->w + 1) / 2;

    size_t in_chroma_stride = (stride + 1) / 2;
    size_t y_bytes = stride * slice;
    size_t tight = y_bytes + in_chroma_stride * chroma_rows * 2;

    /* A few codecs use the full luma stride for each chroma plane.  The
     * normal Android layout is the tight half-width form; only accept the
     * full-stride form when the buffer length identifies it exactly, because
     * guessing would silently de-interleave the planes. */
    size_t full = y_bytes + stride * chroma_rows * 2;
    if (len == full && full != tight)
        in_chroma_stride = stride;
    else if (len < tight)
        return -1;

    size_t uv_bytes = stride * chroma_rows;
    size_t total = y_bytes + uv_bytes;
    if (dst_cap < total)
        return -1;
    if (chroma_width > stride / 2)
        return -1;

    memcpy(dst, src, y_bytes);
    memset(dst + y_bytes, 0, uv_bytes);

    const uint8_t *u = src + y_bytes;
    const uint8_t *v = u + in_chroma_stride * chroma_rows;
    uint8_t *uv = dst + y_bytes;
    for (size_t row = 0; row < chroma_rows; row++) {
        const uint8_t *ur = u + row * in_chroma_stride;
        const uint8_t *vr = v + row * in_chroma_stride;
        uint8_t *uvr = uv + row * stride;
        for (size_t col = 0; col < chroma_width; col++) {
            uvr[col * 2]     = ur[col];
            uvr[col * 2 + 1] = vr[col];
        }
    }
    *out_len = total;
    return 0;
}

/* --------------------------------------------------------------- context - */
static int mc_configure(struct mc_ctx *c, const struct accel_hello *hello,
                        const char *caller)
{
    AMediaFormat *fmt = AMediaFormat_new();
    if (!fmt) {
        snprintf(c->why, sizeof(c->why), "AMediaFormat_new failed");
        return -1;
    }

    /* Take the codec from the client when it said so; otherwise start with
     * H.264 and re-derive from the first unit.  A wrong guess fails at the
     * first parameter set, not silently. */
    c->codec_id = (c->declared_codec >= 0) ? c->declared_codec : MC_H264;

    /* The declared size, or a 1080p guess.
     *
     * This is the P0.1 fix.  MediaCodec's adaptive-playback ceiling is
     * max(w,1920) x max(h,1088) of what is configured HERE, and a stream
     * above it decodes to zero frames with no error at all.  Guessing 1080p
     * is what silently killed an 810x1440 portrait clip. */
    if (c->declared_w > 0 && c->declared_h > 0) {
        c->w = c->declared_w;
        c->h = c->declared_h;
    } else {
        c->w = 1920;
        c->h = 1080;
        if (hello && hello->v1.want_slot_size >= 1920ull * 1088ull * 3 / 2) {
            /* keep the defaults; the client's slot size suggests 1080p-class */
        }
    }

    /* Unconditional, and deliberately so: "no codec was ever configured" and
     * "a codec was configured and produced nothing" are indistinguishable in
     * the daemon log without this, and that ambiguity cost two debugging
     * rounds.  It fires once or twice per session. */
    {
        static int n_cfg;
        fprintf(stderr,
                "[mc] configure#%d caller=%s codec=%d mime=%s %dx%d declared=%dx%d\n",
                ++n_cfg, caller ? caller : "?",
                c->codec_id, mc_mime(c->codec_id) ? mc_mime(c->codec_id) : "?",
                c->w, c->h, c->declared_w, c->declared_h);
    }

    /* Experimental surface output: recreate the ImageReader at the current
     * size before the codec is configured against its window.  Failure falls
     * back to the ByteBuffer path rather than failing the session. */
    mc_reader_destroy(c);
    c->em_valid = 0;
    if (c->use_reader && mc_reader_create(c) < 0) {
        fprintf(stderr, "[mc] output=image-reader unavailable, "
                        "falling back to byte-buffer output\n");
        c->use_reader = 0;
    }

    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mc_mime(c->codec_id));
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, c->w);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, c->h);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024);

    /* adaptive playback: declare the largest size that may appear later, so
     * the codec pre-allocates its output pool and a mid-stream resolution
     * change does not need a reconfigure.  Smaller wastes memory; smaller
     * than the stream forces a reconfigure. */
    /* Adaptive playback is a property of the NAL-based codecs: their SPS can
     * announce a new size mid-stream and the decoder must already own a big
     * enough pool.  AV1, VP8 and VP9 carry no such thing, and constraining
     * those decoders with an exactly-sized ceiling is at best ignored and at
     * worst rejects the stream.  Measured: AV1 2560x1440 decodes, AV1
     * 3840x2160 produces nothing at all, and the only config difference
     * between them is these numbers. */
    if (c->codec_id == MC_H264 || c->codec_id == MC_HEVC) {
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH,
                              c->w > 1920 ? c->w : 1920);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT,
                              c->h > 1088 ? c->h : 1088);
    }

    /* "low-latency" as a literal string, not AMEDIAFORMAT_KEY_LOW_LATENCY:
     * that symbol is introduced in API 30 while this builds against 29.  The
     * key is just a string; writing it avoids raising the build API and
     * avoids weak-symbol checks.  Older devices ignore unknown keys, which is
     * the pre-existing behaviour and never an error.
     *
     * Why it matters: MediaCodec normally holds 2-3 inputs back, so a
     * consumer that keeps only 3 frames in flight deadlocks against it -
     * each side waits for the other.  DMD_NO_LOW_LATENCY=1 disables the key
     * for decoder diagnostics. */
    if (!getenv("DMD_NO_LOW_LATENCY"))
        AMediaFormat_setInt32(fmt, "low-latency", 1);

    /* Decode order instead of display order.  With B-frames and display
     * order the first frame only emerges after the 4th input, which is the
     * same mutual wait in a different costume.  Forcing this cuts the lag
     * from 4 to 1, so no drain/rebuild is needed.  Vendor extension: absent
     * from NDK headers, ignored elsewhere. */
    if (!getenv("DMD_NO_PICTURE_ORDER"))
        AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-picture-order.enable", 1);

    /* Surface output on Qualcomm defaults to UBWC, whose AImage plane bytes
     * are compressed (measured: AHB format 0x7F000789).  These two keys plus
     * the CPU_READ usage on the reader force the linear NV12 layout
     * (0x7F000784), which is the premise of the zero-copy path. */
    if (c->use_reader) {
        AMediaFormat_setInt32(fmt, "vendor.qti-vdec-ubwc", 0);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 19);
    }

    c->codec = AMediaCodec_createDecoderByType(mc_mime(c->codec_id));
    if (!c->codec) {
        snprintf(c->why, sizeof(c->why), "no decoder for %s",
                 mc_mime(c->codec_id));
        fprintf(stderr, "[mc] configure FAILED: createDecoderByType\n");
        AMediaFormat_delete(fmt);
        return -1;
    }

    media_status_t st = AMediaCodec_configure(c->codec, fmt,
                                              c->use_reader ? c->reader_win
                                                            : NULL,
                                              NULL, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) {
        /* CRITICAL: once createDecoderByType succeeds, Codec2 has already
         * started its callback thread.  Deleting the codec without stopping
         * it destroys a mutex that thread is using, and the process dies with
         * SIGABRT inside Codec2's own thread.  The blast radius is the whole
         * device: the watchdog restarts into the same failure and hardware
         * decoding is dead everywhere, including codecs that were fine.
         *
         * stop() on a codec that never started is safe - the NDK allows it in
         * the Configured state and returns an error code without crashing.
         * The return value is deliberately ignored: the only goal is letting
         * Codec2 reap its callback thread. */
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
        c->codec = NULL;
        mc_reader_destroy(c);
        snprintf(c->why, sizeof(c->why), "configure failed (%d)", (int)st);
        fprintf(stderr, "[mc] configure FAILED: AMediaCodec_configure=%d\n", (int)st);
        return -1;
    }

    st = AMediaCodec_start(c->codec);
    if (st != AMEDIA_OK) {
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
        c->codec = NULL;
        snprintf(c->why, sizeof(c->why), "start failed (%d)", (int)st);
        fprintf(stderr, "[mc] configure FAILED: AMediaCodec_start=%d\n", (int)st);
        return -1;
    }
    fprintf(stderr, "[mc] configure: started ok\n");
    return 0;
}

/* --------------------------------------------------- reader output (P0-C2) */
static void mc_apply_format(struct mc_ctx *c);

static void mc_reader_destroy(struct mc_ctx *c)
{
    free(c->pend_buf);
    c->pend_buf = NULL;
    c->pend_len = 0;
    if (c->reader) {
        AImageReader_delete(c->reader);
        c->reader = NULL;
    }
    /* The window from AImageReader_getWindow() is owned by the reader:
     * the NDK contract explicitly forbids ANativeWindow_release() on it
     * (measured: doing so double-releases the RefBase and SIGSEGVs the
     * daemon in mc_context_destroy). */
    c->reader_win = NULL;
}

static int mc_reader_create(struct mc_ctx *c)
{
    media_status_t ms = AImageReader_newWithUsage(
        c->w, c->h, AIMAGE_FORMAT_YUV_420_888,
        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
        4, &c->reader);
    if (ms != AMEDIA_OK || !c->reader) {
        fprintf(stderr, "[mc] image-reader create failed: %d\n", (int)ms);
        c->reader = NULL;
        return -1;
    }
    ms = AImageReader_getWindow(c->reader, &c->reader_win);
    if (ms != AMEDIA_OK || !c->reader_win) {
        fprintf(stderr, "[mc] image-reader getWindow failed: %d\n", (int)ms);
        mc_reader_destroy(c);
        return -1;
    }
    return 0;
}

/* Serialise one acquired AImage into the downlink slot as NV12.
 * On a geometry change this emits ACCEL_KIND_FORMAT and stashes the frame in
 * c->pend_buf; the next poll_output call then emits the matching VIDEO. */
static int mc_reader_emit_image(struct mc_ctx *c, accel_task_t *t,
                                AImage *img, int *produced)
{
    AHardwareBuffer *ab = NULL;
    if (AImage_getHardwareBuffer(img, &ab) != AMEDIA_OK || !ab) {
        AImage_delete(img);
        return 0;
    }
    AHardwareBuffer_Desc dd;
    memset(&dd, 0, sizeof dd);
    AHardwareBuffer_describe(ab, &dd);

    int w = 0, h = 0;
    AImage_getWidth(img, &w);
    AImage_getHeight(img, &h);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
        AImage_delete(img);
        return 0;
    }

    int ys = 0, us = 0, ps = 0;
    if (AImage_getPlaneRowStride(img, 0, &ys) != AMEDIA_OK ||
        AImage_getPlaneRowStride(img, 1, &us) != AMEDIA_OK ||
        AImage_getPlanePixelStride(img, 1, &ps) != AMEDIA_OK ||
        ys <= 0 || us <= 0 || ys < w) {
        snprintf(c->why, sizeof(c->why), "image plane strides unavailable");
        fprintf(stderr, "[mc] reader: %s\n", c->why);
        AImage_delete(img);
        c->failed = 1;
        return -1;
    }
    uint8_t *yp = NULL, *up = NULL, *vp = NULL;
    int ylen = 0, ulen = 0, vlen = 0, vs = 0;
    if (AImage_getPlaneData(img, 0, &yp, &ylen) != AMEDIA_OK || !yp ||
        AImage_getPlaneData(img, 1, &up, &ulen) != AMEDIA_OK || !up) {
        snprintf(c->why, sizeof(c->why), "image plane data unavailable");
        fprintf(stderr, "[mc] reader: %s\n", c->why);
        AImage_delete(img);
        c->failed = 1;
        return -1;
    }

    /* Two chroma layouts are seen from MediaCodec surface output on this
     * device:
     *   pixelStride 2 -> NV12 semi-planar (H.264, HEVC, VP9): plane 1 holds
     *                    interleaved U/V at the luma row stride.
     *   pixelStride 1 -> planar 4:2:0 (VP8 was measured as AHB format
     *                    0x32315659 = 'YV12'): plane 1 = U, plane 2 = V,
     *                    half-width row strides.  Reading the planar case as
     *                    NV12 over-reads the allocation and SIGSEGVs.
     * The wire format stays NV12 either way; planar gets interleaved. */
    int planar = (ps == 1);
    if (planar) {
        if (AImage_getPlaneRowStride(img, 2, &vs) != AMEDIA_OK ||
            AImage_getPlaneData(img, 2, &vp, &vlen) != AMEDIA_OK || !vp ||
            vs <= 0) {
            snprintf(c->why, sizeof(c->why),
                     "planar chroma plane 2 unavailable (us=%d)", us);
            fprintf(stderr, "[mc] reader: %s\n", c->why);
            AImage_delete(img);
            c->failed = 1;
            return -1;
        }
    }

    /* Canonical output geometry: slice_height = visible height, UV starts at
     * stride*slice_height, exactly what the driver computes.  (The decoder's
     * own slice may be taller - 736 for 720p - but its Y/UV bases are already
     * accounted for by copying rows by their own strides.) */
    int slice = h;
    size_t stride = (size_t)ys;
    size_t ybytes = stride * (size_t)slice;
    size_t uvbytes = stride * (size_t)(h / 2);
    size_t payload = ybytes + uvbytes;

    if (getenv("TVA_MC_TRACE"))
        fprintf(stderr, "[mc] reader img %dx%d stride=%d/%d slice=%d "
                        "ps=%d planar=%d ylen=%d ulen=%d/%d vs=%d ahb %ux%u "
                        "stride=%u fmt=0x%x\n",
                w, h, ys, us, slice, ps, planar, ylen, ulen, vlen, vs,
                dd.width, dd.height, dd.stride, (unsigned)dd.format);

    uint64_t seq = 0;
    int64_t tsns = 0;
    if (AImage_getTimestamp(img, &tsns) == AMEDIA_OK && tsns > 0)
        seq = (uint64_t)(tsns / 1000000);   /* PTS was seq*1000 us -> ns */
    if (seq == 0)
        seq = t->seq ? t->seq : 1;

    if (getenv("TVA_MC_TRACE"))
        fprintf(stderr, "[mc] reader frame seq=%llu ts=%lld geom_changed=%d\n",
                (unsigned long long)seq, (long long)tsns,
                (int)(!c->em_valid || c->em_w != w || c->em_h != h ||
                      c->em_stride != ys || c->em_slice != slice));

    uint8_t *buf = calloc(1, payload);
    if (!buf) {
        AImage_delete(img);
        c->failed = 1;
        return -1;
    }
    /* AImage reports plane lengths as the VISIBLE extent: Y is stride*h and
     * the semi-planar UV length stops one byte short of the last chroma row.
     * Both are inside the allocation (the last visible pixel exists), so the
     * rows are copied by their own strides rather than truncated at the
     * reported length.  Padding columns stay zero. */
    (void)ylen;
    for (int row = 0; row < h; row++)
        memcpy(buf + (size_t)row * stride, yp + (size_t)row * ys, (size_t)w);
    if (!planar) {
        for (int row = 0; row < h / 2; row++)
            memcpy(buf + ybytes + (size_t)row * stride,
                   up + (size_t)row * us, (size_t)w);
    } else {
        size_t cw = (size_t)(w + 1) / 2;
        for (int row = 0; row < h / 2; row++) {
            const uint8_t *ur = up + (size_t)row * us;
            const uint8_t *vr = vp + (size_t)row * vs;
            uint8_t *dst = buf + ybytes + (size_t)row * stride;
            for (size_t col = 0; col < cw; col++) {
                dst[col * 2]     = ur[col];
                dst[col * 2 + 1] = vr[col];
            }
        }
    }
    (void)ulen; (void)vlen;
    AImage_delete(img);

    int geom_changed = !c->em_valid || c->em_w != w || c->em_h != h ||
                       c->em_stride != ys || c->em_slice != slice;
    c->w = w;
    c->h = h;
    c->stride = ys;
    c->slice_height = slice;
    c->crop_l = 0;
    c->crop_t = 0;
    c->crop_r = w - 1;
    c->crop_b = h - 1;
    c->layout = ACCEL_LAYOUT_NV12;
    c->color_format = (int)dd.format;

    if (geom_changed) {
        size_t flen = sizeof(struct accel_frame_hdr) + sizeof(struct accel_video_fmt);
        if (flen <= t->out_cap) {
            struct accel_frame_hdr hh;
            struct accel_video_fmt f;
            memset(&hh, 0, sizeof hh);
            memset(&f, 0, sizeof f);
            hh.magic = ACCEL_FRAME_MAGIC;
            hh.kind = ACCEL_KIND_FORMAT;
            hh.seq = t->seq ? t->seq : 1;
            hh.len = flen;
            f.width = (uint32_t)w;
            f.height = (uint32_t)h;
            f.buf_w = (uint32_t)(ys > w ? ys : w);
            f.buf_h = (uint32_t)(slice > h ? slice : h);
            f.stride = (uint32_t)ys;
            f.slice_height = (uint32_t)slice;
            f.crop_r = w - 1;
            f.crop_b = h - 1;
            f.color_format = (uint32_t)dd.format;
            f.layout = ACCEL_LAYOUT_NV12;
            memcpy(t->out, &hh, sizeof hh);
            memcpy((uint8_t *)t->out + sizeof hh, &f, sizeof f);
            t->out_len = flen;
            t->flags |= ACCEL_TF_PRODUCED;
            c->em_w = w; c->em_h = h; c->em_stride = ys; c->em_slice = slice;
            c->em_valid = 1;
            c->pend_buf = buf;
            c->pend_len = payload;
            c->pend_seq = seq;
            *produced = 1;
            return 0;
        }
    }

    {
        size_t total = sizeof(struct accel_frame_hdr) + payload;
        if (total <= t->out_cap) {
            struct accel_frame_hdr hh;
            memset(&hh, 0, sizeof hh);
            hh.magic = ACCEL_FRAME_MAGIC;
            hh.kind = ACCEL_KIND_VIDEO;
            hh.seq = seq;
            hh.len = total;
            memcpy(t->out, &hh, sizeof hh);
            memcpy((uint8_t *)t->out + sizeof hh, buf, payload);
            t->out_len = total;
            t->flags |= ACCEL_TF_PRODUCED;
            *produced = 1;
        } else {
            snprintf(c->why, sizeof(c->why),
                     "reader frame %zu + hdr exceeds slot %zu",
                     payload, t->out_cap);
            fprintf(stderr, "[mc] reader: %s\n", c->why);
            c->failed = 1;
        }
    }
    free(buf);
    return c->failed ? -1 : 0;
}

/* Reader output poll.
 *
 * Flow control is strictly one-in-one-out: at most ONE codec output buffer
 * is released (render=true) per call, and the image is acquired right after.
 * Releasing several in one go overflows the ImageReader's maxImages (4) and
 * the reader silently DROPS the excess - measured as missing seqs 1,2,6,7,11
 * before this limit existed.  An image already waiting from a previous call
 * is picked up first. */
static int mc_poll_output_reader(struct mc_ctx *c, accel_task_t *t)
{
    if (c->pend_buf) {
        size_t total = sizeof(struct accel_frame_hdr) + c->pend_len;
        if (total <= t->out_cap) {
            struct accel_frame_hdr h;
            memset(&h, 0, sizeof h);
            h.magic = ACCEL_FRAME_MAGIC;
            h.kind = ACCEL_KIND_VIDEO;
            h.seq = c->pend_seq ? c->pend_seq : 1;
            h.len = total;
            memcpy(t->out, &h, sizeof h);
            memcpy((uint8_t *)t->out + sizeof h, c->pend_buf, c->pend_len);
            t->out_len = total;
            t->flags |= ACCEL_TF_PRODUCED;
        } else {
            snprintf(c->why, sizeof(c->why),
                     "reader frame %zu + hdr exceeds slot %zu",
                     c->pend_len, t->out_cap);
            fprintf(stderr, "[mc] reader: %s\n", c->why);
            c->failed = 1;
        }
        free(c->pend_buf);
        c->pend_buf = NULL;
        c->pend_len = 0;
        return c->failed ? -1 : 0;
    }

    /* 1) pick up an image that is already waiting */
    AImage *img = NULL;
    int afence = -1;
    media_status_t ms = AImageReader_acquireNextImageAsync(c->reader, &img,
                                                           &afence);
    if (ms == AMEDIA_OK && img) {
        int produced = 0;
        if (afence >= 0) {
            struct pollfd pf = { afence, POLLIN, 0 };
            (void)poll(&pf, 1, 2000);
            close(afence);
        }
        return mc_reader_emit_image(c, t, img, &produced);
    }

    /* 2) nothing waiting: render exactly one codec output buffer */
    for (int n = 0; n < 4; n++) {
        AMediaCodecBufferInfo info;
        ssize_t oi = AMediaCodec_dequeueOutputBuffer(c->codec, &info, 0);
        if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            mc_apply_format(c);
            c->fmt_dirty = 0;           /* geometry is measured from the image */
            continue;
        }
        if (oi == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
            continue;
        if (oi == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
            return 0;
        if (oi < 0) {
            snprintf(c->why, sizeof(c->why),
                     "dequeueOutputBuffer(reader) error %zd", oi);
            fprintf(stderr, "[mc] reader: %s\n", c->why);
            c->failed = 1;
            return -1;
        }
        if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
            c->eos_queued = 1;
        AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, 1);

        img = NULL;
        afence = -1;
        ms = AImageReader_acquireNextImageAsync(c->reader, &img, &afence);
        if (ms == AMEDIA_OK && img) {
            int produced = 0;
            if (afence >= 0) {
                struct pollfd pf = { afence, POLLIN, 0 };
                (void)poll(&pf, 1, 2000);
                close(afence);
            }
            return mc_reader_emit_image(c, t, img, &produced);
        }
        return 0;                /* image not ready yet: next call retries */
    }
    return 0;
}

static void mc_apply_format(struct mc_ctx *c)
{
    AMediaFormat *of = AMediaCodec_getOutputFormat(c->codec);
    if (!of)
        return;

    int w = c->w, h = c->h;
    AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_WIDTH, &w);
    AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_HEIGHT, &h);
    c->w = w;
    c->h = h;

    int stride = 0, slice = 0;
    if (!AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_STRIDE, &stride) || stride <= 0)
        stride = w;
    if (!AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &slice) || slice <= 0)
        slice = h;
    c->stride = stride;
    c->slice_height = slice;

    int32_t cf = -1;
    int have_cf = AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_COLOR_FORMAT, &cf);
    c->color_format = have_cf ? (int)cf : -1;

    if (have_cf && cf_is_planar((int)cf)) {
        c->layout = ACCEL_LAYOUT_I420;
    } else if (have_cf && cf_is_semiplanar((int)cf)) {
        c->layout = ACCEL_LAYOUT_NV12;
    } else {
        /* The AV1 decoder on the tested target reports a vendor or flexible
         * value inconsistently while its byte layout is still I420.  Preserve
         * the historical NV12 assumption for other codecs when the format is
         * missing or unknown. */
        c->layout = (c->codec_id == MC_AV1) ? ACCEL_LAYOUT_I420
                                            : ACCEL_LAYOUT_NV12;
    }

    /* The visible region.  1080p decoded into a 1920x1088 buffer reports
     * crop_bottom 1079; the extra 8 rows are alignment padding. */
    int cl = 0, ct = 0, cr = w - 1, cb = h - 1;
    AMediaFormat_getRect(of, AMEDIAFORMAT_KEY_DISPLAY_CROP, &cl, &ct, &cr, &cb);
    c->crop_l = cl; c->crop_t = ct; c->crop_r = cr; c->crop_b = cb;

    AMediaFormat_delete(of);
    c->fmt_dirty = 1;
}

/* --------------------------------------------------------------- backend - */
static int mc_init(void) { return 0; }

static int mc_context_create(void **ctx_out, const struct accel_hello *hello)
{
    struct mc_ctx *c = calloc(1, sizeof(*c));
    if (!c)
        return -1;
    c->layout = -1;
    c->color_format = -1;
    c->declared_codec = -1;

    {
        const char *om = getenv("TVA_MC_OUTPUT");
        if (om && (!strcmp(om, "image-reader") || !strcmp(om, "reader") ||
                   !strcmp(om, "surface"))) {
            c->use_reader = 1;
            fprintf(stderr, "[mc] output=image-reader (experimental surface "
                            "output; byte-buffer fallback kept on error)\n");
        }
    }

    if (mc_configure(c, hello, "context_create") < 0) {
        fprintf(stderr, "[mc] context creation FAILED (configure)\n");
        free(c);
        return -1;
    }
    fprintf(stderr, "[mc] context ready\n");
    *ctx_out = c;
    return 0;
}

/* Deliver the geometry descriptor as a normal payload, so the consumer gets
 * it through the same path it gets frames - no side channel, no ordering
 * assumption beyond "the format frame precedes the video frames". */
static void mc_emit_format(struct mc_ctx *c, accel_task_t *t, uint64_t seq)
{
    struct accel_frame_hdr h;
    struct accel_video_fmt f;

    memset(&f, 0, sizeof(f));
    f.width = (uint32_t)c->w;
    f.height = (uint32_t)c->h;
    f.buf_w = (uint32_t)(c->stride > c->w ? c->stride : c->w);
    f.buf_h = (uint32_t)(c->slice_height > c->h ? c->slice_height : c->h);
    f.stride = (uint32_t)c->stride;
    f.slice_height = (uint32_t)c->slice_height;
    f.crop_l = c->crop_l; f.crop_t = c->crop_t;
    f.crop_r = c->crop_r; f.crop_b = c->crop_b;
    f.color_format = (uint32_t)c->color_format;
    {
        int layout = (c->layout < 0) ? (int)ACCEL_LAYOUT_NV12 : c->layout;
        f.layout = (uint32_t)layout;
    }

    memset(&h, 0, sizeof(h));
    h.magic = ACCEL_FRAME_MAGIC;
    h.kind  = ACCEL_KIND_FORMAT;
    h.seq   = seq;
    h.len   = sizeof(h) + sizeof(f);
    h.fence = 0;

    memcpy(t->out, &h, sizeof(h));
    memcpy((uint8_t *)t->out + sizeof(h), &f, sizeof(f));
    t->out_len = (size_t)h.len;
    t->flags  |= ACCEL_TF_PRODUCED;
    c->fmt_dirty = 0;
}

/* Submit the codec-specific data.  Must happen before the first VCL unit, and
 * again after a flush, which wipes the parameter sets inside the decoder. */
static int mc_submit_csd(struct mc_ctx *c)
{
    if (c->csd_len == 0)
        return 0;

    ssize_t idx = AMediaCodec_dequeueInputBuffer(c->codec, MC_INPUT_TIMEOUT_US);
    if (idx < 0)
        return -1;

    size_t cap = 0;
    uint8_t *ib = AMediaCodec_getInputBuffer(c->codec, (size_t)idx, &cap);
    if (!ib || cap < c->csd_len) {
        AMediaCodec_queueInputBuffer(c->codec, (size_t)idx, 0, 0, 0, 0);
        return -1;
    }
    memcpy(ib, c->csd, c->csd_len);
    AMediaCodec_queueInputBuffer(c->codec, (size_t)idx, 0, c->csd_len, 0,
                                 AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG);
    memcpy(c->csd_keep, c->csd, c->csd_len);
    c->csd_keep_len = c->csd_len;
    c->csd_submitted = 1;
    return 0;
}

static int mc_execute(void *ctx, accel_task_t *t)
{
    struct mc_ctx *c = ctx;
    if (c->failed)
        return -1;

    /* No input: this backend cannot invent work.  The daemon's generator path
     * is for backends without an uplink, and a decoder always has one. */
    if (!t->in || !t->in_len)
        return 0;

    const uint8_t *in = t->in;
    size_t in_len = t->in_len;

    /* Decoder setup, sent by a client that already knows the picture size and
     * codec (a VA-API client gets both from the SPS before it creates its
     * context).  Reconfiguring on a change is the whole point: the ceiling
     * MediaCodec enforces is fixed at configure() time, so a mid-session
     * resolution change has to rebuild the codec or the frames stop coming. */
    if (in_len >= sizeof(struct accel_frame_hdr)) {
        struct accel_frame_hdr dh;
        memcpy(&dh, in, sizeof(dh));
        if (dh.magic == ACCEL_FRAME_MAGIC && dh.kind == ACCEL_KIND_DECCFG) {
            if (in_len < sizeof(dh) + sizeof(struct accel_dec_cfg)) {
                snprintf(c->why, sizeof(c->why), "short DECCFG (%zu)", in_len);
                c->failed = 1;
                return -1;
            }
            struct accel_dec_cfg dcfg;
            memcpy(&dcfg, in + sizeof(dh), sizeof(dcfg));
            int new_codec = (dcfg.codec == ACCEL_CODEC_UNKNOWN)
                                ? c->codec_id : mc_from_wire(dcfg.codec);
            if (new_codec < 0)
                new_codec = c->codec_id;
            int changed = (dcfg.width  != (uint32_t)c->declared_w) ||
                          (dcfg.height != (uint32_t)c->declared_h) ||
                          (new_codec   != c->codec_id);
            c->declared_w = (int)dcfg.width;
            c->declared_h = (int)dcfg.height;
            c->declared_codec = new_codec;
            c->cfg_seen = 1;
            if (changed && c->codec) {
                /* configure() again is not a thing: the ceiling is baked in,
                 * so the codec is rebuilt.  stop() first - deleting a started
                 * codec races Codec2's callback thread (see mc_configure). */
                AMediaCodec_stop(c->codec);
                AMediaCodec_delete(c->codec);
                c->codec = NULL;
                c->csd_len = 0;
                c->csd_submitted = 0;
                c->fmt_dirty = 1;
                c->codec_id = new_codec;
                if (mc_configure(c, NULL, "deccfg") < 0) {
                    c->failed = 1;
                    return -1;
                }
                fprintf(stderr, "[mc] reconfigured for declared %ux%u\n",
                        c->declared_w, c->declared_h);
            }
            t->flags |= ACCEL_TF_ACCEPTED;
            return 0;
        }

        if (dh.magic == ACCEL_FRAME_MAGIC && dh.kind == ACCEL_KIND_EOS) {
            /* End of stream, sent as an empty unit.  MediaCodec holds its last
             * pictures back until it is told the stream ended, so without this
             * a session that submitted N pictures reports N-2 or N-3, which
             * reads as a stalled decoder rather than as a missing flush. */
            if (c->codec && !c->eos_queued) {
                ssize_t ei = AMediaCodec_dequeueInputBuffer(c->codec,
                                                            MC_INPUT_TIMEOUT_US);
                if (ei == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
                    return 0;            /* backpressure: leave it in the ring */
                if (ei < 0) {
                    snprintf(c->why, sizeof(c->why),
                             "dequeueInputBuffer(EOS) error %zd", ei);
                    c->failed = 1;
                    return -1;
                }
                AMediaCodec_queueInputBuffer(c->codec, (size_t)ei, 0, 0, 0,
                                             AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
                c->eos_queued = 1;
            }
            t->flags |= ACCEL_TF_ACCEPTED;
            return 0;
        }

        /* Everything below this point is CODEC DATA.  The 32-byte transport
         * header must not reach the decoder.
         *
         * H.264 and HEVC tolerate it: an Annex-B decoder resyncs on the next
         * start code, so a few junk bytes in front cost nothing and the bug
         * stayed invisible through every H.264 test.  AV1, VP8 and VP9 have no
         * start codes and no resync - the leading 32 bytes corrupt the first
         * OBU and the decoder produces nothing at all, with no error.
         * Measured: the same IVF file decodes 30 frames natively when fed
         * directly, and zero through this path. */
        in     += sizeof(struct accel_frame_hdr);
        in_len -= sizeof(struct accel_frame_hdr);
    }

    /* A codec that has not been told its MIME cannot have been configured.
     * Sniff from the first unit and reconfigure if the guess was wrong. */
    /* A1: sniff may not override a codec the client explicitly declared.
     *
     * sniff_codec() looks for Annex-B start codes and reads a NAL header.  An
     * AV1 OBU payload can contain 00 00 01 by chance - a 4K frame has more
     * bytes and therefore more chances than a 2K one - and the byte after it
     * then reads as an H.264 or HEVC NAL type.  The result is a "different
     * codec" verdict, so the freshly built AV1 decoder was torn down and
     * rebuilt.  mc_configure() then restored codec_id from declared_codec, so
     * the rebuild is invisible in the log except as a third identical
     * configure - exactly what was measured.
     *
     * The compatibility path is kept for clients that send no DECCFG, or that
     * send ACCEL_CODEC_UNKNOWN and genuinely expect sniffing. */
    if ((!c->cfg_seen || c->declared_codec < 0) &&
        !c->csd_submitted && c->csd_len == 0) {
        int sniffed = sniff_codec(in, in_len);
        if (sniffed >= 0 && sniffed != c->codec_id) {
            /* A4: the rebuild path must never dereference a NULL codec. */
            if (c->codec) {
                /* stop() before delete(): deleting a started codec races
                 * Codec2's callback thread. */
                AMediaCodec_stop(c->codec);
                AMediaCodec_delete(c->codec);
                c->codec = NULL;
            }
            c->codec_id = sniffed;
            if (mc_configure(c, NULL, "first_unit_sniff") < 0)
                { c->failed = 1; return -1; }
        }
    }

    /* Parameter sets accumulate; they produce no picture.  Still an accepted
     * submission, so the caller releases the ring slot. */
    {
        int ps = 0, vcl = 0;
        if (getenv("TVA_MC_TRACE") &&
            nal_kinds(c->codec_id, in, in_len, &ps, &vcl) == 0)
            fprintf(stderr, "[diag][class] codec=%d len=%zu ps=%d vcl=%d -> %s\n",
                    c->codec_id, in_len, ps, vcl,
                    (ps && !vcl) ? "csd" : "data");
    }
    if (is_param_set(c->codec_id, in, in_len)) {
        if (c->csd_len + in_len <= sizeof(c->csd)) {
            memcpy(c->csd + c->csd_len, in, in_len);
            c->csd_len += in_len;
        }
        t->flags |= ACCEL_TF_ACCEPTED;
        return 0;
    }

    if (!c->csd_submitted && c->csd_len > 0) {
        if (mc_submit_csd(c) < 0) {
            /* Input buffers are full: backpressure, not an error.  Leave the
             * submission in place and report that we did not take it. */
            return 0;
        }
    }

    /* Dequeue an input buffer.  Failure here MUST be retried, never silently
     * dropped: dropping any VCL unit destroys the reference chain and every
     * following picture is corrupt.
     *
     * It happens when input buffers are full, which needs an aggressive
     * feeder: ffmpeg and Firefox keep few frames in flight and never trigger
     * it, while a browser can burst hundreds of requests.  Input exhaustion
     * is BACKPRESSURE, so wait it out; only a real error code gives up. */
    ssize_t idx = -1;
    for (int tries = 0; tries < MC_INPUT_RETRY_LIMIT; tries++) {
        idx = AMediaCodec_dequeueInputBuffer(c->codec, MC_INPUT_TIMEOUT_US);
        if (idx >= 0)
            break;
        if (idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            snprintf(c->why, sizeof(c->why), "dequeueInputBuffer error %zd", idx);
            c->failed = 1;
            return -1;
        }
        /* Return to the caller after ONE wait: it must be allowed to drain the
         * downlink meanwhile, or waiting here starves the output and the
         * codec can never free the very buffers we are waiting for. */
        return 0;
    }
    if (idx < 0)
        return 0;

    size_t cap = 0;
    uint8_t *ib = AMediaCodec_getInputBuffer(c->codec, (size_t)idx, &cap);
    if (!ib || cap < in_len) {
        AMediaCodec_queueInputBuffer(c->codec, (size_t)idx, 0, 0, 0, 0);
        snprintf(c->why, sizeof(c->why), "unit %zu exceeds input buffer %zu",
                 in_len, cap);
        c->failed = 1;
        return -1;
    }
    memcpy(ib, in, in_len);

    /* PTS is the submission identity, not a timestamp.  MediaCodec carries
     * presentationTimeUs verbatim onto the matching output frame, so the
     * consumer can pair results with submissions without knowing the
     * decoder's output order.  x1000 because the decoder quantises PTS to
     * milliseconds and sequential indices would otherwise collapse to zero. */
    AMediaCodec_queueInputBuffer(c->codec, (size_t)idx, 0, in_len,
                                 (int64_t)t->seq * 1000, 0);
    {
        /* Trace, because a decoder that accepts input and produces nothing is
         * otherwise indistinguishable from one that never got the input. */
        static int trace = -1;
        if (trace < 0)
            trace = getenv("TVA_MC_TRACE") ? 1 : 0;
        if (trace)
            fprintf(stderr, "[mc] queued seq=%llu codec=%d in_len=%zu cap=%zu\n",
                    (unsigned long long)t->seq, c->codec_id, in_len, cap);
    }
    t->flags |= ACCEL_TF_ACCEPTED;
    return 0;
}

/*
 * Collect one finished frame.  Separate from execute() on purpose: a backend
 * that manufactures frames when asked to "drain" pollutes the stream with
 * results no submission asked for, and that is indistinguishable from a
 * working pipeline in the logs.
 */
static int mc_poll_output(void *ctx, accel_task_t *t)
{
    struct mc_ctx *c = ctx;
    if (c->failed)
        return -1;
    if (c->use_reader)
        return mc_poll_output_reader(c, t);

    AMediaCodecBufferInfo info;
    ssize_t oi = AMediaCodec_dequeueOutputBuffer(c->codec, &info,
                                                 MC_OUTPUT_TIMEOUT_US);

    {
        /* Diagnostic, gated and off by default.  Distinguishes "the decoder
         * produced nothing" from "the decoder produced and we dropped it":
         * without this, a dequeue that keeps returning TRY_AGAIN_LATER is
         * indistinguishable from a result we failed to forward. */
        static int tr = -1;
        if (tr < 0)
            tr = getenv("TVA_MC_TRACE") ? 1 : 0;
        if (tr)
            fprintf(stderr, "[diag][mc-out] oi=%zd size=%d pts_us=%lld flags=0x%x\n",
                    oi, (int)info.size, (long long)info.presentationTimeUs,
                    (unsigned)info.flags);
    }

    if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        mc_apply_format(c);
        if (c->fmt_dirty)
            mc_emit_format(c, t, t->seq ? t->seq : 1);
        return 0;
    }
    if (oi == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
        return 0;                     /* with the NDK the buffer is re-fetched */
    if (oi == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
        return 0;
    if (oi < 0) {
        snprintf(c->why, sizeof(c->why), "dequeueOutputBuffer error %zd", oi);
        c->failed = 1;
        return -1;
    }

    int eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;

    /* A geometry change that never produced a FORMAT frame still owes one. */
    if (c->fmt_dirty && info.size > 0) {
        mc_emit_format(c, t, t->seq ? t->seq : 1);
        AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, 0);
        return 0;
    }

    if (info.size > 0) {
        size_t bufsize = 0;
        uint8_t *ob = AMediaCodec_getOutputBuffer(c->codec, (size_t)oi, &bufsize);
        if (ob) {
            size_t off = (size_t)info.offset;
            size_t frame_size = (size_t)info.size;
            const uint8_t *src = NULL;

            if (off <= bufsize && frame_size <= bufsize - off)
                src = ob + off;
            else
                snprintf(c->why, sizeof(c->why),
                         "bad output range off=%zu size=%zu buf=%zu",
                         off, frame_size, bufsize);

            if (src) {
                uint64_t seq = (uint64_t)(info.presentationTimeUs / 1000);

                struct accel_frame_hdr h;
                memset(&h, 0, sizeof(h));
                h.magic = ACCEL_FRAME_MAGIC;
                h.kind  = ACCEL_KIND_VIDEO;
                h.seq   = seq ? seq : 1;
                h.fence = 0;

                if (c->layout == ACCEL_LAYOUT_I420) {
                    /* Normalise to the one layout the wire promises. */
                    size_t out_len = 0;
                    uint8_t *dst = (uint8_t *)t->out + sizeof(h);
                    size_t dst_cap = t->out_cap > sizeof(h)
                                         ? t->out_cap - sizeof(h) : 0;
                    if (i420_to_nv12(c, src, frame_size, dst, dst_cap,
                                     &out_len) == 0) {
                        h.len = sizeof(h) + out_len;
                        memcpy(t->out, &h, sizeof(h));
                        t->out_len = (size_t)h.len;
                        t->flags  |= ACCEL_TF_PRODUCED;
                    } else {
                        snprintf(c->why, sizeof(c->why),
                                 "I420 normalise failed: %zu bytes, "
                                 "stride=%d slice=%d w=%d h=%d",
                                 frame_size, c->stride, c->slice_height,
                                 c->w, c->h);
                    }
                } else {
                    if (frame_size + sizeof(h) <= t->out_cap) {
                        h.len = sizeof(h) + frame_size;
                        memcpy(t->out, &h, sizeof(h));
                        memcpy((uint8_t *)t->out + sizeof(h), src, frame_size);
                        t->out_len = (size_t)h.len;
                        t->flags  |= ACCEL_TF_PRODUCED;
                    } else {
                        snprintf(c->why, sizeof(c->why),
                                 "frame %zu + hdr exceeds slot %zu",
                                 frame_size, t->out_cap);
                    }
                }
            }
        }
        AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, 0);
    } else {
        AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, 0);
    }

    if (eos) {
        /* Plain end of stream.  The reversible "drain" trick (EOS then flush
         * then re-send CSD) exists to unstick a consumer that is waiting for
         * a frame the decoder is holding, but flush DESTROYS the reference
         * chain: frames after it stay black until the next IDR.  It is a
         * picture-quality-costly operation, so the backend exposes it only as
         * an explicit request, never automatically. */
        c->eos_queued = 1;
    }
    return 0;
}

static int mc_sync(void *ctx, uint32_t timeout_ms)
{
    (void)ctx; (void)timeout_ms;
    return 0;
}

static void mc_context_destroy(void *ctx)
{
    struct mc_ctx *c = ctx;
    if (!c)
        return;
    if (c->codec) {
        /* stop() before delete() even here: on a codec that started, delete
         * alone would race Codec2's callback thread. */
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
    }
    mc_reader_destroy(c);
    free(c->conv);
    free(c);
}

static int mc_health(void) { return 0; }

static const accel_backend_ops_t backend_mediacodec = {
    .name        = "vdec.mediacodec",
    .device      = ACCEL_VDEC,
    /* A decoder is useless without input, so a session that offers no uplink
     * is refused rather than left to sit idle looking like a hang. */
    .needs_input = 1,
    .init             = mc_init,
    .context_create   = mc_context_create,
    .execute          = mc_execute,
    .poll_output      = mc_poll_output,
    .sync             = mc_sync,
    .context_destroy  = mc_context_destroy,
    .health           = mc_health,
};

int accel_register_mediacodec_backend(void);
int accel_register_mediacodec_backend(void)
{
    return accel_backend_register(&backend_mediacodec);
}
