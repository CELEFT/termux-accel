/*
 * backend_mediacodec_enc.c - venc.mediacodec: MediaCodec video ENCODER
 *
 * SPDX-License-Identifier: MIT
 *
 * Built only with HAVE_MEDIANDK=1 and registered through a weak symbol, so a
 * build without the NDK links exactly as before and the decoder and encoder
 * coexist in one daemon (they are separate devices: ACCEL_VENC vs ACCEL_VDEC).
 *
 * WHY THIS IS A SEPARATE FILE FROM THE DECODER
 *
 * The two share an async contract, not code.  A decoder is fed a bitstream and
 * may emit zero to N frames from one submission; an encoder is fed exactly one
 * raw frame and emits a bitstream, but still LATE, and its output can come back
 * out of order when B-frames are enabled.  Trying to serve both from one state
 * machine produces exactly the "which pending thing does this output belong
 * to" bug the seq field exists to prevent.
 *
 * STATUS: this backend has never produced a frame on real hardware.  Measured
 * on the target device (vivo V2352A / Android 14) inside a TMOE Debian proot:
 * AMediaCodec_createEncoderByType() / configure() abort with
 * "gralloc-mapper is missing" because that proot does not mount /vendor, so the
 * graphics mapper HAL is unreachable.  The decoder fails identically.  Both
 * need the Termux side (or a proot launched with --mount=/vendor) to be
 * verified, and until then this file is "written, not proven" - the same
 * category HANDOFF.md already uses for the decoder.
 */
#include "accel.h"
#include "tva.h"

#ifdef HAVE_MEDIANDK

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* How long one dequeue may block before we hand control back.  Encode is fed
 * one frame at a time, so a long block here would starve the downlink and the
 * client would see a stall rather than backpressure. */
#define MENC_DEQUEUE_US 10000

struct menc_ctx {
    AMediaCodec     *codec;
    int              codec_id;      /* ACCEL_CODEC_*, -1 = not configured */
    int              configured;
    int              failed;
    uint32_t         width, height;
    uint32_t         bitrate, framerate, gop_seconds;
    char             why[192];

    /* The seq of the frame currently inside the codec.  Output is matched back
     * to it through presentationTimeUs, which MediaCodec carries verbatim onto
     * the matching output buffer - so encoder reordering cannot mispair a
     * bitstream with the wrong input frame. */
    uint64_t         in_flight_seq;
    int              have_in_flight;

    uint8_t         *pad;           /* tight NV12 staging for strided input */
    size_t           pad_cap;
};

static const char *menc_mime(int codec)
{
    switch (codec) {
    case ACCEL_CODEC_H264: return "video/avc";
    case ACCEL_CODEC_HEVC: return "video/hevc";
    case ACCEL_CODEC_VP8:  return "video/x-vnd.on2.vp8";
    case ACCEL_CODEC_VP9:  return "video/x-vnd.on2.vp9";
    case ACCEL_CODEC_AV1:  return "video/av01";
    default:               return NULL;
    }
}

/* VAProfile -> the integer MediaCodec expects in AMEDIAFORMAT_KEY_PROFILE.
 *
 * Without this the encoder picks its own profile and a client that asked for
 * High silently gets Baseline - a stream that decodes everywhere and looks
 * worse everywhere, with nothing in any log to say why.  The numbers are the
 * AOSP AVCProfile and HEVCProfile enum values; the NDK header does not export
 * them, so they are written out here rather than guessed at call sites. */
static int32_t menc_mc_profile(int codec, uint32_t va_profile)
{
    if (codec == ACCEL_CODEC_H264) {
        switch (va_profile) {
        case 5:  return 1;   /* VAProfileH264Baseline            -> AVC Baseline   */
        case 6:  return 1;   /* VAProfileH264ConstrainedBaseline -> AVC Baseline   */
        case 7:  return 2;   /* VAProfileH264Main                -> AVC Main       */
        case 8:  return 8;   /* VAProfileH264High                -> AVC High       */
        default: return 0;   /* 0 = leave the choice to the codec  */
        }
    }
    if (codec == ACCEL_CODEC_HEVC) {
        switch (va_profile) {
        case 11: return 1;   /* VAProfileHEVCMain   -> HEVC Main   */
        case 12: return 2;   /* VAProfileHEVCMain10 -> HEVC Main10 */
        default: return 0;
        }
    }
    return 0;
}

static void menc_teardown(struct menc_ctx *c)
{
    if (c->codec) {
        /* stop() before delete() even on a codec that never started cleanly:
         * once createEncoderByType returned, Codec2 owns a callback thread, and
         * deleting without stopping races the mutex that thread is using.  The
         * decoder learned this the expensive way; the rule is the same here. */
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
        c->codec = NULL;
    }
    c->configured = 0;
}

/* Build the codec from a wire config.  Called on the first config unit and
 * again whenever the client sends a different one. */
static int menc_configure(struct menc_ctx *c, const struct accel_enc_cfg *cfg)
{
    const char *mime = menc_mime(cfg->codec);
    if (!mime) {
        snprintf(c->why, sizeof(c->why), "unknown codec id %u", cfg->codec);
        return -1;
    }
    if (cfg->width < 16 || cfg->height < 16 ||
        cfg->width > 8192 || cfg->height > 8192) {
        snprintf(c->why, sizeof(c->why), "implausible geometry %ux%u",
                 cfg->width, cfg->height);
        return -1;
    }

    menc_teardown(c);

    c->codec = AMediaCodec_createEncoderByType(mime);
    if (!c->codec) {
        snprintf(c->why, sizeof(c->why), "createEncoderByType(%s) failed", mime);
        return -1;
    }

    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH,  (int32_t)cfg->width);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)cfg->height);
    /* NV12 in, because that is what every VA surface in this project holds and
     * what the wire carries after normalisation.  21 is
     * COLOR_FormatYUV420SemiPlanar; the encoder input is a plain ByteBuffer, so
     * no gralloc buffer is involved on this path. */
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_BIT_RATE,
                          cfg->bitrate ? (int32_t)cfg->bitrate : 4000000);
    if (cfg->framerate)
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_FRAME_RATE, (int32_t)cfg->framerate);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL,
                          cfg->gop_seconds ? (int32_t)cfg->gop_seconds : 1);
    int32_t prof = menc_mc_profile((int)cfg->codec, cfg->profile);
    if (prof)
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_PROFILE, prof);
    if (cfg->level)
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_LEVEL, (int32_t)cfg->level);

    /* Every IDR carries SPS/PPS inline, which is what makes the output a
     * self-contained Annex-B stream.  Without it the parameter sets arrive as
     * a separate CODEC_CONFIG buffer, and a consumer that expects a packed
     * header produces an undecodable file that looks fine until someone plays
     * it.
     *
     * The key is a LITERAL on purpose: the NDK header does not export
     * AMEDIAFORMAT_KEY_PREPEND_HEADER_TO_SYNC_FRAMES (checked against NDK
     * r30-beta2's NdkMediaFormat.h), and the AOSP key string is stable and
     * public.  Same reasoning as the vendor keys the decoder documents. */
    AMediaFormat_setInt32(f, "prepend-sps-pps-to-idr-frames", 1);

    media_status_t st = AMediaCodec_configure(c->codec, f, NULL, NULL,
                                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(f);
    if (st != AMEDIA_OK) {
        snprintf(c->why, sizeof(c->why), "configure(%s %ux%u) status %d",
                 mime, cfg->width, cfg->height, (int)st);
        menc_teardown(c);
        return -1;
    }
    st = AMediaCodec_start(c->codec);
    if (st != AMEDIA_OK) {
        snprintf(c->why, sizeof(c->why), "start status %d", (int)st);
        menc_teardown(c);
        return -1;
    }

    c->codec_id   = (int)cfg->codec;
    c->width      = cfg->width;
    c->height     = cfg->height;
    c->bitrate    = cfg->bitrate;
    c->framerate  = cfg->framerate;
    c->gop_seconds = cfg->gop_seconds;
    c->configured = 1;
    c->why[0] = '\0';
    return 0;
}

/* One raw frame into the codec.  Returns 1 accepted, 0 backpressure, -1 error.
 *
 * Backpressure matters more here than in the decoder: an encoder's input queue
 * is shallow, and a client that treats "no input buffer" as a failure would
 * drop frames from the middle of a GOP. */
static int menc_feed(struct menc_ctx *c, const struct accel_enc_frame *fh,
                     const uint8_t *pixels, size_t len, uint64_t seq)
{
    size_t tight = (size_t)fh->width * (size_t)fh->height * 3 / 2;
    if (tight == 0) {
        snprintf(c->why, sizeof(c->why), "frame geometry %ux%u",
                 fh->width, fh->height);
        return -1;
    }

    ssize_t idx = AMediaCodec_dequeueInputBuffer(c->codec, MENC_DEQUEUE_US);
    if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
        return 0;                      /* backpressure, not an error */
    if (idx < 0) {
        snprintf(c->why, sizeof(c->why), "dequeueInputBuffer %zd", idx);
        return -1;
    }

    size_t cap = 0;
    uint8_t *dst = AMediaCodec_getInputBuffer(c->codec, (size_t)idx, &cap);
    if (!dst || cap < tight) {
        snprintf(c->why, sizeof(c->why), "input buffer %zu < %zu needed",
                 cap, tight);
        return -1;
    }

    /* Repack from the producer's stride into the tight NV12 the encoder
     * expects.  The producer's pitch is 64-byte aligned (this project's VA
     * surfaces) and MediaCodec's own is 128-aligned on Qualcomm; handing the
     * padding over as pixels produces a picture that is subtly skewed and
     * perfectly plausible. */
    const uint32_t sw = fh->width, sh = fh->height, ss = fh->stride;
    const size_t tight_uv = (size_t)ss * sh;
    const size_t uv_off = fh->uv_offset ? (size_t)fh->uv_offset : tight_uv;
    if (uv_off < tight_uv || uv_off + (size_t)ss * (sh / 2) > len) {
        snprintf(c->why, sizeof(c->why),
                 "frame short: len=%zu uv_off=%zu stride=%u h=%u",
                 len, uv_off, ss, sh);
        return -1;
    }
    if (ss == sw && uv_off == tight_uv) {
        if (len < tight) {
            snprintf(c->why, sizeof(c->why), "frame short: %zu < %zu", len, tight);
            return -1;
        }
        memcpy(dst, pixels, tight);
    } else {
        for (uint32_t y = 0; y < sh; y++)
            memcpy(dst + (size_t)y * sw, pixels + (size_t)y * ss, sw);
        const uint8_t *suv = pixels + uv_off;
        uint8_t *duv = dst + (size_t)sw * sh;
        for (uint32_t y = 0; y < sh / 2; y++)
            memcpy(duv + (size_t)y * sw, suv + (size_t)y * ss, sw);
    }

    /* seq travels as presentationTimeUs (microseconds) and comes back on the
     * matching output buffer, which is what makes the pairing exact even when
     * the encoder reorders.  Same trick, and the same reason, as the decoder. */
    AMediaCodec_queueInputBuffer(c->codec, (size_t)idx, 0, tight,
                                 (int64_t)seq * 1000, 0);
    c->in_flight_seq = seq;
    c->have_in_flight = 1;
    return 1;
}

/* Collect one finished bitstream into task->out.  Returns 1 if one was
 * produced, 0 if nothing is ready, -1 on error. */
static int menc_collect(struct menc_ctx *c, accel_task_t *t)
{
    for (int guard = 0; guard < 64; guard++) {
        AMediaCodecBufferInfo bi;
        ssize_t oi = AMediaCodec_dequeueOutputBuffer(c->codec, &bi, 0);
        if (oi == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
            return 0;
        if (oi == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
            oi == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
            continue;
        if (oi < 0) {
            snprintf(c->why, sizeof(c->why), "dequeueOutputBuffer %zd", oi);
            return -1;
        }

        /* A codec-config output buffer is SPS/PPS, not a picture.  It comes
         * with presentationTimeUs 0, so it used to fall back to the in-flight
         * seq and land in the coded buffer as if it were the first frame -
         * the real frame's result then had no pending entry and was dropped
         * (measured: 25 B codec-config first, 10799 B frame second, both
         * seq=2).  The IDR already carries the parameter sets inline because
         * configure asks for prepend-sps-pps-to-idr-frames, so dropping the
         * separate copy loses nothing. */
        if (bi.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
            AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, false);
            continue;
        }

        if (bi.size > 0) {
            size_t cap = 0;
            uint8_t *src = AMediaCodec_getOutputBuffer(c->codec, (size_t)oi, &cap);
            size_t off = (size_t)bi.offset, len = (size_t)bi.size;
            if (!src || off > cap || len > cap - off) {
                snprintf(c->why, sizeof(c->why),
                         "bad output range off=%zu len=%zu cap=%zu", off, len, cap);
                AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, false);
                return -1;
            }
            if (sizeof(struct accel_frame_hdr) + len > t->out_cap) {
                snprintf(c->why, sizeof(c->why),
                         "bitstream %zu + hdr exceeds slot %zu",
                         len, t->out_cap);
                AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, false);
                return -1;
            }
            uint64_t seq = (uint64_t)(bi.presentationTimeUs / 1000);
            struct accel_frame_hdr h;
            memset(&h, 0, sizeof(h));
            h.magic = ACCEL_FRAME_MAGIC;
            h.kind  = ACCEL_KIND_ENCBITS;
            h.seq   = seq ? seq : (c->have_in_flight ? c->in_flight_seq : 1);
            h.len   = sizeof(h) + len;
            h.fence = 0;
            memcpy(t->out, &h, sizeof(h));
            memcpy((uint8_t *)t->out + sizeof(h), src + off, len);
            t->out_len = (size_t)h.len;
            t->flags  |= ACCEL_TF_PRODUCED;
            if (seq && seq == c->in_flight_seq)
                c->have_in_flight = 0;
            AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, false);
            return 1;
        }
        AMediaCodec_releaseOutputBuffer(c->codec, (size_t)oi, false);
    }
    return 0;
}

/* ------------------------------------------------------------ backend ops */
static int menc_init(void) { return 0; }

static int menc_context_create(void **ctx_out, const struct accel_hello *hello)
{
    struct menc_ctx *c = calloc(1, sizeof(*c));
    if (!c)
        return -1;
    c->codec_id = -1;
    /* The codec is NOT built here: the hello carries ring geometry, not
     * bitrate or profile.  Configuration arrives as the first uplink unit. */
    (void)hello;
    *ctx_out = c;
    return 0;
}

static int menc_execute(void *ctx, accel_task_t *t)
{
    struct menc_ctx *c = ctx;
    if (c->failed)
        return -1;
    if (!t->in || t->in_len < sizeof(struct accel_frame_hdr))
        return 0;

    struct accel_frame_hdr h;
    memcpy(&h, t->in, sizeof(h));
    if (h.magic != ACCEL_FRAME_MAGIC) {
        snprintf(c->why, sizeof(c->why), "bad frame magic");
        c->failed = 1;
        return -1;
    }
    const uint8_t *body = (const uint8_t *)t->in + sizeof(h);
    size_t body_len = t->in_len > sizeof(h) ? t->in_len - sizeof(h) : 0;

    if (h.kind == ACCEL_KIND_ENCCFG) {
        if (body_len < sizeof(struct accel_enc_cfg)) {
            snprintf(c->why, sizeof(c->why), "short enc cfg (%zu)", body_len);
            c->failed = 1;
            return -1;
        }
        struct accel_enc_cfg cfg;
        memcpy(&cfg, body, sizeof(cfg));
        if (menc_configure(c, &cfg) < 0) {
            c->failed = 1;
            return -1;
        }
        t->flags |= ACCEL_TF_ACCEPTED;
        return 0;
    }

    if (h.kind != ACCEL_KIND_ENCFRAME) {
        /* Accept and drop rather than leaving it in the ring: a unit the
         * backend does not understand that is never accepted would be replayed
         * forever, which looks like a hang instead of a protocol error. */
        snprintf(c->why, sizeof(c->why), "unknown kind %u on the encode ring", h.kind);
        t->flags |= ACCEL_TF_ACCEPTED;
        return 0;
    }

    if (!c->configured) {
        snprintf(c->why, sizeof(c->why), "frame before encoder config");
        c->failed = 1;
        return -1;
    }
    if (body_len < sizeof(struct accel_enc_frame)) {
        snprintf(c->why, sizeof(c->why), "short enc frame (%zu)", body_len);
        c->failed = 1;
        return -1;
    }

    struct accel_enc_frame fh;
    memcpy(&fh, body, sizeof(fh));
    int rc = menc_feed(c, &fh, body + sizeof(fh), body_len - sizeof(fh), h.seq);
    if (rc < 0) {
        c->failed = 1;
        return -1;
    }
    if (rc == 0)
        return 0;                      /* backpressure: leave it in the ring */

    t->flags |= ACCEL_TF_ACCEPTED;
    /* Opportunistically collect: an encoder usually has the previous frame's
     * bitstream ready by the time the next one is fed, and the client gets its
     * result one submission earlier. */
    (void)menc_collect(c, t);
    return 0;
}

static int menc_poll_output(void *ctx, accel_task_t *t)
{
    struct menc_ctx *c = ctx;
    if (c->failed || !c->configured)
        return 0;
    int rc = menc_collect(c, t);
    if (rc < 0) {
        c->failed = 1;
        return -1;
    }
    return 0;
}

static int menc_sync(void *ctx, uint32_t timeout_ms)
{
    struct menc_ctx *c = ctx;
    if (!c->codec || !c->configured || timeout_ms == 0)
        return 0;
    /* Nothing to flush to hardware here: every queued input buffer is already
     * owned by the codec.  Waiting is the client's job (vaSyncSurface). */
    return 0;
}

static void menc_context_destroy(void *ctx)
{
    struct menc_ctx *c = ctx;
    if (!c)
        return;
    menc_teardown(c);
    free(c->pad);
    free(c);
}

static int menc_health(void) { return 0; }

static const accel_backend_ops_t backend_mediacodec_enc = {
    .name        = "venc.mediacodec",
    .device      = ACCEL_VENC,
    /* An encoder with nothing to encode is not a session: refuse an
     * uplink-less one instead of leaving it idle looking like a hang. */
    .needs_input = 1,
    .init             = menc_init,
    .context_create   = menc_context_create,
    .execute          = menc_execute,
    .poll_output      = menc_poll_output,
    .sync             = menc_sync,
    .context_destroy  = menc_context_destroy,
    .health           = menc_health,
};

int accel_register_mediacodec_enc_backend(void);
int accel_register_mediacodec_enc_backend(void)
{
    return accel_backend_register(&backend_mediacodec_enc);
}

#endif /* HAVE_MEDIANDK */
