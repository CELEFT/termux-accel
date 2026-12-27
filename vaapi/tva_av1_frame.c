/*
 * tva_av1_frame.c - synthesise the AV1 frame header from VA-API decode
 *                   parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * ffmpeg's VA-API AV1 decoder forwards only the tile group body (the bytes
 * after the frame header and the tile group header) to the driver.  The
 * driver used to hand that straight to MediaCodec, which has no frame header
 * and produces no frames.  This file rebuilds the OBU_FRAME payload prefix
 * that precedes the tile data, following AV1 spec 5.9.2 uncompressed_header()
 * bit for bit, then the frame_obu() byte_alignment and the tile_group_obu()
 * header.  The tile sizes and the tile data are already in the slice buffer
 * and are not written here.
 *
 * The companion tva_av1_obu.c rebuilds the sequence header.  Both take the
 * same tva_av1_seq_extras so the two headers cannot disagree about the
 * sequence-level tool switches.  See tva_av1_frame.h for the provenance of
 * every field, the deliberate don't-care choices and the refused branches.
 *
 * The bit order and the branches here were checked against every coded frame
 * of samples/real_av1_4k_60f.ivf (1 key frame + 61 inter frames, 4x1 uniform
 * tiles, 60 temporal units): the test parses each frame header out of the
 * stream, fills the VA structures, rebuilds it with this code and compares
 * the bytes.  Nothing is written from a template or a constant.
 */
#include <stdint.h>
#include <string.h>

#include <va/va.h>

#include "tva_av1_frame.h"

/* ------------------------------------------------------------------ bits */
struct bw {
    uint8_t *p;
    size_t   cap;
    size_t   bits;
    int      over;
};

static void bw_init(struct bw *w, uint8_t *p, size_t cap)
{
    w->p = p;
    w->cap = cap;
    w->bits = 0;
    w->over = 0;
}

static void bw_bit(struct bw *w, unsigned v)
{
    size_t byte = w->bits >> 3;
    if (byte >= w->cap) {
        w->over = 1;
        w->bits++;
        return;
    }
    if (w->bits & 7)
        w->p[byte] |= (uint8_t)((v & 1u) << (7 - (w->bits & 7)));
    else
        w->p[byte] = (uint8_t)((v & 1u) << 7);
    w->bits++;
}

static void bw_bits(struct bw *w, unsigned v, int n)
{
    for (int i = n - 1; i >= 0; i--)
        bw_bit(w, (v >> i) & 1u);
}

/* signed integer su(n): two's complement in n bits */
static void bw_su(struct bw *w, int v, int n)
{
    bw_bits(w, (unsigned)v & ((1u << n) - 1u), n);
}

/* f(n) values running low..high with a bit pattern of non-symmetric width;
 * the inverse of the spec's ns(n): read w-1 bits, one extra bit only for the
 * upper part. */
static unsigned floor_log2_u32(uint32_t v)
{
    unsigned n = 0;
    while (v >>= 1)
        n++;
    return n;
}

static void bw_ns(struct bw *w, unsigned n, unsigned v)
{
    /* v must be in [0, n). */
    const unsigned width = floor_log2_u32(n) + 1u;
    const unsigned m = (1u << width) - n;
    if (v < m) {
        bw_bits(w, v, (int)width - 1);
    } else {
        bw_bits(w, (v + m) >> 1, (int)width - 1);
        bw_bit(w, (v + m) & 1u);
    }
}

static void bw_align(struct bw *w)
{
    while (w->bits & 7)
        bw_bit(w, 0);
}

/* --------------------------------------------------------------- helpers */
static unsigned min_u(unsigned a, unsigned b) { return a < b ? a : b; }
static unsigned max_u(unsigned a, unsigned b) { return a > b ? a : b; }

/* tile_log2( blkSize, target ): smallest k with blkSize << k >= target */
static unsigned tile_log2(unsigned blk, unsigned target)
{
    unsigned k = 0;
    while ((blk << k) < target)
        k++;
    return k;
}

/* Number of columns/rows the uniform_tile_spacing_flag loop in tile_info()
 * produces for a given log2 count.  The syntax writes only the log2
 * increments; the count is derived from sbCols/sbRows, and a stream whose
 * count does not match the picture buffer is refused rather than forced. */
static unsigned uniform_tile_count(unsigned sbs, unsigned log2n)
{
    unsigned tile_sb = (sbs + (1u << log2n) - 1u) >> log2n;
    unsigned count = 0, start = 0;
    while (start < sbs) {
        start += tile_sb;
        count++;
    }
    return count;
}

/* ----------------------------------------------------------- tile geometry */
struct tile_geom {
    unsigned tileCols, tileRows;
    unsigned tileColsLog2, tileRowsLog2;
    unsigned tileBits;
};

/* tile_info(): write the syntax and record the geometry the tile group header
 * needs later. */
static int write_tile_info(struct bw *w,
                           const VADecPictureParameterBufferAV1 *pic,
                           const tva_av1_frame_extras *fx,
                           unsigned mi_cols, unsigned mi_rows,
                           struct tile_geom *g)
{
    const unsigned wide = pic->seq_info_fields.fields.use_128x128_superblock;
    const unsigned uniform = pic->pic_info_fields.bits.uniform_tile_spacing_flag;
    const unsigned tile_cols = pic->tile_cols;
    const unsigned tile_rows = pic->tile_rows;
    const unsigned sb_shift = wide ? 5u : 4u;
    const unsigned sb_size = sb_shift + 2u;

    if (tile_cols < 1 || tile_cols > 64 || tile_rows < 1 || tile_rows > 64)
        return 0;

    const unsigned sb_cols = wide ? ((mi_cols + 31u) >> 5)
                                  : ((mi_cols + 15u) >> 4);
    const unsigned sb_rows = wide ? ((mi_rows + 31u) >> 5)
                                  : ((mi_rows + 15u) >> 4);
    if (sb_cols == 0 || sb_rows == 0)
        return 0;

    const unsigned max_tile_width_sb = 4096u >> sb_size;
    const unsigned max_tile_area_sb = (4096u * 2304u) >> (2u * sb_size);
    const unsigned min_log2_tile_cols = tile_log2(max_tile_width_sb, sb_cols);
    const unsigned max_log2_tile_cols = tile_log2(1u, min_u(sb_cols, 64u));
    const unsigned max_log2_tile_rows = tile_log2(1u, min_u(sb_rows, 64u));
    const unsigned min_log2_tiles =
        max_u(min_log2_tile_cols,
              tile_log2(max_tile_area_sb, sb_rows * sb_cols));

    bw_bit(w, uniform);

    if (uniform) {
        unsigned chosen = 0xffffffffu;
        unsigned count = 0;

        /* The syntax only sends the log2 count; recover the log2 whose
         * derived column count is what VA reports. */
        for (unsigned k = min_log2_tile_cols; k <= max_log2_tile_cols; k++) {
            count = uniform_tile_count(sb_cols, k);
            if (count == tile_cols) {
                chosen = k;
                break;
            }
        }
        if (chosen == 0xffffffffu)
            return 0;

        for (unsigned k = min_log2_tile_cols; k < max_log2_tile_cols; k++) {
            if (k < chosen) {
                bw_bit(w, 1);
            } else {
                bw_bit(w, 0);
                break;
            }
        }
        g->tileColsLog2 = chosen;
        g->tileCols = uniform_tile_count(sb_cols, chosen);
        if (g->tileCols != tile_cols)
            return 0;

        const unsigned min_log2_tile_rows =
            (min_log2_tiles > chosen) ? (min_log2_tiles - chosen) : 0u;
        unsigned chosen_rows = 0xffffffffu;
        for (unsigned k = min_log2_tile_rows; k <= max_log2_tile_rows; k++) {
            count = uniform_tile_count(sb_rows, k);
            if (count == tile_rows) {
                chosen_rows = k;
                break;
            }
        }
        if (chosen_rows == 0xffffffffu)
            return 0;

        for (unsigned k = min_log2_tile_rows; k < max_log2_tile_rows; k++) {
            if (k < chosen_rows) {
                bw_bit(w, 1);
            } else {
                bw_bit(w, 0);
                break;
            }
        }
        g->tileRowsLog2 = chosen_rows;
        g->tileRows = uniform_tile_count(sb_rows, chosen_rows);
        if (g->tileRows != tile_rows)
            return 0;
    } else {
        unsigned start = 0, i = 0, widest = 0;

        while (start < sb_cols) {
            if (i >= tile_cols)
                return 0;
            const unsigned max_width = min_u(sb_cols - start, max_tile_width_sb);
            unsigned v;
            if (i + 1u == tile_cols) {
                /* The last tile must finish the row exactly.  VA-API says
                 * this entry may be left unspecified ("the last tile is
                 * computed"), so an unset 0 is replaced by the remainder;
                 * a non-zero value has to agree. */
                const unsigned remain = sb_cols - start;
                const unsigned arr =
                    (i < 63u) ? pic->width_in_sbs_minus_1[i] : 0u;
                v = remain - 1u;
                if (arr != 0 && arr != v)
                    return 0;
            } else {
                if (i >= 63u)
                    return 0;
                v = pic->width_in_sbs_minus_1[i];
                if (v >= max_width)
                    return 0;
                if (start + v + 1u >= sb_cols)
                    return 0;
            }
            if (v >= max_width)
                return 0;
            bw_ns(w, max_width, v);
            start += v + 1u;
            widest = max_u(widest, v + 1u);
            i++;
        }
        if (i != tile_cols)
            return 0;
        g->tileCols = i;
        g->tileColsLog2 = tile_log2(1u, i);

        const unsigned area = (min_log2_tiles > 0)
            ? ((sb_rows * sb_cols) >> (min_log2_tiles + 1u))
            : (sb_rows * sb_cols);
        const unsigned max_tile_height_sb = max_u(area / widest, 1u);

        start = 0;
        i = 0;
        while (start < sb_rows) {
            if (i >= tile_rows)
                return 0;
            const unsigned max_height =
                min_u(sb_rows - start, max_tile_height_sb);
            unsigned v;
            if (i + 1u == tile_rows) {
                const unsigned remain = sb_rows - start;
                const unsigned arr =
                    (i < 63u) ? pic->height_in_sbs_minus_1[i] : 0u;
                v = remain - 1u;
                if (arr != 0 && arr != v)
                    return 0;
            } else {
                if (i >= 63u)
                    return 0;
                v = pic->height_in_sbs_minus_1[i];
                if (v >= max_height)
                    return 0;
                if (start + v + 1u >= sb_rows)
                    return 0;
            }
            if (v >= max_height)
                return 0;
            bw_ns(w, max_height, v);
            start += v + 1u;
            i++;
        }
        if (i != tile_rows)
            return 0;
        g->tileRows = i;
        g->tileRowsLog2 = tile_log2(1u, i);
    }

    g->tileBits = g->tileColsLog2 + g->tileRowsLog2;
    if (g->tileColsLog2 > 0 || g->tileRowsLog2 > 0) {
        const unsigned ctx = pic->context_update_tile_id;
        if (g->tileBits == 0 || g->tileBits > 16)
            return 0;
        if (ctx >= (1u << g->tileBits))
            return 0;
        bw_bits(w, ctx, (int)g->tileBits);
        if (fx->tile_size_bytes_minus_1 > 3)
            return 0;
        bw_bits(w, fx->tile_size_bytes_minus_1, 2);
    } else {
        /* Not coded; the syntax infers 0 and the buffer must agree. */
        if (pic->context_update_tile_id != 0)
            return 0;
    }
    return 1;
}

/* --------------------------------------------------------------- helpers */
static int flag_ok(uint8_t v) { return v <= 1; }

static void write_delta_q(struct bw *w, int v)
{
    if (v == 0) {
        bw_bit(w, 0);
    } else {
        bw_bit(w, 1);
        bw_su(w, v, 7);
    }
}

/* get_relative_dist(): the spec's signed wrap-around distance. */
static int get_relative_dist(unsigned enable_order_hint, unsigned oh_bits,
                             unsigned a, unsigned b)
{
    if (!enable_order_hint)
        return 0;
    const int diff = (int)a - (int)b;
    const int m = 1 << (oh_bits - 1);
    return (diff & (m - 1)) - (diff & m);
}

/* skipModeAllowed from skip_mode_params().  Returns 1 when the frame header
 * codes skip_mode_present, 0 otherwise. */
static int skip_mode_allowed(const VADecPictureParameterBufferAV1 *pic,
                             const tva_av1_frame_extras *fx,
                             int is_intra, unsigned reference_select,
                             unsigned enable_order_hint, unsigned oh_bits)
{
    if (is_intra || !reference_select || !enable_order_hint)
        return 0;

    int forward_idx = -1, backward_idx = -1;
    unsigned forward_hint = 0, backward_hint = 0;

    for (unsigned i = 0; i < 7; i++) {
        const unsigned ref_hint = fx->ref_order_hint[pic->ref_frame_idx[i]];
        const int d = get_relative_dist(enable_order_hint, oh_bits,
                                        ref_hint, pic->order_hint);
        if (d < 0) {
            if (forward_idx < 0 ||
                get_relative_dist(enable_order_hint, oh_bits,
                                  ref_hint, forward_hint) > 0) {
                forward_idx = (int)i;
                forward_hint = ref_hint;
            }
        } else if (d > 0) {
            if (backward_idx < 0 ||
                get_relative_dist(enable_order_hint, oh_bits,
                                  ref_hint, backward_hint) < 0) {
                backward_idx = (int)i;
                backward_hint = ref_hint;
            }
        }
    }
    if (forward_idx < 0)
        return 0;
    if (backward_idx >= 0)
        return 1;

    int second_idx = -1;
    unsigned second_hint = 0;
    for (unsigned i = 0; i < 7; i++) {
        const unsigned ref_hint = fx->ref_order_hint[pic->ref_frame_idx[i]];
        if (get_relative_dist(enable_order_hint, oh_bits,
                              ref_hint, forward_hint) < 0) {
            if (second_idx < 0 ||
                get_relative_dist(enable_order_hint, oh_bits,
                                  ref_hint, second_hint) > 0) {
                second_idx = (int)i;
                second_hint = ref_hint;
            }
        }
    }
    return second_idx >= 0;
}

/* ------------------------------------------------------------- builder */
#define PRIMARY_REF_NONE 7u

size_t tva_av1_build_frame_header(const VADecPictureParameterBufferAV1 *pic,
                                  const tva_av1_seq_extras *seq,
                                  const tva_av1_frame_extras *fx,
                                  uint8_t *out, size_t cap)
{
    if (!pic || !seq || !fx || !out || cap == 0)
        return 0;

    /* The sequence header tva_av1_build_seq_header writes has no timing
     * info, no decoder model info, no frame ids, no reduced-still form.  A
     * frame header only lines up with that header if these hold. */
    if (pic->seq_info_fields.fields.still_picture)
        return 0;
    if (pic->seq_info_fields.fields.reserved != 0)
        return 0;
    if (pic->pic_info_fields.bits.reserved != 0)
        return 0;
    if (!flag_ok(seq->enable_superres) || !flag_ok(seq->enable_restoration) ||
        !flag_ok(seq->enable_warped_motion) ||
        !flag_ok(seq->enable_ref_frame_mvs) ||
        !flag_ok(seq->separate_uv_delta_q) ||
        !flag_ok(seq->frame_id_numbers_present_flag))
        return 0;
    if (seq->frame_id_numbers_present_flag)
        return 0;               /* current_frame_id / delta_frame_ids not in VA */
    if (seq->seq_force_screen_content_tools > 2 ||
        seq->seq_force_integer_mv > 2)
        return 0;
    if (seq->seq_force_screen_content_tools == 0 &&
        seq->seq_force_integer_mv != 2)
        return 0;

    const unsigned frame_type = pic->pic_info_fields.bits.frame_type;
    if (frame_type > 2)
        return 0;               /* SWITCH_FRAME is not modelled */
    const int is_intra = (frame_type == 0 || frame_type == 2);
    const unsigned show_frame = pic->pic_info_fields.bits.show_frame;
    const unsigned order_hint_en = pic->seq_info_fields.fields.enable_order_hint;
    if (order_hint_en && pic->order_hint_bits_minus_1 > 7)
        return 0;
    const unsigned oh_bits = order_hint_en
        ? (unsigned)pic->order_hint_bits_minus_1 + 1u : 0u;
    const unsigned num_planes = pic->seq_info_fields.fields.mono_chrome ? 1u : 3u;
    const unsigned wide_sb = pic->seq_info_fields.fields.use_128x128_superblock;
    const unsigned enable_cdef = pic->seq_info_fields.fields.enable_cdef;
    const unsigned film_grain_present =
        pic->seq_info_fields.fields.film_grain_params_present;
    const unsigned disable_cdf = pic->pic_info_fields.bits.disable_cdf_update;

    /* ---- frame size and superres ------------------------------------- */
    const uint32_t w_m1 = pic->frame_width_minus1;
    const uint32_t h_m1 = pic->frame_height_minus1;
    if (w_m1 < 1 || h_m1 < 1)
        return 0;               /* 1x1 is the all-zero buffer's fingerprint */
    unsigned frame_w = w_m1 + 1u;
    const unsigned frame_h = h_m1 + 1u;

    unsigned use_superres = pic->pic_info_fields.bits.use_superres;
    unsigned denom = pic->superres_scale_denominator;
    if (!seq->enable_superres) {
        if (use_superres)
            return 0;
        if (denom != 8)
            return 0;
        denom = 8;
    } else if (use_superres) {
        if (denom < 9 || denom > 16)
            return 0;
    } else {
        if (denom != 8)
            return 0;
        denom = 8;
    }
    const unsigned upscaled_w = frame_w;
    const unsigned coded_w = (upscaled_w * 8u + (denom / 2u)) / denom;
    if (coded_w < 1)
        return 0;
    const unsigned mi_cols = 2u * ((coded_w + 7u) >> 3);
    const unsigned mi_rows = 2u * ((frame_h + 7u) >> 3);

    /* ---- screen-content tools / integer MV --------------------------- */
    unsigned allow_sct;
    if (seq->seq_force_screen_content_tools == 2) {
        allow_sct = pic->pic_info_fields.bits.allow_screen_content_tools;
    } else {
        allow_sct = seq->seq_force_screen_content_tools;
        if (pic->pic_info_fields.bits.allow_screen_content_tools != allow_sct)
            return 0;
    }

    unsigned force_imv_bit = 0;         /* only used when that bit is coded */
    unsigned force_imv;                 /* the effective value */
    if (allow_sct) {
        if (seq->seq_force_integer_mv == 2) {
            if (is_intra) {
                /* The syntax overrides force_integer_mv to 1 for intra
                 * frames, and VA only reports the overridden value.  The
                 * coded bit is therefore a don't-care; write 0. */
                if (pic->pic_info_fields.bits.force_integer_mv != 1)
                    return 0;
                force_imv_bit = 0;
                force_imv = 1;
            } else {
                force_imv_bit = pic->pic_info_fields.bits.force_integer_mv;
                force_imv = force_imv_bit;
            }
        } else {
            force_imv = seq->seq_force_integer_mv;
            if (is_intra)
                force_imv = 1;
            if (pic->pic_info_fields.bits.force_integer_mv != force_imv)
                return 0;
        }
    } else {
        force_imv = is_intra ? 1u : 0u;
        if (pic->pic_info_fields.bits.force_integer_mv != force_imv)
            return 0;
    }

    /* allow_high_precision_mv is inferred 0 whenever force_integer_mv is 1
     * (and is never coded on intra frames). */
    if ((is_intra || force_imv) &&
        pic->pic_info_fields.bits.allow_high_precision_mv != 0)
        return 0;

    /* ---- frame type dependent header fields -------------------------- */
    const unsigned er_forced = (frame_type == 0 && show_frame) ? 1u : 0u;
    const unsigned er = er_forced
        ? 1u : (unsigned)pic->pic_info_fields.bits.error_resilient_mode;
    if (er_forced && pic->pic_info_fields.bits.error_resilient_mode != 1)
        return 0;

    unsigned showable;
    if (show_frame) {
        showable = (frame_type != 0) ? 1u : 0u;
        if (pic->pic_info_fields.bits.showable_frame != showable)
            return 0;
    } else {
        showable = pic->pic_info_fields.bits.showable_frame;
    }

    unsigned refresh;
    if (frame_type == 0 && show_frame) {
        refresh = 0xff;
    } else {
        refresh = fx->refresh_frame_flags;
    }

    if (!is_intra || refresh != 0xff) {
        /* The syntax codes ref_order_hint[0..7] here when error_resilient
         * mode and order hints are on; VA has no field for those values. */
        if (er && order_hint_en)
            return 0;
    }

    unsigned primary_ref;
    if (is_intra || er) {
        primary_ref = PRIMARY_REF_NONE;
        if (pic->primary_ref_frame != PRIMARY_REF_NONE)
            return 0;
    } else {
        primary_ref = pic->primary_ref_frame;
        if (primary_ref > 7)
            return 0;
    }

    const unsigned order_hint = pic->order_hint;
    if (oh_bits > 0 && oh_bits < 8 && order_hint >= (1u << oh_bits))
        return 0;
    if (order_hint_en) {
        for (unsigned i = 0; i < 8; i++)
            if (oh_bits < 8 && fx->ref_order_hint[i] >= (1u << oh_bits))
                return 0;
    }

    /* ---- write ------------------------------------------------------- */
    uint8_t buf[TVA_AV1_FRAME_HEADER_MAX];
    struct bw bw;
    memset(buf, 0, sizeof buf);
    bw_init(&bw, buf, sizeof buf);

    bw_bit(&bw, 0);                     /* show_existing_frame */
    bw_bits(&bw, frame_type, 2);        /* frame_type */
    bw_bit(&bw, show_frame);            /* show_frame */
    if (!show_frame)
        bw_bit(&bw, showable);          /* showable_frame */
    if (!er_forced)
        bw_bit(&bw, er);                /* error_resilient_mode */
    bw_bit(&bw, disable_cdf);           /* disable_cdf_update */
    if (seq->seq_force_screen_content_tools == 2)
        bw_bit(&bw, allow_sct);         /* allow_screen_content_tools */
    if (allow_sct && seq->seq_force_integer_mv == 2)
        bw_bit(&bw, force_imv_bit);     /* force_integer_mv */
    /* frame_id_numbers_present_flag is 0: no current_frame_id */
    bw_bit(&bw, 0);                     /* frame_size_override_flag */
    bw_bits(&bw, order_hint, (int)oh_bits);   /* order_hint */
    if (!(is_intra || er))
        bw_bits(&bw, primary_ref, 3);   /* primary_ref_frame */
    /* decoder_model_info_present_flag is 0: no buffer_removal_time */
    if (!(frame_type == 0 && show_frame))
        bw_bits(&bw, refresh, 8);       /* refresh_frame_flags */
    /* ref_order_hint[8] only appears with error_resilient inter frames,
     * which are refused above. */

    if (is_intra) {
        /* frame_size() with frame_size_override_flag = 0: the frame uses the
         * sequence maximum, which is what this builder's sequence header
         * advertises (the picture size). */
        if (seq->enable_superres)
            bw_bit(&bw, use_superres);  /* use_superres */
        if (use_superres)
            bw_bits(&bw, denom - 9u, 3);/* coded_denom */
        bw_bit(&bw, 0);                 /* render_and_frame_size_different */
        if (allow_sct && upscaled_w == coded_w)
            bw_bit(&bw, pic->pic_info_fields.bits.allow_intrabc);
    } else {
        if (order_hint_en)
            bw_bit(&bw, 0);             /* frame_refs_short_signaling */
        for (unsigned i = 0; i < 7; i++) {
            if (pic->ref_frame_idx[i] > 7)
                return 0;
            bw_bits(&bw, pic->ref_frame_idx[i], 3);
        }
        /* frame_size() + superres_params() */
        if (seq->enable_superres)
            bw_bit(&bw, use_superres);
        if (use_superres)
            bw_bits(&bw, denom - 9u, 3);
        /* render_size() */
        bw_bit(&bw, 0);                 /* render_and_frame_size_different */
        /* allow_high_precision_mv is inferred 0 when force_integer_mv is 1 */
        if (!force_imv)
            bw_bit(&bw, pic->pic_info_fields.bits.allow_high_precision_mv);
        {
            const unsigned interp = pic->interp_filter;
            if (interp > 4)
                return 0;
            if (interp == 4) {
                bw_bit(&bw, 1);         /* is_filter_switchable */
            } else {
                bw_bit(&bw, 0);
                bw_bits(&bw, interp, 2);/* interpolation_filter */
            }
        }
        bw_bit(&bw, pic->pic_info_fields.bits.is_motion_mode_switchable);
        if (er || !seq->enable_ref_frame_mvs) {
            if (pic->pic_info_fields.bits.use_ref_frame_mvs != 0)
                return 0;
        } else {
            bw_bit(&bw, pic->pic_info_fields.bits.use_ref_frame_mvs);
        }
    }

    /* disable_frame_end_update_cdf */
    if (disable_cdf) {
        if (pic->pic_info_fields.bits.disable_frame_end_update_cdf != 1)
            return 0;
    } else {
        bw_bit(&bw, pic->pic_info_fields.bits.disable_frame_end_update_cdf);
    }

    struct tile_geom tg;
    if (!write_tile_info(&bw, pic, fx, mi_cols, mi_rows, &tg))
        return 0;

    /* ---- quantization_params() --------------------------------------- */
    const unsigned base_q = pic->base_qindex;
    const int qy = pic->y_dc_delta_q;
    if (qy < -64 || qy > 63)
        return 0;
    int qudc = 0, quac = 0, qvdc = 0, qvac = 0;
    if (num_planes > 1) {
        if (pic->u_dc_delta_q < -64 || pic->u_dc_delta_q > 63 ||
            pic->u_ac_delta_q < -64 || pic->u_ac_delta_q > 63 ||
            pic->v_dc_delta_q < -64 || pic->v_dc_delta_q > 63 ||
            pic->v_ac_delta_q < -64 || pic->v_ac_delta_q > 63)
            return 0;
        qudc = pic->u_dc_delta_q;
        quac = pic->u_ac_delta_q;
        qvdc = pic->v_dc_delta_q;
        qvac = pic->v_ac_delta_q;
        if (!seq->separate_uv_delta_q && (qudc != qvdc || quac != qvac))
            return 0;
    } else {
        if (pic->u_dc_delta_q || pic->u_ac_delta_q ||
            pic->v_dc_delta_q || pic->v_ac_delta_q)
            return 0;
    }

    bw_bits(&bw, base_q, 8);            /* base_q_idx */
    write_delta_q(&bw, qy);             /* DeltaQYDc */
    if (num_planes > 1) {
        unsigned diff = 0;
        if (seq->separate_uv_delta_q) {
            diff = (qudc != qvdc || quac != qvac) ? 1u : 0u;
            bw_bit(&bw, diff);          /* diff_uv_delta */
        }
        write_delta_q(&bw, qudc);       /* DeltaQUDc */
        write_delta_q(&bw, quac);       /* DeltaQUAc */
        if (diff) {
            write_delta_q(&bw, qvdc);   /* DeltaQVDc */
            write_delta_q(&bw, qvac);   /* DeltaQVAc */
        }
    }
    {
        const unsigned using_qm = pic->qmatrix_fields.bits.using_qmatrix;
        bw_bit(&bw, using_qm);
        if (using_qm) {
            const unsigned qmy = pic->qmatrix_fields.bits.qm_y;
            const unsigned qmu = pic->qmatrix_fields.bits.qm_u;
            bw_bits(&bw, qmy, 4);
            bw_bits(&bw, qmu, 4);
            if (!seq->separate_uv_delta_q) {
                if (pic->qmatrix_fields.bits.qm_v != qmu)
                    return 0;
            } else {
                bw_bits(&bw, pic->qmatrix_fields.bits.qm_v, 4);
            }
        }
    }

    /* ---- segmentation_params() --------------------------------------- */
    const unsigned seg_en = pic->seg_info.segment_info_fields.bits.enabled;
    const unsigned seg_update_map =
        pic->seg_info.segment_info_fields.bits.update_map;
    const unsigned seg_temporal_update =
        pic->seg_info.segment_info_fields.bits.temporal_update;
    const unsigned seg_update_data =
        pic->seg_info.segment_info_fields.bits.update_data;

    if (seg_en) {
        if (primary_ref == PRIMARY_REF_NONE) {
            /* infer segmentation_update_map = 1, temporal_update = 0,
             * update_data = 1 */
            if (seg_update_map != 1 || seg_temporal_update != 0 ||
                seg_update_data != 1)
                return 0;
        } else if (!seg_update_map && seg_temporal_update != 0) {
            return 0;           /* temporal_update is only coded with map */
        }
    }
    bw_bit(&bw, seg_en);                /* segmentation_enabled */
    if (seg_en) {
        if (primary_ref != PRIMARY_REF_NONE) {
            bw_bit(&bw, seg_update_map);
            if (seg_update_map)
                bw_bit(&bw, seg_temporal_update);
            bw_bit(&bw, seg_update_data);
        }
        if (seg_update_data) {
            static const unsigned seg_bits[8] = { 8, 6, 6, 6, 6, 3, 0, 0 };
            static const unsigned seg_signed[8] = { 1, 1, 1, 1, 1, 0, 0, 0 };
            static const unsigned seg_max[8] = { 255, 63, 63, 63, 63, 7, 0, 0 };
            for (unsigned s = 0; s < 8; s++) {
                for (unsigned j = 0; j < 8; j++) {
                    const unsigned en = (pic->seg_info.feature_mask[s] >> j) & 1u;
                    bw_bit(&bw, en);
                    if (!en)
                        continue;
                    const int val = pic->seg_info.feature_data[s][j];
                    if (seg_signed[j]) {
                        if (val < -(int)seg_max[j] || val > (int)seg_max[j])
                            return 0;
                        bw_su(&bw, val, 1 + (int)seg_bits[j]);
                    } else {
                        if (val < 0 || (unsigned)val > seg_max[j])
                            return 0;
                        if (seg_bits[j] > 0)
                            bw_bits(&bw, (unsigned)val, (int)seg_bits[j]);
                    }
                }
            }
        }
    }

    /* ---- delta_q_params() / delta_lf_params() ------------------------ */
    unsigned delta_q_present = 0, delta_q_res = 0;
    if (base_q > 0) {
        delta_q_present =
            pic->mode_control_fields.bits.delta_q_present_flag;
        if (delta_q_present)
            delta_q_res = pic->mode_control_fields.bits.log2_delta_q_res;
        bw_bit(&bw, delta_q_present);
        if (delta_q_present)
            bw_bits(&bw, delta_q_res, 2);
    } else {
        if (pic->mode_control_fields.bits.delta_q_present_flag)
            return 0;
    }
    unsigned delta_lf_present = 0;
    if (delta_q_present) {
        if (!pic->pic_info_fields.bits.allow_intrabc) {
            delta_lf_present =
                pic->mode_control_fields.bits.delta_lf_present_flag;
            bw_bit(&bw, delta_lf_present);
            if (delta_lf_present) {
                bw_bits(&bw,
                        pic->mode_control_fields.bits.log2_delta_lf_res, 2);
                bw_bit(&bw, pic->mode_control_fields.bits.delta_lf_multi);
            }
        } else if (pic->mode_control_fields.bits.delta_lf_present_flag) {
            return 0;
        }
    } else if (pic->mode_control_fields.bits.delta_lf_present_flag) {
        return 0;
    }

    /* ---- CodedLossless / AllLossless --------------------------------- */
    const int deltas_zero = (qy == 0 && qudc == 0 && quac == 0 &&
                             qvdc == 0 && qvac == 0);
    int coded_lossless = 1;
    for (unsigned s = 0; s < 8; s++) {
        unsigned qindex = base_q;
        if (seg_en && (pic->seg_info.feature_mask[s] & 1u)) {
            int q = (int)base_q + (int)pic->seg_info.feature_data[s][0];
            if (q < 0)
                q = 0;
            if (q > 255)
                q = 255;
            qindex = (unsigned)q;
        }
        if (!(qindex == 0 && deltas_zero))
            coded_lossless = 0;
    }
    const int all_lossless = coded_lossless && (coded_w == upscaled_w);

    /* ---- loop_filter_params() ---------------------------------------- */
    if (coded_lossless || pic->pic_info_fields.bits.allow_intrabc) {
        /* loop_filter_level[0/1] are inferred 0, deltas take defaults. */
        if (pic->filter_level[0] || pic->filter_level[1])
            return 0;
    } else {
        const unsigned l0 = pic->filter_level[0];
        const unsigned l1 = pic->filter_level[1];
        const unsigned lu = pic->filter_level_u;
        const unsigned lv = pic->filter_level_v;
        if (l0 > 63 || l1 > 63)
            return 0;
        bw_bits(&bw, l0, 6);
        bw_bits(&bw, l1, 6);
        if (num_planes > 1) {
            if (l0 || l1) {
                if (lu > 63 || lv > 63)
                    return 0;
                bw_bits(&bw, lu, 6);
                bw_bits(&bw, lv, 6);
            } else if (lu || lv) {
                /* U/V levels are not coded when both luma levels are 0. */
                return 0;
            }
        }
        const unsigned sharp =
            pic->loop_filter_info_fields.bits.sharpness_level;
        if (sharp > 7)
            return 0;
        bw_bits(&bw, sharp, 3);
        const unsigned lf_en =
            pic->loop_filter_info_fields.bits.mode_ref_delta_enabled;
        bw_bit(&bw, lf_en);
        if (lf_en) {
            const unsigned upd =
                pic->loop_filter_info_fields.bits.mode_ref_delta_update;
            bw_bit(&bw, upd);
            if (upd) {
                /* Per-entry update bits are not carried by VA-API.  Every
                 * entry is written with its final value, which leaves the
                 * decoder in the same state the stream's updates produced. */
                for (unsigned i = 0; i < 8; i++) {
                    const int d = pic->ref_deltas[i];
                    if (d < -64 || d > 63)
                        return 0;
                    bw_bit(&bw, 1);
                    bw_su(&bw, d, 7);
                }
                for (unsigned i = 0; i < 2; i++) {
                    const int d = pic->mode_deltas[i];
                    if (d < -64 || d > 63)
                        return 0;
                    bw_bit(&bw, 1);
                    bw_su(&bw, d, 7);
                }
            }
        }
    }

    /* ---- cdef_params() ----------------------------------------------- */
    if (coded_lossless || pic->pic_info_fields.bits.allow_intrabc ||
        !enable_cdef) {
        /* cdef_bits / strengths are inferred 0, damping 3; nothing coded. */
    } else {
        const unsigned damping = pic->cdef_damping_minus_3;
        const unsigned cdef_bits = pic->cdef_bits;
        if (damping > 3 || cdef_bits > 3)
            return 0;
        bw_bits(&bw, damping, 2);
        bw_bits(&bw, cdef_bits, 2);
        const unsigned n = 1u << cdef_bits;
        for (unsigned i = 0; i < n; i++) {
            const unsigned ys = pic->cdef_y_strengths[i];
            if (ys > 63)
                return 0;
            bw_bits(&bw, (ys >> 2) & 0xfu, 4);
            bw_bits(&bw, ys & 3u, 2);
            if (num_planes > 1) {
                const unsigned us = pic->cdef_uv_strengths[i];
                if (us > 63)
                    return 0;
                bw_bits(&bw, (us >> 2) & 0xfu, 4);
                bw_bits(&bw, us & 3u, 2);
            }
        }
    }

    /* ---- lr_params() -------------------------------------------------- */
    if (all_lossless || pic->pic_info_fields.bits.allow_intrabc ||
        !seq->enable_restoration) {
        /* FrameRestorationType = RESTORE_NONE for all planes. */
    } else {
        unsigned types[3] = { 0, 0, 0 };
        const unsigned lr_types[3] = {
            pic->loop_restoration_fields.bits.yframe_restoration_type,
            pic->loop_restoration_fields.bits.cbframe_restoration_type,
            pic->loop_restoration_fields.bits.crframe_restoration_type,
        };
        for (unsigned i = 0; i < num_planes; i++) {
            /* VA holds Remap_Lr_Type[] values: RESTORE_NONE=0, WIENER=1,
             * SGRPROJ=2, SWITCHABLE=3.  The syntax element is the raw index
             * into Remap_Lr_Type[] = {NONE, SWITCHABLE, WIENER, SGRPROJ}. */
            unsigned raw;
            switch (lr_types[i]) {
            case 0: raw = 0; break;     /* RESTORE_NONE      -> NONE */
            case 3: raw = 1; break;     /* RESTORE_SWITCHABLE-> SWITCHABLE */
            case 1: raw = 2; break;     /* RESTORE_WIENER    -> WIENER */
            case 2: raw = 3; break;     /* RESTORE_SGRPROJ   -> SGRPROJ */
            default: return 0;
            }
            bw_bits(&bw, raw, 2);
            types[i] = lr_types[i];
        }
        int uses_lr = 0, uses_chroma_lr = 0;
        for (unsigned i = 0; i < num_planes; i++) {
            if (types[i] != 0) {
                uses_lr = 1;
                if (i > 0)
                    uses_chroma_lr = 1;
            }
        }
        if (uses_lr) {
            const unsigned shift =
                pic->loop_restoration_fields.bits.lr_unit_shift;
            if (wide_sb) {
                /* lr_unit_shift f(1); lr_unit_shift++ -> 1 or 2 */
                if (shift != 1 && shift != 2)
                    return 0;
                bw_bit(&bw, shift - 1u);
            } else if (shift == 0) {
                bw_bit(&bw, 0);
            } else {
                if (shift > 2)
                    return 0;
                bw_bit(&bw, 1);
                bw_bit(&bw, shift - 1u);
            }
            const unsigned uv_shift =
                pic->loop_restoration_fields.bits.lr_uv_shift;
            if (pic->seq_info_fields.fields.subsampling_x &&
                pic->seq_info_fields.fields.subsampling_y && uses_chroma_lr) {
                bw_bit(&bw, uv_shift);
            } else if (uv_shift != 0) {
                return 0;
            }
        }
    }

    /* ---- read_tx_mode() ---------------------------------------------- */
    {
        const unsigned tx_mode = pic->mode_control_fields.bits.tx_mode;
        if (coded_lossless) {
            if (tx_mode != 0)
                return 0;
        } else {
            if (tx_mode != 1 && tx_mode != 2)
                return 0;
            bw_bit(&bw, tx_mode == 2);
        }
    }

    /* ---- frame_reference_mode() -------------------------------------- */
    const unsigned reference_select =
        pic->mode_control_fields.bits.reference_select;
    if (is_intra) {
        if (reference_select != 0)
            return 0;
    } else {
        bw_bit(&bw, reference_select);
    }

    /* ---- skip_mode_params() ------------------------------------------ */
    {
        const int allowed = skip_mode_allowed(pic, fx, is_intra,
                                              reference_select,
                                              order_hint_en, oh_bits);
        const unsigned skip_present =
            pic->mode_control_fields.bits.skip_mode_present;
        if (allowed) {
            bw_bit(&bw, skip_present);
        } else if (skip_present) {
            /* Not allowed by the reference order hints, so the syntax would
             * not code the bit; a set value means the order hints supplied
             * do not match the stream. */
            return 0;
        }
    }

    /* ---- allow_warped_motion, reduced_tx_set ------------------------- */
    if (is_intra || er || !seq->enable_warped_motion) {
        if (pic->pic_info_fields.bits.allow_warped_motion != 0)
            return 0;
    } else {
        bw_bit(&bw, pic->pic_info_fields.bits.allow_warped_motion);
    }
    bw_bit(&bw, pic->mode_control_fields.bits.reduced_tx_set_used);

    /* ---- global_motion_params() -------------------------------------- */
    if (!is_intra) {
        for (unsigned ref = 1; ref <= 7; ref++) {
            /* Only IDENTITY is modelled: encoding ROTZOOM/TRANSLATION/AFFINE
             * needs PrevGmParams (the primary reference frame's saved
             * gm_params), which VA does not carry. */
            if (pic->wm[ref - 1].wmtype != VAAV1TransformationIdentity)
                return 0;
            bw_bit(&bw, 0);             /* is_global */
        }
    }

    /* ---- film_grain_params() ----------------------------------------- */
    if (film_grain_present && (show_frame || showable)) {
        const unsigned apply =
            pic->film_grain_info.film_grain_info_fields.bits.apply_grain;
        bw_bit(&bw, apply);
        if (apply) {
            /* update_grain and film_grain_params_ref_idx are not in VA. */
            return 0;
        }
    }

    /* ---- frame_obu(): byte_alignment() after frame_header_obu() ------- */
    bw_align(&bw);
    if (bw.over)
        return 0;

    /* ---- tile_group_obu() header ------------------------------------- */
    {
        const unsigned num_tiles = tg.tileCols * tg.tileRows;
        if (fx->tg_start > fx->tg_end || fx->tg_end >= num_tiles)
            return 0;
        if (num_tiles > 1) {
            const int all_tiles =
                (fx->tg_start == 0 && fx->tg_end == num_tiles - 1) ? 1 : 0;
            if (all_tiles) {
                bw_bit(&bw, 0);         /* tile_start_and_end_present_flag */
            } else {
                bw_bit(&bw, 1);
                bw_bits(&bw, fx->tg_start, (int)tg.tileBits);
                bw_bits(&bw, fx->tg_end, (int)tg.tileBits);
            }
        } else if (fx->tg_start != 0 || fx->tg_end != 0) {
            return 0;
        }
        bw_align(&bw);
    }

    if (bw.over)
        return 0;

    const size_t len = bw.bits / 8;
    if (len > cap || len > sizeof buf)
        return 0;
    memcpy(out, buf, len);
    return len;
}
