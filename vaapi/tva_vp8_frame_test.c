/* VP8 frame-prefix reconstruction tests.
 *
 * The expected prefix is EXTRACTED FROM THE SAMPLE at run time: the test
 * parses the uncompressed data chunk out of every IVF frame (frame tag, key
 * frame start code and dimensions) and compares the builder's output byte for
 * byte.  The VASliceParameterBufferVP8 the builder consumes is derived from
 * the stream too, by re-running the range-coded frame-header parse that
 * ffmpeg's vp8.c performs and vaapi_vp8.c turns into macroblock_offset and
 * partition_size[0].  Nothing is hard-coded: the stream is the ground truth,
 * and a constant would still pass if the builder and the constant drifted
 * together.
 *
 * The reference range decoder follows ffmpeg's vpx_rac and the header syntax
 * of RFC 6386 9 and 19.  It was checked against ffmpeg 9.1 itself through the
 * driver: for the key frame it produces macroblock_offset 4113 and
 * partition_size[0] 1349, and for interframes 1..5 the values listed in
 * tva_vp8_frame.h - the numbers the driver actually receives.
 *
 * An optional argv[1] selects another VP8 IVF file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <va/va.h>
#include <va/va_dec_vp8.h>

#include "tva_vp8_frame.h"

static const char *k_paths[] = {
    "../testdata/vp8_640x480.ivf",
    "testdata/vp8_640x480.ivf",
};

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-28s %s%s%s\n", name, ok ? "PASS" : "FAIL",
           (detail && *detail) ? "  " : "", detail ? detail : "");
    if (!ok)
        fails++;
}

static int all_bytes(const uint8_t *p, size_t n, uint8_t v)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != v)
            return 0;
    return 1;
}

static unsigned char *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    unsigned char *b;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz <= 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    b = malloc((size_t)sz);
    if (!b) {
        fclose(f);
        return NULL;
    }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(b);
        return NULL;
    }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

/* --------------------------------------------------------------- IVF --- */
struct ivf_frame {
    const uint8_t *p;
    size_t         len;
};

struct ivf {
    unsigned        width, height;
    uint32_t        declared;
    struct ivf_frame *frames;
    size_t          count;
};

static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t le24(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | (le16(p + 2) << 16);
}

static int parse_ivf(const uint8_t *b, size_t n, struct ivf *v)
{
    memset(v, 0, sizeof *v);
    if (n < 32 || memcmp(b, "DKIF", 4) != 0 || memcmp(b + 8, "VP80", 4) != 0)
        return 0;
    /* version 0, 32-byte header */
    if (b[4] != 0 || b[5] != 0 || b[6] != 32 || b[7] != 0)
        return 0;
    v->width = le16(b + 12);
    v->height = le16(b + 14);
    v->declared = le32(b + 24);

    size_t pos = 32, cap = 0;
    while (pos + 12 <= n) {
        uint32_t sz = le32(b + pos);
        pos += 12;                              /* frame size + timestamp */
        if (sz == 0 || (size_t)sz > n - pos) {
            free(v->frames);
            v->frames = NULL;
            v->count = 0;
            return 0;
        }
        if (v->count == cap) {
            size_t nc = cap ? cap * 2 : 64;
            struct ivf_frame *nf = realloc(v->frames, nc * sizeof *nf);
            if (!nf) {
                free(v->frames);
                v->frames = NULL;
                v->count = 0;
                return 0;
            }
            v->frames = nf;
            cap = nc;
        }
        v->frames[v->count].p = b + pos;
        v->frames[v->count].len = sz;
        v->count++;
        pos += sz;
    }
    return v->count > 0;
}

/* ------------------------------------------------- VP8 header syntax --- */
/*
 * Probability-of-update tables from the VP8 syntax (RFC 6386 13.3 and 17.2).
 * They decide how many bits the header parse consumes, so the parse cannot
 * skip them.
 */
/* VP8 probability-update probabilities (part of the bitstream syntax, not
 * tunables): RFC 6386 13.3 DCT token updates, laid out as [plane][band][
 * context][token]; and 17.2 MV updates, [component][index].  Values are
 * the spec's tables, identical to ffmpeg's vp8data.c. */
static const uint8_t token_update_probs[4 * 8 * 3 * 11] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    176, 246, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    223, 241, 252, 255, 255, 255, 255, 255, 255, 255, 255,
    249, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 244, 252, 255, 255, 255, 255, 255, 255, 255, 255,
    234, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 246, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    239, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 248, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    251, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    251, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 253, 255, 254, 255, 255, 255, 255, 255, 255,
    250, 255, 254, 255, 254, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    217, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    225, 252, 241, 253, 255, 255, 254, 255, 255, 255, 255,
    234, 250, 241, 250, 253, 255, 253, 254, 255, 255, 255,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    223, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    238, 253, 254, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 248, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    249, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    247, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    252, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    250, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    186, 251, 250, 255, 255, 255, 255, 255, 255, 255, 255,
    234, 251, 244, 254, 255, 255, 255, 255, 255, 255, 255,
    251, 251, 243, 253, 254, 255, 254, 255, 255, 255, 255,
    255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    236, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    251, 253, 253, 254, 254, 255, 255, 255, 255, 255, 255,
    255, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    248, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    250, 254, 252, 254, 255, 255, 255, 255, 255, 255, 255,
    248, 254, 249, 253, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    246, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    252, 254, 251, 254, 254, 255, 255, 255, 255, 255, 255,
    255, 254, 252, 255, 255, 255, 255, 255, 255, 255, 255,
    248, 254, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 255, 254, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 251, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    245, 251, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    253, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 251, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    252, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 252, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    249, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 253, 255, 255, 255, 255, 255, 255, 255, 255,
    250, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
};
#define TOKEN_UPD(i, j, k, l) \
    token_update_probs[(((i) * 8 + (j)) * 3 + (k)) * 11 + (l)]

static const uint8_t mv_update_prob[2 * 19] = {
    237, 246, 253, 253, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 250, 250, 252, 254, 254,
    231, 243, 245, 253, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 251, 251, 254, 254, 254,
};

/* Range decoder mirroring ffmpeg's vpx_rac (libavcodec/vpx_rac.h).  The
 * 3-byte init, the renorm load condition and the low computations are kept
 * identical, because macroblock_offset is a function of the exact end state
 * of this decoder. */
struct rc {
    const uint8_t *buf;      /* slice data */
    size_t         len;      /* whole slice data, for the 2-byte refill */
    size_t         end;      /* first_part_size: c->end in ffmpeg */
    size_t         pos;      /* c->buffer - buf */
    int            high;
    int            bits;     /* stored negated */
    uint32_t       code_word;
    int            err;
};

static uint32_t rc_renorm(struct rc *c)
{
    if (c->high <= 0) {          /* only reachable on a corrupt stream */
        c->err = 1;
        c->code_word = 0;
        return 0;
    }
    int shift = 0;
    int v = c->high;
    while (v < 128) {
        v <<= 1;
        shift++;
    }
    c->high <<= shift;
    uint32_t cw = c->code_word << shift;
    c->bits += shift;
    if (c->bits >= 0 && c->pos < c->end) {
        unsigned hi = c->buf[c->pos];
        unsigned lo = (c->pos + 1 < c->len) ? c->buf[c->pos + 1] : 0;
        cw |= (uint32_t)((hi << 8) | lo) << c->bits;
        c->pos += 2;
        c->bits -= 16;
    }
    c->code_word = cw;
    return cw;
}

static int rc_get_prob(struct rc *c, unsigned prob)
{
    uint32_t cw = rc_renorm(c);
    unsigned low = 1u + (((unsigned)(c->high - 1) * prob) >> 8);
    uint32_t low_shift = (uint32_t)low << 16;
    int bit = cw >= low_shift;
    if (bit) {
        c->high -= (int)low;
        c->code_word = cw - low_shift;
    } else {
        c->high = (int)low;
        c->code_word = cw;
    }
    return bit;
}

/* vp89_rac_get(): equiprobable bit via vpx_rac_get_prob(c, 128). */
static int rc_get(struct rc *c)
{
    return rc_get_prob(c, 128);
}

static unsigned rc_get_uint(struct rc *c, int nbits)
{
    unsigned v = 0;
    while (nbits--)
        v = (v << 1) | (unsigned)rc_get(c);
    return v;
}

/* vp8_rac_get_sint() */
static int rc_get_sint(struct rc *c, int nbits)
{
    if (!rc_get(c))
        return 0;
    int v = (int)rc_get_uint(c, nbits);
    if (rc_get(c))
        v = -v;
    return v;
}

/* vp8_rac_get_nn() */
static int rc_get_nn(struct rc *c)
{
    int v = (int)rc_get_uint(c, 7) << 1;
    return v + !v;
}

static void skip_segment_info(struct rc *c)
{
    int update_map = rc_get(c);
    int update_feature = rc_get(c);
    if (update_feature) {
        (void)rc_get(c);                         /* absolute_vals */
        for (int i = 0; i < 4; i++)
            (void)rc_get_sint(c, 7);             /* base_quant */
        for (int i = 0; i < 4; i++)
            (void)rc_get_sint(c, 6);             /* filter_level */
    }
    if (update_map)
        for (int i = 0; i < 3; i++)
            if (rc_get(c))
                (void)rc_get_uint(c, 8);
}

static void skip_lf_deltas(struct rc *c)
{
    for (int i = 0; i < 4; i++)                  /* reference-frame deltas */
        if (rc_get(c)) {
            (void)rc_get_uint(c, 6);
            (void)rc_get(c);
        }
    /* MODE_I4x4(4) .. VP8_MVMODE_SPLIT(7): four mode deltas. */
    for (int i = 0; i < 4; i++)
        if (rc_get(c)) {
            (void)rc_get_uint(c, 6);
            (void)rc_get(c);
        }
}

struct vp8_frame {
    /* uncompressed data chunk */
    int      keyframe;
    unsigned version, show;
    uint32_t first_part_size;
    unsigned width, height, hscale, vscale;     /* key frames only */
    size_t   prefix_len;

    const uint8_t *slice;
    size_t         slice_len;

    /* VASliceParameterBufferVP8 as ffmpeg 9.1 computes it */
    uint32_t macroblock_offset;
    unsigned num_coeff_partitions;              /* 1, 2, 4 or 8 */
    uint32_t partition_size[9];                 /* [0] control, [1..] token */
};

static int parse_vp8_frame(const uint8_t *f, size_t n, struct vp8_frame *out)
{
    memset(out, 0, sizeof *out);
    if (n < 3)
        return 0;

    const uint32_t tag = le24(f);
    out->keyframe = !(tag & 1);
    out->version = (tag >> 1) & 7;
    out->show = (tag >> 4) & 1;
    out->first_part_size = (tag >> 5) & 0x7ffff;

    out->prefix_len = out->keyframe ? 10u : 3u;
    if (n < out->prefix_len)
        return 0;

    if (out->keyframe) {
        if (f[3] != 0x9d || f[4] != 0x01 || f[5] != 0x2a)
            return 0;
        const uint32_t w = le16(f + 6), h = le16(f + 8);
        out->width = w & 0x3fff;
        out->hscale = w >> 14;
        out->height = h & 0x3fff;
        out->vscale = h >> 14;
    }

    out->slice = f + out->prefix_len;
    out->slice_len = n - out->prefix_len;
    if (out->slice_len > 0xffffffffu)
        return 0;
    if (out->first_part_size == 0 ||
        out->first_part_size > out->slice_len || out->slice_len < 3)
        return 0;

    struct rc c;
    c.buf = out->slice;
    c.len = out->slice_len;
    c.end = out->first_part_size;
    c.pos = 3;
    c.high = 255;
    c.bits = -16;
    c.err = 0;
    c.code_word = ((uint32_t)out->slice[0] << 16) |
                  ((uint32_t)out->slice[1] << 8) | (uint32_t)out->slice[2];

    /* Frame header (RFC 6386 9, in bitstream order), as ffmpeg reads it. */
    if (out->keyframe) {
        (void)rc_get(&c);                        /* color_space */
        (void)rc_get(&c);                        /* clamping_type */
    }
    if (rc_get(&c))                              /* segmentation_enabled */
        skip_segment_info(&c);
    (void)rc_get(&c);                            /* filter_type */
    (void)rc_get_uint(&c, 6);                    /* loop_filter_level */
    (void)rc_get_uint(&c, 3);                    /* sharpness_level */
    if (rc_get(&c)) {                            /* loop_filter_adj_enable */
        if (rc_get(&c))                          /* mode_ref_lf_delta_update */
            skip_lf_deltas(&c);
    }
    const unsigned nc = 1u << rc_get_uint(&c, 2);/* token partitions: 1,2,4,8 */
    (void)rc_get_uint(&c, 7);                    /* yac_qi */
    for (int i = 0; i < 5; i++)
        (void)rc_get_sint(&c, 4);                /* quant deltas */

    if (!out->keyframe) {
        int update_golden = rc_get(&c);
        int update_altref = rc_get(&c);
        if (!update_golden)
            (void)rc_get_uint(&c, 2);
        if (!update_altref)
            (void)rc_get_uint(&c, 2);
        (void)rc_get(&c);                        /* sign_bias_golden */
        (void)rc_get(&c);                        /* sign_bias_altref */
    }
    (void)rc_get(&c);                            /* update_probabilities */
    if (!out->keyframe)
        (void)rc_get(&c);                        /* update_last */

    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++)
            for (int k = 0; k < 3; k++)
                for (int l = 0; l < 11; l++)
                    if (rc_get_prob(&c, TOKEN_UPD(i, j, k, l)))
                        (void)rc_get_uint(&c, 8);

    if (rc_get(&c))                              /* mb_no_coeff_skip */
        (void)rc_get_uint(&c, 8);

    if (!out->keyframe) {
        (void)rc_get_uint(&c, 8);                /* prob_intra */
        (void)rc_get_uint(&c, 8);                /* prob_last */
        (void)rc_get_uint(&c, 8);                /* prob_golden */
        if (rc_get(&c))
            for (int i = 0; i < 4; i++)
                (void)rc_get_uint(&c, 8);
        if (rc_get(&c))
            for (int i = 0; i < 3; i++)
                (void)rc_get_uint(&c, 8);
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 19; j++)
                if (rc_get_prob(&c, mv_update_prob[i * 19 + j]))
                    (void)rc_get_nn(&c);
    }

    if (c.err)
        return 0;
    (void)rc_renorm(&c);
    if (c.err)
        return 0;
    if (c.bits > 0)
        return 0;
    const int left = -c.bits;                    /* bits still in the coder */
    const size_t back = (size_t)(left / 8);
    if (back > c.pos)
        return 0;
    const size_t input = c.pos - back;
    const unsigned bit_count = (unsigned)(left % 8);
    /* ffmpeg: macroblock_offset = 8*(input - data) - bit_count - 8, where
     * data is the start of the slice data (offset 0 here). */
    const long long mb = 8LL * (long long)input - (long long)bit_count - 8;
    if (mb < 0 || mb > 0xffffffffLL)
        return 0;
    out->macroblock_offset = (uint32_t)mb;
    out->num_coeff_partitions = nc;

    /* Token partition sizes: num_coeff-1 table entries of 3 bytes, last
     * partition is the remainder. */
    const size_t table = 3u * (size_t)(nc - 1);
    if ((size_t)out->first_part_size + table > out->slice_len)
        return 0;
    uint64_t used = 0;
    for (unsigned i = 0; i + 1 < nc; i++) {
        const uint32_t sz = le24(out->slice + out->first_part_size + 3u * i);
        if (sz == 0)
            return 0;
        out->partition_size[i + 1] = sz;
        used += sz;
    }
    const uint64_t token_total = out->slice_len - out->first_part_size - table;
    if (used >= token_total)
        return 0;
    out->partition_size[nc] = (uint32_t)(token_total - used);
    const uint64_t consumed = ((uint64_t)out->macroblock_offset + 7) / 8;
    if (consumed >= out->first_part_size)
        return 0;
    out->partition_size[0] = (uint32_t)(out->first_part_size - consumed);
    return 1;
}

static void fill_va(const struct vp8_frame *f, unsigned ivf_w, unsigned ivf_h,
                    VAPictureParameterBufferVP8 *pic,
                    VASliceParameterBufferVP8 *slc,
                    tva_vp8_frame_extras *x)
{
    memset(pic, 0, sizeof *pic);
    memset(slc, 0, sizeof *slc);
    memset(x, 0, sizeof *x);
    pic->frame_width = f->keyframe ? f->width : ivf_w;
    pic->frame_height = f->keyframe ? f->height : ivf_h;
    pic->pic_fields.bits.key_frame = f->keyframe ? 0u : 1u;
    pic->pic_fields.bits.version = f->version;

    slc->slice_data_size = (uint32_t)f->slice_len;
    slc->slice_data_offset = 0;
    slc->slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slc->macroblock_offset = f->macroblock_offset;
    slc->num_of_partitions = (uint8_t)(f->num_coeff_partitions + 1);
    for (unsigned i = 0; i <= f->num_coeff_partitions; i++)
        slc->partition_size[i] = f->partition_size[i];

    x->show_frame = (uint8_t)f->show;
    x->horizontal_scale = f->keyframe ? (uint8_t)f->hscale : 0;
    x->vertical_scale = f->keyframe ? (uint8_t)f->vscale : 0;
}

/* ------------------------------------------------- refusal helpers --- */
static int refused_prefix(const VAPictureParameterBufferVP8 *pic,
                          const VASliceParameterBufferVP8 *slc,
                          const tva_vp8_frame_extras *x)
{
    uint8_t out[64];
    memset(out, 0xA5, sizeof out);
    size_t r = tva_vp8_build_prefix(pic, slc, x, out, sizeof out);
    return r == 0 && all_bytes(out, sizeof out, 0xA5);
}

static int refused_frame(const VAPictureParameterBufferVP8 *pic,
                         const VASliceParameterBufferVP8 *slc,
                         const tva_vp8_frame_extras *x,
                         const uint8_t *data, size_t len)
{
    uint8_t out[1024];
    memset(out, 0xA5, sizeof out);
    size_t r = tva_vp8_build_frame(pic, slc, x, data, len, out, sizeof out);
    return r == 0 && all_bytes(out, sizeof out, 0xA5);
}

/* Synthetic fixtures used only for the branches the sample does not exercise.
 * Each is built so the two first_part_size recoveries agree by construction. */
static void inter_fixture(VAPictureParameterBufferVP8 *pic,
                          VASliceParameterBufferVP8 *slc,
                          tva_vp8_frame_extras *x)
{
    memset(pic, 0, sizeof *pic);
    memset(slc, 0, sizeof *slc);
    memset(x, 0, sizeof *x);
    pic->frame_width = 640;
    pic->frame_height = 480;
    pic->pic_fields.bits.key_frame = 1;          /* inter frame */
    pic->pic_fields.bits.version = 2;
    x->show_frame = 1;
    slc->slice_data_size = 300;
    slc->slice_data_offset = 0;
    slc->slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slc->macroblock_offset = 100;                /* ceil(100/8) = 13 bytes */
    slc->num_of_partitions = 2;
    slc->partition_size[0] = 87;                 /* 100 - 13 */
    slc->partition_size[1] = 200;
}

static void key_fixture(VAPictureParameterBufferVP8 *pic,
                        VASliceParameterBufferVP8 *slc,
                        tva_vp8_frame_extras *x)
{
    memset(pic, 0, sizeof *pic);
    memset(slc, 0, sizeof *slc);
    memset(x, 0, sizeof *x);
    pic->frame_width = 1920;
    pic->frame_height = 1080;
    pic->pic_fields.bits.key_frame = 0;          /* key frame */
    pic->pic_fields.bits.version = 1;
    x->show_frame = 1;
    x->horizontal_scale = 2;
    x->vertical_scale = 3;
    slc->slice_data_size = 200;
    slc->slice_data_offset = 0;
    slc->slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slc->macroblock_offset = 0;
    slc->num_of_partitions = 2;
    slc->partition_size[0] = 50;
    slc->partition_size[1] = 150;
}

int main(int argc, char **argv)
{
    uint8_t *file = NULL;
    size_t file_len = 0;
    if (argc > 1)
        file = read_file(argv[1], &file_len);
    for (size_t k = 0; !file && k < sizeof k_paths / sizeof *k_paths; k++)
        file = read_file(k_paths[k], &file_len);
    if (!file) {
        printf("  cannot open testdata/vp8_640x480.ivf\n  RESULT: FAIL\n");
        return 1;
    }

    /* ------------------------------------------------ sample structure */
    struct ivf ivf;
    const int ivf_ok = parse_ivf(file, file_len, &ivf) == 1;
    {
        char d[192];
        if (ivf_ok)
            snprintf(d, sizeof d,
                     "VP80 %ux%u, %u declared frames, %zu parsed, %zu bytes",
                     ivf.width, ivf.height, (unsigned)ivf.declared,
                     ivf.count, file_len);
        else
            snprintf(d, sizeof d, "not a VP80 IVF (or truncated)");
        check("SAMPLE-IS-IVF-VP80", ivf_ok, d);
    }
    if (!ivf_ok) {
        free(file);
        printf("\n  RESULT: FAIL\n");
        return 1;
    }

    size_t key_count = 0, inter_count = 0;
    size_t parsed_ok = 0, prefix_ok = 0, frame_ok = 0;
    size_t first_bad_parse = 0;
    int dims_ok = 1;

    for (size_t i = 0; i < ivf.count; i++) {
        const uint8_t *fp = ivf.frames[i].p;
        const size_t fn = ivf.frames[i].len;

        struct vp8_frame f;
        if (!parse_vp8_frame(fp, fn, &f)) {
            if (!first_bad_parse)
                first_bad_parse = i + 1;
            continue;
        }
        parsed_ok++;
        if (f.keyframe)
            key_count++;
        else
            inter_count++;
        if (f.keyframe &&
            (f.width != ivf.width || f.height != ivf.height))
            dims_ok = 0;

        VAPictureParameterBufferVP8 pic;
        VASliceParameterBufferVP8 slc;
        tva_vp8_frame_extras x;
        fill_va(&f, ivf.width, ivf.height, &pic, &slc, &x);

        const size_t nparts = slc.num_of_partitions;
        uint64_t coeff_sum = 0;
        for (size_t k = 1; k < nparts; k++)
            coeff_sum += slc.partition_size[k];
        const uint64_t rel_a = (uint64_t)slc.partition_size[0] +
                               ((uint64_t)slc.macroblock_offset + 7) / 8;
        const uint64_t rel_b = (uint64_t)slc.slice_data_size -
                               3u * (nparts - 2) - coeff_sum;

        uint8_t pbuf[TVA_VP8_PREFIX_MAX + 4];
        memset(pbuf, 0xA5, sizeof pbuf);
        const size_t plen = tva_vp8_build_prefix(&pic, &slc, &x, pbuf,
                                                 sizeof pbuf);
        const int prefix_match =
            plen == f.prefix_len && memcmp(pbuf, fp, f.prefix_len) == 0;
        if (prefix_match)
            prefix_ok++;

        uint8_t *fbuf = malloc(fn);
        size_t flen = 0;
        int frame_match = 0;
        if (fbuf) {
            memset(fbuf, 0x5A, fn);
            flen = tva_vp8_build_frame(&pic, &slc, &x, f.slice, f.slice_len,
                                       fbuf, fn);
            frame_match = flen == fn && memcmp(fbuf, fp, fn) == 0;
            free(fbuf);
        }
        if (frame_match)
            frame_ok++;

        /* Detail: the first key frame and the first five inter frames.  The
         * aggregate lines below cover every frame in the file. */
        const int detail_key = f.keyframe && key_count == 1;
        const int detail_inter = !f.keyframe && inter_count <= 5;
        if (detail_key || detail_inter) {
            char name[48], d[256];
            snprintf(name, sizeof name, "FRAME%zu-RELATION-A", i);
            snprintf(d, sizeof d, "%s: %u + ceil(%u/8) = %llu (tag %u)",
                     f.keyframe ? "key" : "inter",
                     (unsigned)slc.partition_size[0],
                     (unsigned)slc.macroblock_offset,
                     (unsigned long long)rel_a,
                     (unsigned)f.first_part_size);
            check(name, rel_a == f.first_part_size, d);

            snprintf(name, sizeof name, "FRAME%zu-RELATION-B", i);
            snprintf(d, sizeof d,
                     "%u - 3*(%zu-2) - %llu = %llu (tag %u)",
                     (unsigned)slc.slice_data_size, nparts,
                     (unsigned long long)coeff_sum,
                     (unsigned long long)rel_b,
                     (unsigned)f.first_part_size);
            check(name, rel_b == f.first_part_size, d);

            snprintf(name, sizeof name, "FRAME%zu-PREFIX", i);
            snprintf(d, sizeof d, "%zu/%zu bytes%s", plen, f.prefix_len,
                     prefix_match ? "" : " differ");
            check(name, prefix_match, d);

            snprintf(name, sizeof name, "FRAME%zu-FRAME", i);
            snprintf(d, sizeof d, "%zu/%zu bytes%s", flen, fn,
                     frame_match ? "" : " differ");
            check(name, frame_match, d);
        }
    }

    char d[256];
    snprintf(d, sizeof d, "%zu/%zu frames%s", parsed_ok, ivf.count,
             parsed_ok == ivf.count ? "" : " (parse failed)");
    check("ALL-FRAMES-PARSE", parsed_ok == ivf.count, d);
    if (parsed_ok != ivf.count && first_bad_parse)
        printf("    first unparsed frame index: %zu\n", first_bad_parse - 1);
    snprintf(d, sizeof d, "%zu/%zu frames (%zu key, %zu inter)",
             prefix_ok, parsed_ok, key_count, inter_count);
    check("ALL-FRAMES-PREFIX", parsed_ok > 0 && prefix_ok == parsed_ok, d);
    snprintf(d, sizeof d, "%zu/%zu frames", frame_ok, parsed_ok);
    check("ALL-FRAMES-FRAME", parsed_ok > 0 && frame_ok == parsed_ok, d);
    check("STREAM-COVERS-KEY-AND-INTER", key_count >= 1 && inter_count >= 5,
          "at least one key frame and five inter frames");
    check("KEY-DIMS-MATCH-IVF", dims_ok, "key-frame dimensions equal the IVF header");

    /* ------------------------------------------- builder contract, failures */
    VAPictureParameterBufferVP8 pic;
    VASliceParameterBufferVP8 slc;
    tva_vp8_frame_extras x;
    uint8_t out[64];
    size_t r;

    inter_fixture(&pic, &slc, &x);
    check("REFUSE-NULL-PIC", refused_prefix(NULL, &slc, &x), "0, out untouched");
    check("REFUSE-NULL-SLICE", refused_prefix(&pic, NULL, &x), "0, out untouched");
    check("REFUSE-NULL-EXTRAS", refused_prefix(&pic, &slc, NULL), "0, out untouched");
    memset(out, 0xA5, sizeof out);
    r = tva_vp8_build_prefix(&pic, &slc, &x, NULL, sizeof out);
    check("REFUSE-NULL-OUT", r == 0, "0");
    x.show_frame = 2;
    check("REFUSE-SHOW-FRAME-2", refused_prefix(&pic, &slc, &x), "show_frame > 1");
    inter_fixture(&pic, &slc, &x);
    pic.pic_fields.bits.version = 4;
    check("REFUSE-VERSION-4", refused_prefix(&pic, &slc, &x),
          "RFC 6386 defines versions 0..3");

    key_fixture(&pic, &slc, &x);
    x.horizontal_scale = 4;
    check("REFUSE-SCALE-H4", refused_prefix(&pic, &slc, &x), "scale > 3");
    key_fixture(&pic, &slc, &x);
    x.vertical_scale = 4;
    check("REFUSE-SCALE-V4", refused_prefix(&pic, &slc, &x), "scale > 3");
    key_fixture(&pic, &slc, &x);
    pic.frame_width = 0;
    check("REFUSE-KEY-WIDTH-0", refused_prefix(&pic, &slc, &x), "width < 1");
    key_fixture(&pic, &slc, &x);
    pic.frame_width = 0x4000;
    check("REFUSE-KEY-WIDTH-16384", refused_prefix(&pic, &slc, &x),
          "width > 14 bits");
    key_fixture(&pic, &slc, &x);
    pic.frame_height = 0;
    check("REFUSE-KEY-HEIGHT-0", refused_prefix(&pic, &slc, &x), "height < 1");
    key_fixture(&pic, &slc, &x);
    pic.frame_height = 0x4000;
    check("REFUSE-KEY-HEIGHT-16384", refused_prefix(&pic, &slc, &x),
          "height > 14 bits");

    inter_fixture(&pic, &slc, &x);
    slc.num_of_partitions = 0;
    check("REFUSE-NPARTS-0", refused_prefix(&pic, &slc, &x), "not 1+{1,2,4,8}");
    inter_fixture(&pic, &slc, &x);
    slc.num_of_partitions = 1;
    check("REFUSE-NPARTS-1", refused_prefix(&pic, &slc, &x), "not 1+{1,2,4,8}");
    inter_fixture(&pic, &slc, &x);
    slc.num_of_partitions = 4;
    check("REFUSE-NPARTS-4", refused_prefix(&pic, &slc, &x), "not 1+{1,2,4,8}");
    inter_fixture(&pic, &slc, &x);
    slc.num_of_partitions = 10;
    check("REFUSE-NPARTS-10", refused_prefix(&pic, &slc, &x), "not 1+{1,2,4,8}");

    inter_fixture(&pic, &slc, &x);
    slc.slice_data_offset = 1;
    check("REFUSE-SLICE-OFFSET-1", refused_prefix(&pic, &slc, &x), "offset != 0");
    inter_fixture(&pic, &slc, &x);
    slc.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
    check("REFUSE-SLICE-FLAG-BEGIN", refused_prefix(&pic, &slc, &x),
          "not VA_SLICE_DATA_FLAG_ALL");
    inter_fixture(&pic, &slc, &x);
    slc.partition_size[0] = 0;
    slc.slice_data_size = 213;                   /* keeps both recoveries 13 */
    check("REFUSE-PART0-ZERO", refused_prefix(&pic, &slc, &x),
          "control remainder is 0");
    inter_fixture(&pic, &slc, &x);
    slc.partition_size[0] = 86;
    check("REFUSE-ROUTES-DISAGREE", refused_prefix(&pic, &slc, &x),
          "99 by header, 100 by layout");
    inter_fixture(&pic, &slc, &x);
    slc.slice_data_size = 301;
    check("REFUSE-SLICE-SIZE-DISAGREE", refused_prefix(&pic, &slc, &x),
          "100 by header, 101 by layout");
    inter_fixture(&pic, &slc, &x);
    slc.slice_data_size = 0;
    check("REFUSE-SLICE-SIZE-ZERO", refused_prefix(&pic, &slc, &x), "empty slice");
    inter_fixture(&pic, &slc, &x);
    slc.partition_size[1] = 0;
    slc.slice_data_size = 100;
    check("REFUSE-PART1-ZERO", refused_prefix(&pic, &slc, &x), "token part is 0");
    inter_fixture(&pic, &slc, &x);
    slc.macroblock_offset = 0;
    slc.partition_size[0] = 0x80000;
    slc.partition_size[1] = 1;
    slc.slice_data_size = 0x80001;
    check("REFUSE-FIRST-PART-20BIT", refused_prefix(&pic, &slc, &x),
          "first_part_size > 0x7ffff");
    inter_fixture(&pic, &slc, &x);
    slc.macroblock_offset = 0xffffffffu;
    slc.partition_size[0] = 1;
    slc.partition_size[1] = 1;
    slc.slice_data_size = 0x20000002u;
    check("REFUSE-MB-OFFSET-OVERFLOW", refused_prefix(&pic, &slc, &x),
          "macroblock_offset wrap is caught");

    /* ------------------------------------------- builder contract, success */
    inter_fixture(&pic, &slc, &x);
    r = tva_vp8_build_prefix(&pic, &slc, &x, out, sizeof out);
    check("INTER-PREFIX-3", r == 3 && out[0] == 0x95 && out[1] == 0x0c &&
          out[2] == 0x00, "tag for first_part=100 v=2 show=1 inter");

    key_fixture(&pic, &slc, &x);
    {
        static const uint8_t key_exp[10] = {
            0x52, 0x06, 0x00, 0x9d, 0x01, 0x2a, 0x80, 0x87, 0x38, 0xc4,
        };
        r = tva_vp8_build_prefix(&pic, &slc, &x, out, sizeof out);
        check("KEY-PREFIX-10", r == 10 && memcmp(out, key_exp, 10) == 0,
              "52 06 00 9d 01 2a 80 87 38 c4");
    }

    key_fixture(&pic, &slc, &x);
    pic.frame_width = 0x3fff;
    pic.frame_height = 0x3fff;
    r = tva_vp8_build_prefix(&pic, &slc, &x, out, sizeof out);
    {
        const uint32_t ww = (uint32_t)out[6] | ((uint32_t)out[7] << 8);
        const uint32_t hh = (uint32_t)out[8] | ((uint32_t)out[9] << 8);
        check("KEY-DIM-MAX", r == 10 && ww == ((2u << 14) | 0x3fffu) &&
              hh == ((3u << 14) | 0x3fffu), "14-bit max with scales");
    }

    inter_fixture(&pic, &slc, &x);
    x.show_frame = 0;
    r = tva_vp8_build_prefix(&pic, &slc, &x, out, sizeof out);
    check("INTER-SHOW-0", r == 3 && out[0] == 0x85 && out[1] == 0x0c &&
          out[2] == 0x00, "show_frame bit cleared");

    inter_fixture(&pic, &slc, &x);
    x.horizontal_scale = 3;
    x.vertical_scale = 3;
    r = tva_vp8_build_prefix(&pic, &slc, &x, out, sizeof out);
    check("INTER-SCALES-IGNORED", r == 3 && out[0] == 0x95 && out[1] == 0x0c &&
          out[2] == 0x00, "no scale field in an inter frame");

    /* 3 token partitions: size table is 3*(3-2)=3 bytes, excluded from
     * first_part_size. */
    inter_fixture(&pic, &slc, &x);
    slc.num_of_partitions = 3;
    slc.partition_size[1] = 10;
    slc.partition_size[2] = 20;
    slc.slice_data_size = 100 + 3 + 10 + 20;
    r = tva_vp8_build_prefix(&pic, &slc, &x, out, sizeof out);
    check("INTER-NPARTS-3", r == 3 && out[0] == 0x95 && out[1] == 0x0c &&
          out[2] == 0x00, "3-byte table excluded");
    {
        uint8_t data133[133], framed[136];
        for (size_t i = 0; i < sizeof data133; i++)
            data133[i] = (uint8_t)(i * 11u + 5u);
        r = tva_vp8_build_frame(&pic, &slc, &x, data133, sizeof data133,
                                framed, sizeof framed);
        check("BUILD-FRAME-NPARTS-3", r == 3 + sizeof data133 &&
              framed[0] == 0x95 && framed[1] == 0x0c && framed[2] == 0x00 &&
              memcmp(framed + 3, data133, sizeof data133) == 0,
              "prefix + 133 slice bytes");
    }

    /* 8 token partitions (the maximum): 21-byte size table. */
    inter_fixture(&pic, &slc, &x);
    slc.num_of_partitions = 9;
    for (int i = 1; i <= 8; i++)
        slc.partition_size[i] = (uint32_t)(4 + i);   /* 5..12, sum 68 */
    slc.slice_data_size = 100 + 3 * 7 + 68;
    r = tva_vp8_build_prefix(&pic, &slc, &x, out, sizeof out);
    check("INTER-NPARTS-9", r == 3 && out[0] == 0x95 && out[1] == 0x0c &&
          out[2] == 0x00, "21-byte table excluded");

    /* ------------------------------------------- build_frame contract */
    inter_fixture(&pic, &slc, &x);
    uint8_t data[300];
    for (size_t i = 0; i < sizeof data; i++)
        data[i] = (uint8_t)(i * 7u + 3u);

    memset(out, 0xA5, sizeof out);
    r = tva_vp8_build_frame(&pic, &slc, &x, NULL, sizeof data, out,
                            sizeof out);
    check("REFUSE-FRAME-NULL-DATA", r == 0 && all_bytes(out, sizeof out, 0xA5),
          "0, out untouched");
    check("REFUSE-FRAME-LEN-MISMATCH", refused_frame(&pic, &slc, &x, data,
                                                     sizeof data + 1),
          "buffer length != slice_data_size");
    check("REFUSE-FRAME-LEN-SHORT", refused_frame(&pic, &slc, &x, data,
                                                 sizeof data - 1),
          "buffer length != slice_data_size");
    check("REFUSE-FRAME-ZERO-LEN", refused_frame(&pic, &slc, &x, data, 0),
          "empty slice data");
    memset(out, 0xA5, sizeof out);
    r = tva_vp8_build_frame(&pic, &slc, &x, data, sizeof data, NULL,
                            sizeof out);
    check("REFUSE-FRAME-NULL-OUT", r == 0, "0");

    {   /* cap one short: nothing written */
        uint8_t cramped[303];
        memset(cramped, 0xA5, sizeof cramped);
        r = tva_vp8_build_frame(&pic, &slc, &x, data, sizeof data, cramped,
                                sizeof cramped - 1);
        check("REFUSE-CAP-FRAME-302", r == 0 &&
              all_bytes(cramped, sizeof cramped, 0xA5), "needs 303");
    }
    {   /* exact capacity: prefix then slice data, nothing else */
        uint8_t framed[303];
        uint8_t exp[303];
        memset(framed, 0xA5, sizeof framed);
        exp[0] = 0x95; exp[1] = 0x0c; exp[2] = 0x00;
        memcpy(exp + 3, data, sizeof data);
        r = tva_vp8_build_frame(&pic, &slc, &x, data, sizeof data, framed,
                                sizeof framed);
        check("BUILD-FRAME-303", r == 303 &&
              memcmp(framed, exp, sizeof exp) == 0, "prefix + 300 bytes");
    }
    {   /* overlapping input/output is refused, buffer unchanged */
        uint8_t buf[512], exp[512];
        memset(buf, 0xA5, sizeof buf);
        memcpy(buf, data, sizeof data);
        memcpy(exp, buf, sizeof buf);
        r = tva_vp8_build_frame(&pic, &slc, &x, buf, sizeof data, buf,
                                sizeof buf);
        check("REFUSE-FRAME-OVERLAP", r == 0 &&
              memcmp(buf, exp, sizeof buf) == 0, "in-place prefix refused");
    }

    {   /* prefix capacity one short: nothing written */
        uint8_t small[9];
        memset(small, 0xA5, sizeof small);
        key_fixture(&pic, &slc, &x);
        r = tva_vp8_build_prefix(&pic, &slc, &x, small, sizeof small);
        check("REFUSE-CAP-PREFIX-9", r == 0 &&
              all_bytes(small, sizeof small, 0xA5), "key frame needs 10");
    }

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    free(ivf.frames);
    free(file);
    return fails ? 1 : 0;
}
