/* Exact-byte AV1 frame header tests.
 *
 * The expected bytes are parsed OUT OF THE SAMPLE at run time: every temporal
 * unit's OBU_FRAMEs are walked, each frame header is parsed with an
 * independent implementation of AV1 spec 5.9.2 (including the reference-frame
 * state needed to find the bit boundaries: refresh_frame_flags, RefOrderHint,
 * skip_mode_allowed, set_frame_refs, CodedLossless, global motion decode
 * subexp), and the VA-API picture buffer is filled from the parsed values.
 * The builder is then asked to rebuild the header and its bytes are compared
 * with the stream's, byte for byte, over the whole prefix that precedes the
 * tile data (frame header + byte alignment + tile group header + alignment).
 *
 * Nothing expected is hard-coded: the sample supplies the fields, the
 * sequence header supplies the sequence-level facts, and the code checks the
 * result against the sample's own bytes.
 *
 * The parser also validates the tile group body: tile_size_minus_1 fields
 * must walk exactly to the end of each OBU, which is what makes the frame
 * header bit boundary credible for every one of the 62 coded frames.
 *
 * An optional argv[1] selects a different IVF file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <va/va.h>

#include "tva_av1_frame.h"
#include "tva_av1_obu.h"

static const char *k_paths[] = {
    "../samples/real_av1_4k_60f.ivf",
    "samples/real_av1_4k_60f.ivf",
};

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-26s %s%s%s\n", name, ok ? "PASS" : "FAIL",
           (detail && *detail) ? "  " : "", detail ? detail : "");
    if (!ok)
        fails++;
}

static unsigned umin(unsigned a, unsigned b) { return a < b ? a : b; }
static unsigned umax(unsigned a, unsigned b) { return a > b ? a : b; }
static unsigned floor_log2_u32(uint32_t v)
{
    unsigned n = 0;
    while (v >>= 1)
        n++;
    return n;
}
static unsigned tile_log2(unsigned blk, unsigned target)
{
    unsigned k = 0;
    while ((blk << k) < target)
        k++;
    return k;
}

/* ------------------------------------------------------------ bit reader */
struct br {
    const uint8_t *p;
    size_t pos, nbits;
    int err;
};

static unsigned r_u(struct br *r, unsigned n)
{
    unsigned v = 0;
    while (n--) {
        if (r->pos >= r->nbits) {
            r->err = 1;
            return 0;
        }
        v = (v << 1) | ((r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1u);
        r->pos++;
    }
    return v;
}

static int r_su(struct br *r, unsigned n)
{
    unsigned v = r_u(r, n);
    if (v >= (1u << (n - 1)))
        return (int)v - (int)(1u << n);
    return (int)v;
}

/* ns(n): non-symmetric unsigned integer, inverse of bw_ns(). */
static unsigned r_ns(struct br *r, unsigned n)
{
    const unsigned w = floor_log2_u32(n) + 1u;
    const unsigned m = (1u << w) - n;
    unsigned v = r_u(r, w - 1u);
    if (v >= m)
        v = (v << 1) - m + r_u(r, 1);
    return v;
}

static uint32_t r_uvlc(struct br *r)
{
    unsigned z = 0;
    while (!r->err) {
        unsigned b = r_u(r, 1);
        if (r->err)
            return 0;
        if (b)
            break;
        if (++z > 31) {
            r->err = 1;
            return 0;
        }
    }
    return ((uint32_t)1 << z) - 1 + r_u(r, z);
}

static int r_align(struct br *r)
{
    while (r->pos & 7)
        if (r_u(r, 1) != 0)
            return -1;
    return r->err ? -1 : 0;
}

/* ------------------------------------------------- sequence header parser */
struct op_desc {
    unsigned idc, level, tier;
};

struct seqinfo {
    unsigned profile, still, reduced;
    unsigned timing_present;
    unsigned equal_picture_interval;
    unsigned decoder_model_info_present;
    unsigned buffer_delay_length_minus_1;
    unsigned frame_presentation_time_length_minus_1;
    unsigned initial_delay_present;
    unsigned op_cnt_minus_1;
    struct op_desc op[32];

    unsigned w_bits_minus_1, h_bits_minus_1;
    unsigned max_w_minus_1, max_h_minus_1;

    unsigned frame_ids;
    unsigned delta_id_minus_2, add_id_minus_1;

    unsigned wide_sb, filter_intra, intra_edge;
    unsigned interintra, masked, warped, dual_filter;
    unsigned order_hint, jnt_comp, ref_mvs;
    unsigned choose_sct, force_sct, choose_imv, force_imv;
    unsigned order_hint_bits_minus_1;
    unsigned superres, cdef, restoration;

    unsigned high_bitdepth, twelve_bit, bit_depth;
    unsigned mono, num_planes;
    unsigned color_desc, cp, tc, mc;
    unsigned color_range, sub_x, sub_y, csp, separate_uv;
    unsigned film_grain;
};

/* Parse exactly one OBU_SEQUENCE_HEADER (OBU header + leb128 + payload). */
static int parse_seq_obu(const uint8_t *b, size_t n, struct seqinfo *s)
{
    memset(s, 0, sizeof *s);
    if (n < 3)
        return -1;
    unsigned h = b[0];
    if ((h >> 7) || ((h >> 3) & 0xfu) != 1 || ((h >> 2) & 1u) ||
        !((h >> 1) & 1u) || (h & 1u))
        return -1;
    size_t i = 1;
    uint32_t sz = 0;
    unsigned shift = 0, groups = 0;
    for (;;) {
        if (i >= n || groups == 4)
            return -1;
        uint8_t byte = b[i++];
        groups++;
        sz |= (uint32_t)(byte & 0x7fu) << shift;
        if (!(byte & 0x80u))
            break;
        shift += 7;
    }
    if (sz == 0 || i + sz != n)
        return -1;

    struct br br = { b + i, 0, (size_t)sz * 8, 0 };

    s->profile = r_u(&br, 3);
    s->still = r_u(&br, 1);
    s->reduced = r_u(&br, 1);
    if (s->reduced)
        return -1;
    s->timing_present = r_u(&br, 1);
    if (s->timing_present) {
        (void)r_u(&br, 32);             /* num_units_in_display_tick */
        (void)r_u(&br, 32);             /* time_scale */
        s->equal_picture_interval = r_u(&br, 1);
        if (s->equal_picture_interval)
            (void)r_uvlc(&br);
        s->decoder_model_info_present = r_u(&br, 1);
        if (s->decoder_model_info_present) {
            s->buffer_delay_length_minus_1 = r_u(&br, 5);
            (void)r_u(&br, 32);         /* num_units_in_decoding_tick */
            (void)r_u(&br, 5);
            s->frame_presentation_time_length_minus_1 = r_u(&br, 5);
        }
    }
    s->initial_delay_present = r_u(&br, 1);
    s->op_cnt_minus_1 = r_u(&br, 5);
    for (unsigned k = 0; k <= s->op_cnt_minus_1 && k < 32; k++) {
        s->op[k].idc = r_u(&br, 12);
        s->op[k].level = r_u(&br, 5);
        s->op[k].tier = s->op[k].level > 7 ? r_u(&br, 1) : 0;
        if (s->decoder_model_info_present) {
            unsigned has = r_u(&br, 1);
            if (has) {
                unsigned nbits = s->buffer_delay_length_minus_1 + 1;
                (void)r_u(&br, nbits);
                (void)r_u(&br, nbits);
                (void)r_u(&br, 1);
            }
        }
        if (s->initial_delay_present) {
            unsigned has = r_u(&br, 1);
            if (has)
                (void)r_u(&br, 4);
        }
    }
    s->w_bits_minus_1 = r_u(&br, 4);
    s->h_bits_minus_1 = r_u(&br, 4);
    s->max_w_minus_1 = r_u(&br, s->w_bits_minus_1 + 1);
    s->max_h_minus_1 = r_u(&br, s->h_bits_minus_1 + 1);
    s->frame_ids = r_u(&br, 1);
    if (s->frame_ids) {
        s->delta_id_minus_2 = r_u(&br, 4);
        s->add_id_minus_1 = r_u(&br, 3);
    }
    s->wide_sb = r_u(&br, 1);
    s->filter_intra = r_u(&br, 1);
    s->intra_edge = r_u(&br, 1);
    s->interintra = r_u(&br, 1);
    s->masked = r_u(&br, 1);
    s->warped = r_u(&br, 1);
    s->dual_filter = r_u(&br, 1);
    s->order_hint = r_u(&br, 1);
    if (s->order_hint) {
        s->jnt_comp = r_u(&br, 1);
        s->ref_mvs = r_u(&br, 1);
    }
    s->choose_sct = r_u(&br, 1);
    s->force_sct = s->choose_sct ? 2 : r_u(&br, 1);
    if (s->force_sct > 0) {
        s->choose_imv = r_u(&br, 1);
        s->force_imv = s->choose_imv ? 2 : r_u(&br, 1);
    } else {
        s->force_imv = 2;
    }
    if (s->order_hint)
        s->order_hint_bits_minus_1 = r_u(&br, 3);
    s->superres = r_u(&br, 1);
    s->cdef = r_u(&br, 1);
    s->restoration = r_u(&br, 1);
    s->high_bitdepth = r_u(&br, 1);
    if (s->profile == 2 && s->high_bitdepth) {
        s->twelve_bit = r_u(&br, 1);
        s->bit_depth = s->twelve_bit ? 12 : 10;
    } else {
        s->bit_depth = s->high_bitdepth ? 10 : 8;
    }
    s->mono = (s->profile == 1) ? 0 : r_u(&br, 1);
    s->num_planes = s->mono ? 1 : 3;
    s->color_desc = r_u(&br, 1);
    if (s->color_desc) {
        s->cp = r_u(&br, 8);
        s->tc = r_u(&br, 8);
        s->mc = r_u(&br, 8);
    } else {
        s->cp = s->tc = s->mc = 2;
    }
    if (s->mono) {
        s->color_range = r_u(&br, 1);
        s->sub_x = 1;
        s->sub_y = 1;
        s->csp = 0;
        s->separate_uv = 0;
    } else {
        int special = s->cp == 1 && s->tc == 13 && s->mc == 0;
        if (special) {
            s->color_range = 1;
            s->sub_x = 0;
            s->sub_y = 0;
        } else {
            s->color_range = r_u(&br, 1);
            if (s->profile == 0) {
                s->sub_x = 1;
                s->sub_y = 1;
            } else if (s->profile == 1) {
                s->sub_x = 0;
                s->sub_y = 0;
            } else if (s->bit_depth == 12) {
                s->sub_x = r_u(&br, 1);
                s->sub_y = s->sub_x ? r_u(&br, 1) : 0;
            } else {
                s->sub_x = 1;
                s->sub_y = 0;
            }
            if (s->sub_x && s->sub_y)
                s->csp = r_u(&br, 2);
        }
        s->separate_uv = r_u(&br, 1);
    }
    s->film_grain = r_u(&br, 1);
    if (br.err)
        return -1;
    size_t remaining = br.nbits - br.pos;
    if (remaining < 1 || remaining > 8)
        return -1;
    if (r_u(&br, 1) != 1)
        return -1;
    while (br.pos < br.nbits)
        if (r_u(&br, 1) != 0)
            return -1;
    return br.err ? -1 : 0;
}

static void fill_seq_extras(tva_av1_seq_extras *x, const struct seqinfo *s)
{
    memset(x, 0, sizeof *x);
    x->seq_level_idx = (uint8_t)s->op[0].level;
    x->seq_tier = (uint8_t)s->op[0].tier;
    x->enable_superres = s->superres;
    x->enable_restoration = s->restoration;
    x->enable_warped_motion = s->warped;
    x->enable_ref_frame_mvs = s->ref_mvs;
    x->seq_force_screen_content_tools = (uint8_t)s->force_sct;
    x->seq_force_integer_mv = (uint8_t)s->force_imv;
    x->frame_id_numbers_present_flag = s->frame_ids;
    x->delta_frame_id_length_minus_2 = (uint8_t)s->delta_id_minus_2;
    x->additional_frame_id_length_minus_1 = (uint8_t)s->add_id_minus_1;
    x->color_description_present_flag = s->color_desc;
    x->color_primaries = (uint8_t)s->cp;
    x->transfer_characteristics = (uint8_t)s->tc;
    x->chroma_sample_position = (uint8_t)s->csp;
    x->separate_uv_delta_q = s->separate_uv;
}

/* ------------------------------------------------------- frame header AST */
struct fh {
    unsigned show_existing_frame, frame_to_show_map_idx;
    unsigned frame_type, is_intra;
    unsigned show_frame, showable_frame, error_resilient_mode;
    unsigned disable_cdf_update;
    unsigned allow_screen_content_tools;
    unsigned force_integer_mv_raw, force_integer_mv;
    unsigned current_frame_id;
    unsigned frame_size_override_flag;
    unsigned order_hint;
    unsigned primary_ref_frame;
    unsigned allow_high_precision_mv, use_ref_frame_mvs, allow_intrabc;
    unsigned refresh_frame_flags;
    unsigned frame_refs_short_signaling;
    unsigned ref_frame_idx[7];
    unsigned frame_width_minus_1, frame_height_minus_1;
    unsigned upscaled_width, frame_width, frame_height;
    unsigned render_width, render_height;
    unsigned render_and_frame_size_different;
    unsigned mi_cols, mi_rows;
    unsigned use_superres, superres_denom;
    unsigned interp_filter;
    unsigned is_motion_mode_switchable;
    unsigned disable_frame_end_update_cdf;
    unsigned uniform_tile_spacing_flag;
    unsigned tile_cols, tile_rows, tile_cols_log2, tile_rows_log2;
    unsigned width_in_sbs_minus_1[64], height_in_sbs_minus_1[64];
    unsigned context_update_tile_id, tile_size_bytes_minus_1, tile_size_bytes;
    unsigned base_q_idx;
    int delta_q_y_dc, delta_q_u_dc, delta_q_u_ac, delta_q_v_dc, delta_q_v_ac;
    unsigned using_qmatrix, qm_y, qm_u, qm_v;
    unsigned segmentation_enabled, seg_update_map, seg_temporal_update,
             seg_update_data;
    unsigned feature_enabled[8][8];
    int feature_value[8][8];
    unsigned delta_q_present, delta_q_res;
    unsigned delta_lf_present, delta_lf_res, delta_lf_multi;
    unsigned loop_filter_level[4];
    unsigned loop_filter_sharpness, loop_filter_delta_enabled,
             loop_filter_delta_update;
    unsigned update_ref_delta[8], update_mode_delta[2];
    int loop_filter_ref_deltas[8], loop_filter_mode_deltas[2];
    unsigned cdef_damping_minus_3, cdef_bits;
    unsigned cdef_y_pri[8], cdef_y_sec[8], cdef_uv_pri[8], cdef_uv_sec[8];
    unsigned lr_type[3], lr_enum[3], lr_unit_shift, lr_uv_shift, uses_lr;
    unsigned tx_mode;
    unsigned reference_select;
    unsigned skip_mode_allowed, skip_mode_present;
    unsigned allow_warped_motion, reduced_tx_set;
    unsigned gm_type[8];
    int32_t gm_params[8][6];
    unsigned apply_grain;
    unsigned coded_lossless, all_lossless;

    /* framing, filled by the caller after the header parse */
    size_t header_bits;
    unsigned header_bytes;
    unsigned tg_flag, tg_start, tg_end;
    unsigned num_tiles;
    size_t tile_off;
    unsigned tile_sizes[64];
};

struct fstate {
    unsigned ref_type[8];
    unsigned ref_uw[8], ref_fh[8], ref_rw[8], ref_rh[8];
    unsigned ref_oh[8];
    unsigned ref_id[8];
    int32_t saved_gm[8][8][6];          /* [slot][ref][j] */
    unsigned current_frame_id;
};

static void state_init(struct fstate *st)
{
    memset(st, 0, sizeof *st);
    for (unsigned slot = 0; slot < 8; slot++)
        for (unsigned ref = 0; ref < 8; ref++)
            for (unsigned j = 0; j < 6; j++)
                st->saved_gm[slot][ref][j] =
                    (j % 3 == 2) ? (1 << 16) : 0;
}

static int get_relative_dist(const struct seqinfo *s, unsigned a, unsigned b)
{
    if (!s->order_hint)
        return 0;
    const int diff = (int)a - (int)b;
    const int m = 1 << s->order_hint_bits_minus_1;
    return (diff & (m - 1)) - (diff & m);
}

/* set_frame_refs(): only used when the stream's frame_refs_short_signaling
 * is 1.  The sample does not, but the parser has to be able to follow a
 * stream that does. */
static void set_frame_refs(const struct seqinfo *s, const struct fstate *st,
                           unsigned last_idx, unsigned gold_idx,
                           unsigned order_hint, unsigned out_idx[7])
{
    static const unsigned ref_frame_list[5] = { 2, 3, 5, 6, 7 }; /* LAST2,LAST3,BWD,ALTREF2,ALTREF */
    unsigned used[8] = { 0 };
    for (unsigned i = 0; i < 7; i++)
        out_idx[i] = 0xffffffffu;
    out_idx[1 - 1] = last_idx;          /* LAST_FRAME - LAST_FRAME */
    out_idx[4 - 1] = gold_idx;          /* GOLDEN_FRAME - LAST_FRAME */
    used[last_idx] = 1;
    used[gold_idx] = 1;
    const int cur = 1 << (s->order_hint_bits_minus_1);
    int shifted[8];
    for (unsigned i = 0; i < 8; i++)
        shifted[i] = cur + get_relative_dist(s, st->ref_oh[i], order_hint);

    /* find_latest_backward / find_earliest_backward / find_latest_forward */
    {
        int ref = -1, latest = 0;
        for (unsigned i = 0; i < 8; i++)
            if (!used[i] && shifted[i] >= cur &&
                (ref < 0 || shifted[i] >= latest)) {
                ref = (int)i;
                latest = shifted[i];
            }
        if (ref >= 0) {
            out_idx[7 - 1] = (unsigned)ref;     /* ALTREF */
            used[ref] = 1;
        }
    }
    {
        int ref = -1, earliest = 0;
        for (unsigned i = 0; i < 8; i++)
            if (!used[i] && shifted[i] >= cur &&
                (ref < 0 || shifted[i] < earliest)) {
                ref = (int)i;
                earliest = shifted[i];
            }
        if (ref >= 0) {
            out_idx[5 - 1] = (unsigned)ref;     /* BWDREF */
            used[ref] = 1;
        }
    }
    {
        int ref = -1, earliest = 0;
        for (unsigned i = 0; i < 8; i++)
            if (!used[i] && shifted[i] >= cur &&
                (ref < 0 || shifted[i] < earliest)) {
                ref = (int)i;
                earliest = shifted[i];
            }
        if (ref >= 0) {
            out_idx[6 - 1] = (unsigned)ref;     /* ALTREF2 */
            used[ref] = 1;
        }
    }
    for (unsigned k = 0; k < 5; k++) {
        const unsigned ref_frame = ref_frame_list[k];
        const unsigned slot = ref_frame - 1;        /* index into ref_frame_idx */
        if (out_idx[slot] == 0xffffffffu) {
            int ref = -1, latest = 0;
            for (unsigned i = 0; i < 8; i++)
                if (!used[i] && shifted[i] < cur &&
                    (ref < 0 || shifted[i] >= latest)) {
                    ref = (int)i;
                    latest = shifted[i];
                }
            if (ref >= 0) {
                out_idx[slot] = (unsigned)ref;
                used[ref] = 1;
            }
        }
    }
    {
        int ref = -1, earliest = 0;
        for (unsigned i = 0; i < 8; i++)
            if (ref < 0 || shifted[i] < earliest) {
                ref = (int)i;
                earliest = shifted[i];
            }
        for (unsigned i = 0; i < 7; i++)
            if (out_idx[i] == 0xffffffffu)
                out_idx[i] = (unsigned)ref;
    }
}

static int decode_subexp(struct br *r, int num_syms)
{
    int i = 0, mk = 0, k = 3;
    for (;;) {
        const int b2 = i ? k + i - 1 : k;
        const int a = 1 << b2;
        if (num_syms <= mk + 3 * a) {
            unsigned v = r_ns(r, (unsigned)(num_syms - mk));
            return (int)v + mk;
        } else {
            unsigned more = r_u(r, 1);
            if (more) {
                i++;
                mk += a;
                if (i > 16)
                    return 0;
            } else {
                return (int)r_u(r, (unsigned)b2) + mk;
            }
        }
    }
}

static int inverse_recenter(int r, int v)
{
    if (v > 2 * r)
        return v;
    if (v & 1)
        return r - ((v + 1) >> 1);
    return r + (v >> 1);
}

static int decode_unsigned_subexp_with_ref(struct br *r, int mx, int ref)
{
    const int v = decode_subexp(r, mx);
    if ((ref << 1) <= mx)
        return inverse_recenter(ref, v);
    return mx - 1 - inverse_recenter(mx - 1 - ref, v);
}

static int decode_signed_subexp_with_ref(struct br *r, int low, int high,
                                         int ref)
{
    return decode_unsigned_subexp_with_ref(r, high - low, ref - low) + low;
}

static void read_global_param(struct br *r, int32_t gm[8][6],
                              unsigned type, unsigned ref, unsigned idx,
                              unsigned allow_high_precision_mv)
{
    unsigned abs_bits, prec_bits;
    if (idx < 2) {
        if (type == 1) { /* TRANSLATION */
            abs_bits = 9u - (allow_high_precision_mv ? 0u : 1u);
            prec_bits = 3u - (allow_high_precision_mv ? 0u : 1u);
        } else {
            abs_bits = 12;
            prec_bits = 6;
        }
    } else {
        abs_bits = 12;
        prec_bits = 15;
    }
    const unsigned prec_diff = 16u - prec_bits;
    const int round = (idx % 3 == 2) ? (1 << 16) : 0;
    const int sub = (idx % 3 == 2) ? (1 << prec_bits) : 0;
    const int mx = 1 << abs_bits;
    const int ref_v = (gm[ref][idx] >> prec_diff) - sub;
    const int v = decode_signed_subexp_with_ref(r, -mx, mx + 1, ref_v);
    gm[ref][idx] = (int32_t)((v << prec_diff) + round);
}

static int read_delta_q(struct br *r)
{
    const unsigned coded = r_u(r, 1);
    return coded ? r_su(r, 7) : 0;
}

static int parse_tile_info(struct br *r, const struct seqinfo *s,
                           struct fh *h)
{
    unsigned sb_shift, sb_size;
    if (s->wide_sb) {
        sb_shift = 5;
        sb_size = 7;
    } else {
        sb_shift = 4;
        sb_size = 6;
    }
    const unsigned sb_cols = (h->mi_cols + (s->wide_sb ? 31u : 15u)) >>
                             sb_shift;
    const unsigned sb_rows = (h->mi_rows + (s->wide_sb ? 31u : 15u)) >>
                             sb_shift;
    const unsigned max_tile_width_sb = 4096u >> sb_size;
    const unsigned max_tile_area_sb = (4096u * 2304u) >> (2u * sb_size);
    const unsigned min_log2_cols = tile_log2(max_tile_width_sb, sb_cols);
    const unsigned max_log2_cols = tile_log2(1u, umin(sb_cols, 64u));
    const unsigned max_log2_rows = tile_log2(1u, umin(sb_rows, 64u));
    const unsigned min_log2_tiles =
        umax(min_log2_cols, tile_log2(max_tile_area_sb, sb_rows * sb_cols));

    h->uniform_tile_spacing_flag = r_u(r, 1);
    unsigned cols_log2 = 0, rows_log2 = 0;
    if (h->uniform_tile_spacing_flag) {
        cols_log2 = min_log2_cols;
        while (cols_log2 < max_log2_cols) {
            unsigned inc = r_u(r, 1);
            if (inc)
                cols_log2++;
            else
                break;
        }
        const unsigned tw = (sb_cols + (1u << cols_log2) - 1u) >> cols_log2;
        unsigned cnt = 0, start = 0;
        while (start < sb_cols) {
            start += tw;
            cnt++;
        }
        h->tile_cols = cnt;
        const unsigned min_rows =
            (min_log2_tiles > cols_log2) ? (min_log2_tiles - cols_log2) : 0u;
        rows_log2 = min_rows;
        while (rows_log2 < max_log2_rows) {
            unsigned inc = r_u(r, 1);
            if (inc)
                rows_log2++;
            else
                break;
        }
        const unsigned th = (sb_rows + (1u << rows_log2) - 1u) >> rows_log2;
        cnt = 0;
        start = 0;
        while (start < sb_rows) {
            start += th;
            cnt++;
        }
        h->tile_rows = cnt;
    } else {
        unsigned widest = 0, start = 0, i = 0;
        while (start < sb_cols) {
            if (i >= 64)
                return -1;
            const unsigned max_w = umin(sb_cols - start, max_tile_width_sb);
            const unsigned v = r_ns(r, max_w);
            h->width_in_sbs_minus_1[i] = v;
            widest = umax(widest, v + 1);
            start += v + 1;
            i++;
        }
        h->tile_cols = i;
        cols_log2 = tile_log2(1u, i);
        const unsigned area = (min_log2_tiles > 0)
            ? ((sb_rows * sb_cols) >> (min_log2_tiles + 1u))
            : (sb_rows * sb_cols);
        const unsigned max_h_sb = umax(area / widest, 1u);
        start = 0;
        i = 0;
        while (start < sb_rows) {
            if (i >= 64)
                return -1;
            const unsigned max_h = umin(sb_rows - start, max_h_sb);
            const unsigned v = r_ns(r, max_h);
            h->height_in_sbs_minus_1[i] = v;
            start += v + 1;
            i++;
        }
        h->tile_rows = i;
        rows_log2 = tile_log2(1u, i);
    }
    h->tile_cols_log2 = cols_log2;
    h->tile_rows_log2 = rows_log2;
    if (cols_log2 > 0 || rows_log2 > 0) {
        h->context_update_tile_id = r_u(r, cols_log2 + rows_log2);
        h->tile_size_bytes_minus_1 = r_u(r, 2);
        h->tile_size_bytes = h->tile_size_bytes_minus_1 + 1;
    } else {
        h->context_update_tile_id = 0;
        h->tile_size_bytes = 0;
    }
    return r->err ? -1 : 0;
}

static int parse_segmentation(struct br *r, struct fh *h)
{
    static const unsigned bits[8] = { 8, 6, 6, 6, 6, 3, 0, 0 };
    static const unsigned sign[8] = { 1, 1, 1, 1, 1, 0, 0, 0 };
    static const unsigned limit[8] = { 255, 63, 63, 63, 63, 7, 0, 0 };

    h->segmentation_enabled = r_u(r, 1);
    memset(h->feature_enabled, 0, sizeof h->feature_enabled);
    memset(h->feature_value, 0, sizeof h->feature_value);
    if (h->segmentation_enabled) {
        if (h->primary_ref_frame == 7) {
            h->seg_update_map = 1;
            h->seg_temporal_update = 0;
            h->seg_update_data = 1;
        } else {
            h->seg_update_map = r_u(r, 1);
            h->seg_temporal_update = h->seg_update_map ? r_u(r, 1) : 0;
            h->seg_update_data = r_u(r, 1);
        }
        if (h->seg_update_data) {
            for (unsigned s = 0; s < 8; s++) {
                for (unsigned j = 0; j < 8; j++) {
                    unsigned en = r_u(r, 1);
                    h->feature_enabled[s][j] = en;
                    int val = 0;
                    if (en) {
                        if (sign[j]) {
                            int v = r_su(r, 1u + bits[j]);
                            if (v < -(int)limit[j])
                                v = -(int)limit[j];
                            if (v > (int)limit[j])
                                v = (int)limit[j];
                            val = v;
                        } else {
                            unsigned v = r_u(r, bits[j]);
                            if (v > limit[j])
                                v = limit[j];
                            val = (int)v;
                        }
                    }
                    h->feature_value[s][j] = val;
                }
            }
        }
    }
    return r->err ? -1 : 0;
}

static int parse_frame_header(struct br *r, const struct seqinfo *s,
                              struct fstate *st, struct fh *h)
{
    memset(h, 0, sizeof *h);
    for (unsigned ref = 0; ref < 8; ref++)
        for (unsigned j = 0; j < 6; j++)
            h->gm_params[ref][j] = (j % 3 == 2) ? (1 << 16) : 0;

    if (s->reduced || s->decoder_model_info_present)
        return -1;

    h->show_existing_frame = r_u(r, 1);
    if (h->show_existing_frame) {
        h->frame_to_show_map_idx = r_u(r, 3);
        if (s->frame_ids)
            (void)r_u(r, s->add_id_minus_1 + s->delta_id_minus_2 + 3);
        h->frame_type = st->ref_type[h->frame_to_show_map_idx];
        h->refresh_frame_flags = (h->frame_type == 0) ? 0xff : 0;
        return r->err ? -1 : 0;
    }

    h->frame_type = r_u(r, 2);
    h->is_intra = (h->frame_type == 0 || h->frame_type == 2);
    h->show_frame = r_u(r, 1);
    if (h->show_frame)
        h->showable_frame = (h->frame_type != 0);
    else
        h->showable_frame = r_u(r, 1);
    if (h->frame_type == 3 || (h->frame_type == 0 && h->show_frame))
        h->error_resilient_mode = 1;
    else
        h->error_resilient_mode = r_u(r, 1);

    if (h->frame_type == 0 && h->show_frame)
        for (unsigned i = 0; i < 8; i++)
            st->ref_oh[i] = 0;

    h->disable_cdf_update = r_u(r, 1);
    if (s->force_sct == 2)
        h->allow_screen_content_tools = r_u(r, 1);
    else
        h->allow_screen_content_tools = s->force_sct;
    if (h->allow_screen_content_tools) {
        if (s->force_imv == 2)
            h->force_integer_mv_raw = r_u(r, 1);
        else
            h->force_integer_mv_raw = s->force_imv;
    } else {
        h->force_integer_mv_raw = 0;
    }
    h->force_integer_mv = h->is_intra ? 1u : h->force_integer_mv_raw;

    if (s->frame_ids) {
        const unsigned id_len = s->add_id_minus_1 + s->delta_id_minus_2 + 3;
        h->current_frame_id = r_u(r, id_len);
        st->current_frame_id = h->current_frame_id;
    }

    if (h->frame_type == 3)
        h->frame_size_override_flag = 1;
    else
        h->frame_size_override_flag = r_u(r, 1);

    h->order_hint = r_u(r, s->order_hint ? s->order_hint_bits_minus_1 + 1 : 0);

    if (h->is_intra || h->error_resilient_mode)
        h->primary_ref_frame = 7;
    else
        h->primary_ref_frame = r_u(r, 3);

    /* decoder_model_info_present_flag is 0 in the sequence header this
     * module pairs with; no buffer_removal_time_present_flag. */

    h->allow_high_precision_mv = 0;
    h->use_ref_frame_mvs = 0;
    h->allow_intrabc = 0;

    if (h->frame_type == 3 || (h->frame_type == 0 && h->show_frame))
        h->refresh_frame_flags = 0xff;
    else
        h->refresh_frame_flags = r_u(r, 8);

    if (!h->is_intra || h->refresh_frame_flags != 0xff) {
        if (h->error_resilient_mode && s->order_hint) {
            for (unsigned i = 0; i < 8; i++)
                st->ref_oh[i] = r_u(r, s->order_hint_bits_minus_1 + 1);
        }
    }

    if (h->is_intra) {
        unsigned w_m1, h_m1;
        if (h->frame_size_override_flag) {
            w_m1 = r_u(r, s->w_bits_minus_1 + 1);
            h_m1 = r_u(r, s->h_bits_minus_1 + 1);
        } else {
            w_m1 = s->max_w_minus_1;
            h_m1 = s->max_h_minus_1;
        }
        h->frame_width_minus_1 = w_m1;
        h->frame_height_minus_1 = h_m1;
        {
            unsigned use_superres = 0, denom = 8;
            if (s->superres)
                use_superres = r_u(r, 1);
            if (use_superres)
                denom = r_u(r, 3) + 9;
            h->use_superres = use_superres;
            h->superres_denom = denom;
            h->upscaled_width = w_m1 + 1;
            h->frame_width = ((w_m1 + 1) * 8u + denom / 2u) / denom;
            h->frame_height = h_m1 + 1;
            h->mi_cols = 2u * ((h->frame_width + 7u) >> 3);
            h->mi_rows = 2u * ((h->frame_height + 7u) >> 3);
        }
        h->render_and_frame_size_different = r_u(r, 1);
        if (h->render_and_frame_size_different) {
            h->render_width = r_u(r, 16) + 1;
            h->render_height = r_u(r, 16) + 1;
        } else {
            h->render_width = h->upscaled_width;
            h->render_height = h->frame_height;
        }
        if (h->allow_screen_content_tools &&
            h->upscaled_width == h->frame_width)
            h->allow_intrabc = r_u(r, 1);
    } else {
        if (s->order_hint) {
            h->frame_refs_short_signaling = r_u(r, 1);
            if (h->frame_refs_short_signaling) {
                const unsigned last_idx = r_u(r, 3);
                const unsigned gold_idx = r_u(r, 3);
                set_frame_refs(s, st, last_idx, gold_idx, h->order_hint,
                               h->ref_frame_idx);
            }
        }
        for (unsigned i = 0; i < 7; i++) {
            if (!h->frame_refs_short_signaling)
                h->ref_frame_idx[i] = r_u(r, 3);
            if (s->frame_ids)
                (void)r_u(r, s->delta_id_minus_2 + 2);
        }
        if (h->frame_size_override_flag && !h->error_resilient_mode) {
            unsigned found = 0;
            for (unsigned i = 0; i < 7; i++) {
                if (r_u(r, 1)) {
                    const unsigned ref = h->ref_frame_idx[i];
                    h->upscaled_width = st->ref_uw[ref];
                    h->frame_width = h->upscaled_width;
                    h->frame_height = st->ref_fh[ref];
                    h->render_width = st->ref_rw[ref];
                    h->render_height = st->ref_rh[ref];
                    found = 1;
                    break;
                }
            }
            if (!found) {
                unsigned w_m1, h_m1;
                if (h->frame_size_override_flag) {
                    w_m1 = r_u(r, s->w_bits_minus_1 + 1);
                    h_m1 = r_u(r, s->h_bits_minus_1 + 1);
                } else {
                    w_m1 = s->max_w_minus_1;
                    h_m1 = s->max_h_minus_1;
                }
                h->frame_width_minus_1 = w_m1;
                h->frame_height_minus_1 = h_m1;
                {
                    unsigned use_superres = 0, denom = 8;
                    if (s->superres)
                        use_superres = r_u(r, 1);
                    if (use_superres)
                        denom = r_u(r, 3) + 9;
                    h->use_superres = use_superres;
                    h->superres_denom = denom;
                    h->upscaled_width = w_m1 + 1;
                    h->frame_width = ((w_m1 + 1) * 8u + denom / 2u) / denom;
                    h->frame_height = h_m1 + 1;
                    h->mi_cols = 2u * ((h->frame_width + 7u) >> 3);
                    h->mi_rows = 2u * ((h->frame_height + 7u) >> 3);
                }
                h->render_and_frame_size_different = r_u(r, 1);
                if (h->render_and_frame_size_different) {
                    h->render_width = r_u(r, 16) + 1;
                    h->render_height = r_u(r, 16) + 1;
                } else {
                    h->render_width = h->upscaled_width;
                    h->render_height = h->frame_height;
                }
            } else {
                unsigned use_superres = 0, denom = 8;
                if (s->superres)
                    use_superres = r_u(r, 1);
                if (use_superres)
                    denom = r_u(r, 3) + 9;
                h->use_superres = use_superres;
                h->superres_denom = denom;
                h->frame_width =
                    (h->upscaled_width * 8u + denom / 2u) / denom;
                h->mi_cols = 2u * ((h->frame_width + 7u) >> 3);
                h->mi_rows = 2u * ((h->frame_height + 7u) >> 3);
            }
        } else {
            unsigned w_m1, h_m1;
            if (h->frame_size_override_flag) {
                w_m1 = r_u(r, s->w_bits_minus_1 + 1);
                h_m1 = r_u(r, s->h_bits_minus_1 + 1);
            } else {
                w_m1 = s->max_w_minus_1;
                h_m1 = s->max_h_minus_1;
            }
            h->frame_width_minus_1 = w_m1;
            h->frame_height_minus_1 = h_m1;
            {
                unsigned use_superres = 0, denom = 8;
                if (s->superres)
                    use_superres = r_u(r, 1);
                if (use_superres)
                    denom = r_u(r, 3) + 9;
                h->use_superres = use_superres;
                h->superres_denom = denom;
                h->upscaled_width = w_m1 + 1;
                h->frame_width = ((w_m1 + 1) * 8u + denom / 2u) / denom;
                h->frame_height = h_m1 + 1;
                h->mi_cols = 2u * ((h->frame_width + 7u) >> 3);
                h->mi_rows = 2u * ((h->frame_height + 7u) >> 3);
            }
            h->render_and_frame_size_different = r_u(r, 1);
            if (h->render_and_frame_size_different) {
                h->render_width = r_u(r, 16) + 1;
                h->render_height = r_u(r, 16) + 1;
            } else {
                h->render_width = h->upscaled_width;
                h->render_height = h->frame_height;
            }
        }

        if (h->force_integer_mv_raw)
            h->allow_high_precision_mv = 0;
        else
            h->allow_high_precision_mv = r_u(r, 1);

        h->interp_filter = r_u(r, 1) ? 4u : r_u(r, 2);
        h->is_motion_mode_switchable = r_u(r, 1);
        if (h->error_resilient_mode || !s->ref_mvs)
            h->use_ref_frame_mvs = 0;
        else
            h->use_ref_frame_mvs = r_u(r, 1);
    }

    if (h->disable_cdf_update)
        h->disable_frame_end_update_cdf = 1;
    else
        h->disable_frame_end_update_cdf = r_u(r, 1);

    if (parse_tile_info(r, s, h) != 0)
        return -1;
    h->num_tiles = h->tile_cols * h->tile_rows;

    /* quantization_params() */
    h->base_q_idx = r_u(r, 8);
    h->delta_q_y_dc = read_delta_q(r);
    if (s->num_planes > 1) {
        unsigned diff = 0;
        if (s->separate_uv)
            diff = r_u(r, 1);
        h->delta_q_u_dc = read_delta_q(r);
        h->delta_q_u_ac = read_delta_q(r);
        if (diff) {
            h->delta_q_v_dc = read_delta_q(r);
            h->delta_q_v_ac = read_delta_q(r);
        } else {
            h->delta_q_v_dc = h->delta_q_u_dc;
            h->delta_q_v_ac = h->delta_q_u_ac;
        }
    }
    h->using_qmatrix = r_u(r, 1);
    if (h->using_qmatrix) {
        h->qm_y = r_u(r, 4);
        h->qm_u = r_u(r, 4);
        h->qm_v = s->separate_uv ? r_u(r, 4) : h->qm_u;
    }

    if (parse_segmentation(r, h) != 0)
        return -1;

    /* delta_q_params() */
    if (h->base_q_idx > 0) {
        h->delta_q_present = r_u(r, 1);
        if (h->delta_q_present)
            h->delta_q_res = r_u(r, 2);
    }
    /* delta_lf_params() */
    if (h->delta_q_present) {
        if (!h->allow_intrabc) {
            h->delta_lf_present = r_u(r, 1);
            if (h->delta_lf_present) {
                h->delta_lf_res = r_u(r, 2);
                h->delta_lf_multi = r_u(r, 1);
            }
        }
    }

    /* CodedLossless / AllLossless */
    {
        const int deltas_zero = h->delta_q_y_dc == 0 &&
            h->delta_q_u_dc == 0 && h->delta_q_u_ac == 0 &&
            h->delta_q_v_dc == 0 && h->delta_q_v_ac == 0;
        int coded_lossless = 1;
        for (unsigned s_id = 0; s_id < 8; s_id++) {
            unsigned qindex = h->base_q_idx;
            if (h->segmentation_enabled && h->feature_enabled[s_id][0]) {
                int q = (int)h->base_q_idx + h->feature_value[s_id][0];
                if (q < 0)
                    q = 0;
                if (q > 255)
                    q = 255;
                qindex = (unsigned)q;
            }
            if (!(qindex == 0 && deltas_zero))
                coded_lossless = 0;
        }
        h->coded_lossless = (unsigned)coded_lossless;
        h->all_lossless = (unsigned)(coded_lossless &&
                                     h->frame_width == h->upscaled_width);
    }

    /* loop_filter_params() */
    if (h->coded_lossless || h->allow_intrabc) {
        for (unsigned i = 0; i < 4; i++)
            h->loop_filter_level[i] = 0;
        for (unsigned i = 0; i < 8; i++)
            h->loop_filter_ref_deltas[i] =
                (i == 0) ? 1 : (i == 4 || i == 6 || i == 7) ? -1 : 0;
    } else {
        h->loop_filter_level[0] = r_u(r, 6);
        h->loop_filter_level[1] = r_u(r, 6);
        if (s->num_planes > 1 &&
            (h->loop_filter_level[0] || h->loop_filter_level[1])) {
            h->loop_filter_level[2] = r_u(r, 6);
            h->loop_filter_level[3] = r_u(r, 6);
        }
        h->loop_filter_sharpness = r_u(r, 3);
        h->loop_filter_delta_enabled = r_u(r, 1);
        if (h->loop_filter_delta_enabled) {
            h->loop_filter_delta_update = r_u(r, 1);
            if (h->loop_filter_delta_update) {
                for (unsigned i = 0; i < 8; i++) {
                    h->update_ref_delta[i] = r_u(r, 1);
                    if (h->update_ref_delta[i])
                        h->loop_filter_ref_deltas[i] = r_su(r, 7);
                }
                for (unsigned i = 0; i < 2; i++) {
                    h->update_mode_delta[i] = r_u(r, 1);
                    if (h->update_mode_delta[i])
                        h->loop_filter_mode_deltas[i] = r_su(r, 7);
                }
            }
        }
    }

    /* cdef_params() */
    if (!(h->coded_lossless || h->allow_intrabc || !s->cdef)) {
        h->cdef_damping_minus_3 = r_u(r, 2);
        h->cdef_bits = r_u(r, 2);
        for (unsigned i = 0; i < (1u << h->cdef_bits); i++) {
            h->cdef_y_pri[i] = r_u(r, 4);
            h->cdef_y_sec[i] = r_u(r, 2);
            if (s->num_planes > 1) {
                h->cdef_uv_pri[i] = r_u(r, 4);
                h->cdef_uv_sec[i] = r_u(r, 2);
            }
        }
    }

    /* lr_params() */
    if (!(h->all_lossless || h->allow_intrabc || !s->restoration)) {
        int uses_lr = 0, uses_chroma_lr = 0;
        static const unsigned remap[4] = { 0, 3, 1, 2 }; /* Remap_Lr_Type */
        for (unsigned i = 0; i < s->num_planes; i++) {
            const unsigned raw = r_u(r, 2);
            h->lr_type[i] = raw;
            h->lr_enum[i] = remap[raw];
            if (h->lr_enum[i] != 0) {
                uses_lr = 1;
                if (i > 0)
                    uses_chroma_lr = 1;
            }
        }
        if (uses_lr) {
            if (s->wide_sb) {
                h->lr_unit_shift = r_u(r, 1) + 1;
            } else {
                h->lr_unit_shift = r_u(r, 1);
                if (h->lr_unit_shift)
                    h->lr_unit_shift += r_u(r, 1);
            }
            if (s->sub_x && s->sub_y && uses_chroma_lr)
                h->lr_uv_shift = r_u(r, 1);
        }
        h->uses_lr = (unsigned)uses_lr;
    }

    /* read_tx_mode() */
    if (h->coded_lossless)
        h->tx_mode = 0;
    else
        h->tx_mode = r_u(r, 1) ? 2u : 1u;

    /* frame_reference_mode() */
    if (h->is_intra)
        h->reference_select = 0;
    else
        h->reference_select = r_u(r, 1);

    /* skip_mode_params() */
    if (h->is_intra || !h->reference_select || !s->order_hint) {
        h->skip_mode_allowed = 0;
    } else {
        int forward_idx = -1, backward_idx = -1;
        unsigned forward_hint = 0, backward_hint = 0;
        for (unsigned i = 0; i < 7; i++) {
            const unsigned ref_hint = st->ref_oh[h->ref_frame_idx[i]];
            const int d = get_relative_dist(s, ref_hint, h->order_hint);
            if (d < 0) {
                if (forward_idx < 0 ||
                    get_relative_dist(s, ref_hint, forward_hint) > 0) {
                    forward_idx = (int)i;
                    forward_hint = ref_hint;
                }
            } else if (d > 0) {
                if (backward_idx < 0 ||
                    get_relative_dist(s, ref_hint, backward_hint) < 0) {
                    backward_idx = (int)i;
                    backward_hint = ref_hint;
                }
            }
        }
        if (forward_idx < 0) {
            h->skip_mode_allowed = 0;
        } else if (backward_idx >= 0) {
            h->skip_mode_allowed = 1;
        } else {
            int second_idx = -1;
            unsigned second_hint = 0;
            for (unsigned i = 0; i < 7; i++) {
                const unsigned ref_hint = st->ref_oh[h->ref_frame_idx[i]];
                if (get_relative_dist(s, ref_hint, forward_hint) < 0) {
                    if (second_idx < 0 ||
                        get_relative_dist(s, ref_hint, second_hint) > 0) {
                        second_idx = (int)i;
                        second_hint = ref_hint;
                    }
                }
            }
            h->skip_mode_allowed = second_idx >= 0;
        }
    }
    if (h->skip_mode_allowed)
        h->skip_mode_present = r_u(r, 1);

    /* allow_warped_motion, reduced_tx_set */
    if (h->is_intra || h->error_resilient_mode || !s->warped)
        h->allow_warped_motion = 0;
    else
        h->allow_warped_motion = r_u(r, 1);
    h->reduced_tx_set = r_u(r, 1);

    /* global_motion_params() */
    if (!h->is_intra) {
        int32_t prev_gm[8][6];
        if (h->primary_ref_frame == 7) {
            for (unsigned ref = 0; ref < 8; ref++)
                for (unsigned j = 0; j < 6; j++)
                    prev_gm[ref][j] = (j % 3 == 2) ? (1 << 16) : 0;
        } else {
            memcpy(prev_gm, st->saved_gm[h->ref_frame_idx[h->primary_ref_frame]],
                   sizeof prev_gm);
        }
        for (unsigned ref = 1; ref <= 7; ref++) {
            unsigned type = 0;
            if (r_u(r, 1)) {
                if (r_u(r, 1)) {
                    type = 2;               /* ROTZOOM */
                } else {
                    type = r_u(r, 1) ? 1u : 3u; /* TRANSLATION or AFFINE */
                }
            }
            h->gm_type[ref] = type;
            if (type >= 2) {
                read_global_param(r, h->gm_params, type, ref, 2,
                                  h->allow_high_precision_mv);
                read_global_param(r, h->gm_params, type, ref, 3,
                                  h->allow_high_precision_mv);
                if (type == 3) {
                    read_global_param(r, h->gm_params, type, ref, 4,
                                      h->allow_high_precision_mv);
                    read_global_param(r, h->gm_params, type, ref, 5,
                                      h->allow_high_precision_mv);
                } else {
                    h->gm_params[ref][4] = -h->gm_params[ref][3];
                    h->gm_params[ref][5] = h->gm_params[ref][2];
                }
            }
            if (type >= 1) {
                read_global_param(r, h->gm_params, type, ref, 0,
                                  h->allow_high_precision_mv);
                read_global_param(r, h->gm_params, type, ref, 1,
                                  h->allow_high_precision_mv);
            }
        }
    }

    /* film_grain_params() */
    if (s->film_grain && (h->show_frame || h->showable_frame)) {
        h->apply_grain = r_u(r, 1);
        if (h->apply_grain)
            return -1;              /* full grain params not modelled here */
    }

    if (r->err)
        return -1;
    h->header_bits = r->pos;
    return 0;
}

/* Apply the reference frame update (or the show_existing copy). */
static void finish_frame(const struct fh *h, struct fstate *st)
{
    if (h->show_existing_frame) {
        if (h->refresh_frame_flags == 0xff) {
            const unsigned idx = h->frame_to_show_map_idx;
            const unsigned rt = st->ref_type[idx];
            const unsigned uw = st->ref_uw[idx], fh = st->ref_fh[idx];
            const unsigned rw = st->ref_rw[idx], rh = st->ref_rh[idx];
            const unsigned oh = st->ref_oh[idx], fid = st->ref_id[idx];
            int32_t gm[8][6];
            memcpy(gm, st->saved_gm[idx], sizeof gm);
            for (unsigned i = 0; i < 8; i++) {
                st->ref_type[i] = rt;
                st->ref_uw[i] = uw;
                st->ref_fh[i] = fh;
                st->ref_rw[i] = rw;
                st->ref_rh[i] = rh;
                st->ref_oh[i] = oh;
                st->ref_id[i] = fid;
                memcpy(st->saved_gm[i], gm, sizeof gm);
            }
        }
        return;
    }
    for (unsigned i = 0; i < 8; i++) {
        if ((h->refresh_frame_flags >> i) & 1u) {
            st->ref_type[i] = h->frame_type;
            st->ref_uw[i] = h->upscaled_width;
            st->ref_fh[i] = h->frame_height;
            st->ref_rw[i] = h->render_width;
            st->ref_rh[i] = h->render_height;
            st->ref_oh[i] = h->order_hint;
            st->ref_id[i] = h->current_frame_id;
            memcpy(st->saved_gm[i], h->gm_params, sizeof st->saved_gm[i]);
        }
    }
}

/* Fill the VA picture buffer the way ffmpeg's AV1 parser fills it. */
static void fill_pic(VADecPictureParameterBufferAV1 *p,
                     const struct seqinfo *s, const struct fh *h)
{
    memset(p, 0, sizeof *p);
    p->profile = (uint8_t)s->profile;
    p->order_hint_bits_minus_1 = (uint8_t)s->order_hint_bits_minus_1;
    p->bit_depth_idx = s->bit_depth == 8 ? 0 :
                       (s->bit_depth == 10 ? 1 : 2);
    p->matrix_coefficients = (uint8_t)s->mc;
    p->frame_width_minus1 = (uint16_t)h->frame_width_minus_1;
    p->frame_height_minus1 = (uint16_t)h->frame_height_minus_1;
    p->primary_ref_frame = (uint8_t)h->primary_ref_frame;
    p->order_hint = (uint8_t)h->order_hint;
    p->tile_cols = (uint8_t)h->tile_cols;
    p->tile_rows = (uint8_t)h->tile_rows;
    for (unsigned i = 0; i < h->tile_cols && i < 63; i++)
        p->width_in_sbs_minus_1[i] = (uint16_t)h->width_in_sbs_minus_1[i];
    for (unsigned i = 0; i < h->tile_rows && i < 63; i++)
        p->height_in_sbs_minus_1[i] = (uint16_t)h->height_in_sbs_minus_1[i];
    p->context_update_tile_id = (uint16_t)h->context_update_tile_id;
    p->superres_scale_denominator = (uint8_t)h->superres_denom;
    p->interp_filter = (uint8_t)h->interp_filter;
    p->filter_level[0] = (uint8_t)h->loop_filter_level[0];
    p->filter_level[1] = (uint8_t)h->loop_filter_level[1];
    p->filter_level_u = (uint8_t)h->loop_filter_level[2];
    p->filter_level_v = (uint8_t)h->loop_filter_level[3];
    p->base_qindex = (uint8_t)h->base_q_idx;
    p->y_dc_delta_q = (int8_t)h->delta_q_y_dc;
    p->u_dc_delta_q = (int8_t)h->delta_q_u_dc;
    p->u_ac_delta_q = (int8_t)h->delta_q_u_ac;
    p->v_dc_delta_q = (int8_t)h->delta_q_v_dc;
    p->v_ac_delta_q = (int8_t)h->delta_q_v_ac;
    p->cdef_damping_minus_3 = (uint8_t)h->cdef_damping_minus_3;
    p->cdef_bits = (uint8_t)h->cdef_bits;
    for (unsigned i = 0; i < 8; i++) {
        p->cdef_y_strengths[i] =
            (uint8_t)((h->cdef_y_pri[i] << 2) | (h->cdef_y_sec[i] & 3u));
        p->cdef_uv_strengths[i] =
            (uint8_t)((h->cdef_uv_pri[i] << 2) | (h->cdef_uv_sec[i] & 3u));
    }

    p->qmatrix_fields.bits.using_qmatrix = h->using_qmatrix;
    p->qmatrix_fields.bits.qm_y = h->qm_y;
    p->qmatrix_fields.bits.qm_u = h->qm_u;
    p->qmatrix_fields.bits.qm_v = h->qm_v;

    p->seg_info.segment_info_fields.bits.enabled = h->segmentation_enabled;
    p->seg_info.segment_info_fields.bits.update_map = h->seg_update_map;
    p->seg_info.segment_info_fields.bits.temporal_update =
        h->seg_temporal_update;
    p->seg_info.segment_info_fields.bits.update_data = h->seg_update_data;
    for (unsigned sid = 0; sid < 8; sid++) {
        unsigned mask = 0;
        for (unsigned j = 0; j < 8; j++) {
            if (h->feature_enabled[sid][j])
                mask |= 1u << j;
            p->seg_info.feature_data[sid][j] = (int16_t)h->feature_value[sid][j];
        }
        p->seg_info.feature_mask[sid] = (uint8_t)mask;
    }

    p->mode_control_fields.bits.delta_q_present_flag = h->delta_q_present;
    p->mode_control_fields.bits.log2_delta_q_res = h->delta_q_res;
    p->mode_control_fields.bits.delta_lf_present_flag = h->delta_lf_present;
    p->mode_control_fields.bits.log2_delta_lf_res = h->delta_lf_res;
    p->mode_control_fields.bits.delta_lf_multi = h->delta_lf_multi;
    p->mode_control_fields.bits.tx_mode = h->tx_mode;
    p->mode_control_fields.bits.reference_select = h->reference_select;
    p->mode_control_fields.bits.reduced_tx_set_used = h->reduced_tx_set;
    p->mode_control_fields.bits.skip_mode_present = h->skip_mode_present;

    p->loop_filter_info_fields.bits.sharpness_level =
        h->loop_filter_sharpness;
    p->loop_filter_info_fields.bits.mode_ref_delta_enabled =
        h->loop_filter_delta_enabled;
    p->loop_filter_info_fields.bits.mode_ref_delta_update =
        h->loop_filter_delta_update;
    for (unsigned i = 0; i < 8; i++)
        p->ref_deltas[i] = (int8_t)h->loop_filter_ref_deltas[i];
    for (unsigned i = 0; i < 2; i++)
        p->mode_deltas[i] = (int8_t)h->loop_filter_mode_deltas[i];

    p->loop_restoration_fields.bits.yframe_restoration_type = h->lr_enum[0];
    p->loop_restoration_fields.bits.cbframe_restoration_type = h->lr_enum[1];
    p->loop_restoration_fields.bits.crframe_restoration_type = h->lr_enum[2];
    p->loop_restoration_fields.bits.lr_unit_shift = h->lr_unit_shift;
    p->loop_restoration_fields.bits.lr_uv_shift = h->lr_uv_shift;

    for (unsigned ref = 1; ref <= 7; ref++) {
        p->wm[ref - 1].wmtype = (VAAV1TransformationType)h->gm_type[ref];
        for (unsigned j = 0; j < 6; j++)
            p->wm[ref - 1].wmmat[j] = h->gm_params[ref][j];
        p->wm[ref - 1].invalid = 0;
    }

    p->film_grain_info.film_grain_info_fields.bits.apply_grain =
        h->apply_grain;

    for (unsigned i = 0; i < 7; i++)
        p->ref_frame_idx[i] = (uint8_t)h->ref_frame_idx[i];

    p->seq_info_fields.fields.still_picture = s->still;
    p->seq_info_fields.fields.use_128x128_superblock = s->wide_sb;
    p->seq_info_fields.fields.enable_filter_intra = s->filter_intra;
    p->seq_info_fields.fields.enable_intra_edge_filter = s->intra_edge;
    p->seq_info_fields.fields.enable_interintra_compound = s->interintra;
    p->seq_info_fields.fields.enable_masked_compound = s->masked;
    p->seq_info_fields.fields.enable_dual_filter = s->dual_filter;
    p->seq_info_fields.fields.enable_order_hint = s->order_hint;
    p->seq_info_fields.fields.enable_jnt_comp = s->jnt_comp;
    p->seq_info_fields.fields.enable_cdef = s->cdef;
    p->seq_info_fields.fields.mono_chrome = s->mono;
    p->seq_info_fields.fields.color_range = s->color_range;
    p->seq_info_fields.fields.subsampling_x = s->sub_x;
    p->seq_info_fields.fields.subsampling_y = s->sub_y;
    p->seq_info_fields.fields.film_grain_params_present = s->film_grain;

    p->pic_info_fields.bits.frame_type = h->frame_type;
    p->pic_info_fields.bits.show_frame = h->show_frame;
    p->pic_info_fields.bits.showable_frame = h->showable_frame;
    p->pic_info_fields.bits.error_resilient_mode = h->error_resilient_mode;
    p->pic_info_fields.bits.disable_cdf_update = h->disable_cdf_update;
    p->pic_info_fields.bits.allow_screen_content_tools =
        h->allow_screen_content_tools;
    p->pic_info_fields.bits.force_integer_mv = h->force_integer_mv;
    p->pic_info_fields.bits.allow_intrabc = h->allow_intrabc;
    p->pic_info_fields.bits.use_superres = h->use_superres;
    p->pic_info_fields.bits.allow_high_precision_mv = h->allow_high_precision_mv;
    p->pic_info_fields.bits.is_motion_mode_switchable =
        h->is_motion_mode_switchable;
    p->pic_info_fields.bits.use_ref_frame_mvs = h->use_ref_frame_mvs;
    p->pic_info_fields.bits.disable_frame_end_update_cdf =
        h->disable_frame_end_update_cdf;
    p->pic_info_fields.bits.uniform_tile_spacing_flag =
        h->uniform_tile_spacing_flag;
    p->pic_info_fields.bits.allow_warped_motion = h->allow_warped_motion;
    p->pic_info_fields.bits.large_scale_tile = 0;
}

static void fill_frame_extras(tva_av1_frame_extras *x, const struct fh *h,
                              const unsigned ref_oh_before[8])
{
    memset(x, 0, sizeof *x);
    x->refresh_frame_flags = (uint8_t)h->refresh_frame_flags;
    for (unsigned i = 0; i < 8; i++)
        x->ref_order_hint[i] = (uint8_t)ref_oh_before[i];
    x->tile_size_bytes_minus_1 = (uint8_t)h->tile_size_bytes_minus_1;
    x->tg_start = (uint16_t)h->tg_start;
    x->tg_end = (uint16_t)h->tg_end;
}

/* ------------------------------------------------------------- stream bits */
static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len = got;
    return buf;
}

struct obu_view {
    unsigned type;
    const uint8_t *payload;
    size_t payload_len;
    const uint8_t *full;
    size_t full_len;
};

static int next_obu(const uint8_t *p, size_t n, size_t *pos,
                    struct obu_view *o)
{
    if (*pos >= n)
        return 0;
    const size_t start = *pos;
    if (start + 1 > n)
        return -1;
    const unsigned h = p[start];
    size_t i = start + 1;
    if (h >> 7)
        return -1;
    const unsigned type = (h >> 3) & 0xfu;
    const unsigned ext = (h >> 2) & 1u;
    const unsigned has = (h >> 1) & 1u;
    if (ext) {
        if (i >= n)
            return -1;
        i++;
    }
    uint32_t sz;
    if (has) {
        sz = 0;
        unsigned shift = 0, groups = 0;
        for (;;) {
            if (i >= n || groups == 4)
                return -1;
            uint8_t b = p[i++];
            groups++;
            sz |= (uint32_t)(b & 0x7fu) << shift;
            if (!(b & 0x80u))
                break;
            shift += 7;
        }
    } else {
        sz = (uint32_t)(n - i);
    }
    if ((size_t)sz > n - i)
        return -1;
    o->type = type;
    o->payload = p + i;
    o->payload_len = sz;
    o->full = p + start;
    o->full_len = (size_t)(i - start) + sz;
    *pos = i + sz;
    return 1;
}

/* ---------------------------------------------------------------- baselines */
struct baseline {
    int have;
    VADecPictureParameterBufferAV1 pic;
    tva_av1_frame_extras fx;
    unsigned header_bytes;
    size_t len;
    unsigned frame_type;
    uint8_t bytes[TVA_AV1_FRAME_HEADER_MAX];
};

static struct baseline key_base, inter_base;

static void save_baseline(struct baseline *b,
                          const VADecPictureParameterBufferAV1 *pic,
                          const tva_av1_frame_extras *fx,
                          const struct fh *h,
                          const uint8_t *bytes, size_t n)
{
    if (b->have)
        return;
    b->have = 1;
    b->pic = *pic;
    b->fx = *fx;
    b->header_bytes = h->header_bytes;
    b->len = n;
    b->frame_type = h->frame_type;
    memcpy(b->bytes, bytes, n < sizeof b->bytes ? n : sizeof b->bytes);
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
        printf("  cannot open samples/real_av1_4k_60f.ivf\n  RESULT: FAIL\n");
        return 1;
    }

    /* IVF header: DKIF, 32-byte header, AV01. */
    int ivf_ok = file_len > 32 && memcmp(file, "DKIF", 4) == 0 &&
                 memcmp(file + 8, "AV01", 4) == 0 &&
                 (unsigned)file[6] + ((unsigned)file[7] << 8) == 32;
    check("SAMPLE-IS-IVF-AV01", ivf_ok, ivf_ok ? "" : "bad IVF header");
    if (!ivf_ok)
        return 1;

    struct seqinfo seq;
    int have_seq = 0;
    memset(&seq, 0, sizeof seq);
    struct fstate st;
    state_init(&st);
    tva_av1_seq_extras seqx;
    memset(&seqx, 0, sizeof seqx);

    unsigned n_tu = 0, n_coded = 0, n_key = 0, n_inter = 0;
    unsigned exact = 0, exact_key = 0, exact_inter = 0, hdr_exact = 0;
    unsigned mismatches = 0;
    unsigned n_show_existing = 0;
    unsigned n_multi_tile = 0;
    unsigned n_tsb_derived = 0;

    size_t off = 32;
    while (off + 12 <= file_len) {
        const uint32_t fsz = (uint32_t)file[off] |
                             ((uint32_t)file[off + 1] << 8) |
                             ((uint32_t)file[off + 2] << 16) |
                             ((uint32_t)file[off + 3] << 24);
        off += 12;
        if (fsz == 0 || off + fsz > file_len) {
            check("SAMPLE-FRAMES-WELL-FORMED", 0, "truncated IVF frame");
            break;
        }
        const uint8_t *tu = file + off;
        const size_t tu_len = fsz;
        off += fsz;
        n_tu++;

        size_t opos = 0;
        struct obu_view obu;
        int r;
        while ((r = next_obu(tu, tu_len, &opos, &obu)) > 0) {
            if (obu.type == 2)
                continue;                       /* temporal delimiter */
            if (obu.type == 1) {
                if (parse_seq_obu(obu.full, obu.full_len, &seq) != 0) {
                    check("STREAM-SEQ-PARSES", 0, "sequence header");
                    have_seq = 0;
                    break;
                }
                have_seq = 1;
                fill_seq_extras(&seqx, &seq);
                continue;
            }
            if (!have_seq) {
                check("STREAM-HAS-SEQ", 0, "frame before sequence header");
                break;
            }
            if (obu.type == 3) {
                /* OBU_FRAME_HEADER: the sample only carries
                 * show_existing_frame here. */
                struct br br = { obu.payload, 0, obu.payload_len * 8, 0 };
                struct fh h;
                if (parse_frame_header(&br, &seq, &st, &h) != 0 ||
                    !h.show_existing_frame) {
                    check("STREAM-FH-PARSES", 0, "unexpected FRAME_HEADER");
                    break;
                }
                n_show_existing++;
                finish_frame(&h, &st);
                continue;
            }
            if (obu.type != 6)
                continue;                       /* metadata / padding */

            /* ---- one coded frame: OBU_FRAME --------------------------- */
            n_coded++;
            unsigned ref_oh_before[8];
            memcpy(ref_oh_before, st.ref_oh, sizeof ref_oh_before);

            struct br br = { obu.payload, 0, obu.payload_len * 8, 0 };
            struct fh h;
            if (parse_frame_header(&br, &seq, &st, &h) != 0) {
                check("STREAM-FRAME-PARSES", 0, "frame header parse failed");
                mismatches++;
                break;
            }
            if (h.header_bits > obu.payload_len * 8 ||
                r_align(&br) != 0) {
                check("STREAM-FRAME-ALIGNS", 0, "bad header alignment");
                mismatches++;
                break;
            }
            h.header_bytes = (unsigned)(br.pos / 8);

            /* tile_group_obu() header */
            h.tg_flag = 0;
            h.tg_start = 0;
            h.tg_end = h.num_tiles - 1;
            if (h.num_tiles > 1) {
                h.tg_flag = r_u(&br, 1);
                if (h.tg_flag) {
                    const unsigned tb = h.tile_cols_log2 + h.tile_rows_log2;
                    h.tg_start = r_u(&br, tb);
                    h.tg_end = r_u(&br, tb);
                }
            }
            if (r_align(&br) != 0) {
                check("STREAM-TILE-HDR", 0, "tile group header alignment");
                mismatches++;
                break;
            }
            h.tile_off = br.pos / 8;
            if (h.tg_end < h.tg_start || h.tg_end >= h.num_tiles) {
                check("STREAM-TILE-HDR", 0, "tile group range");
                mismatches++;
                break;
            }

            /* Tile group body: tile_size_minus_1 fields and sizes must walk
             * exactly to the end of the OBU payload. */
            {
                size_t pos = h.tile_off;
                int ok = 1;
                for (unsigned t = h.tg_start; t <= h.tg_end; t++) {
                    unsigned size;
                    if (t == h.tg_end) {
                        if (pos >= obu.payload_len) {
                            ok = 0;
                            break;
                        }
                        size = (unsigned)(obu.payload_len - pos);
                    } else {
                        if (h.tile_size_bytes == 0 ||
                            pos + h.tile_size_bytes > obu.payload_len) {
                            ok = 0;
                            break;
                        }
                        unsigned v = 0;
                        for (unsigned k = 0; k < h.tile_size_bytes; k++)
                            v |= (unsigned)obu.payload[pos + k] << (8 * k);
                        size = v + 1;
                        pos += h.tile_size_bytes;
                        if (size > obu.payload_len - pos) {
                            ok = 0;
                            break;
                        }
                    }
                    h.tile_sizes[t] = size;
                    pos += size;
                }
                if (!ok || pos != obu.payload_len) {
                    check("STREAM-TILE-BODY", 0, "tile sizes do not fit");
                    mismatches++;
                    break;
                }
            }
            if (h.num_tiles > 1) {
                n_multi_tile++;
                /* The driver derives tile_size_bytes_minus_1 from the slice
                 * sizes (VASliceParameterBufferAV1.slice_data_size).  Check
                 * that rule against the stream's own value for every
                 * multi-tile frame: the fewest bytes holding
                 * max(tile size) - 1. */
                unsigned max_size = 0;
                for (unsigned t = h.tg_start; t <= h.tg_end; t++)
                    if (h.tile_sizes[t] > max_size)
                        max_size = h.tile_sizes[t];
                unsigned v = max_size ? max_size - 1 : 0;
                unsigned need = 1;
                while (v >>= 8)
                    need++;
                if (need == h.tile_size_bytes)
                    n_tsb_derived++;
            }

            VADecPictureParameterBufferAV1 pic;
            tva_av1_frame_extras fx;
            fill_pic(&pic, &seq, &h);
            fill_frame_extras(&fx, &h, ref_oh_before);

            uint8_t built[TVA_AV1_FRAME_HEADER_MAX];
            const size_t n = tva_av1_build_frame_header(&pic, &seqx, &fx,
                                                        built, sizeof built);
            const int full_match = n == h.tile_off &&
                                   memcmp(built, obu.payload, n) == 0;
            const int hdr_match = n >= h.header_bytes &&
                                  memcmp(built, obu.payload, h.header_bytes) == 0;

            if (h.frame_type == 0)
                n_key++;
            else if (h.frame_type == 1)
                n_inter++;
            if (hdr_match)
                hdr_exact++;
            if (full_match) {
                exact++;
                if (h.frame_type == 0)
                    exact_key++;
                else if (h.frame_type == 1)
                    exact_inter++;
            } else {
                mismatches++;
                if (mismatches <= 3) {
                    printf("  mismatch: tu=%u type=%u built=%zu expected=%zu"
                           " header=%u\n",
                           n_tu, h.frame_type, n, h.tile_off, h.header_bytes);
                    size_t lim = n < h.tile_off ? n : h.tile_off;
                    for (size_t i = 0; i < lim; i++) {
                        if (built[i] != obu.payload[i]) {
                            printf("    first diff at byte %zu: built %02x, "
                                   "stream %02x\n", i, built[i], obu.payload[i]);
                            break;
                        }
                    }
                }
            }

            if (h.frame_type == 0 && h.show_frame)
                save_baseline(&key_base, &pic, &fx, &h, built, n);
            else if (h.frame_type == 1 && (h.show_frame || h.showable_frame))
                save_baseline(&inter_base, &pic, &fx, &h, built, n);

            finish_frame(&h, &st);
        }
        if (r < 0) {
            check("SAMPLE-TU-WELL-FORMED", 0, "bad OBU framing");
            break;
        }
    }

    char detail[192];
    snprintf(detail, sizeof detail,
             "temporal_units=%u coded_frames=%u (key=%u inter=%u) "
             "show_existing=%u multi_tile=%u",
             n_tu, n_coded, n_key, n_inter, n_show_existing, n_multi_tile);
    check("STREAM-SUMMARY", n_tu > 0 && n_coded > 1 && n_key >= 1 &&
          n_inter >= 1, detail);

    snprintf(detail, sizeof detail, "%u/%u coded frames", exact, n_coded);
    check("BYTE-EXACT-VS-STREAM", exact == n_coded && n_coded > 0, detail);
    snprintf(detail, sizeof detail, "%u/%u key frames", exact_key, n_key);
    check("KEYFRAME-BYTE-EXACT", n_key > 0 && exact_key == n_key, detail);
    snprintf(detail, sizeof detail, "%u/%u inter frames", exact_inter, n_inter);
    check("INTERFRAME-BYTE-EXACT", n_inter > 0 && exact_inter == n_inter,
          detail);
    snprintf(detail, sizeof detail, "%u/%u frame headers", hdr_exact, n_coded);
    check("FRAME-HEADER-BOUNDARY", hdr_exact == n_coded, detail);
    snprintf(detail, sizeof detail,
             "%u/%u multi-tile frames", n_tsb_derived, n_multi_tile);
    check("TILE-SIZE-BYTES-DERIVED",
          n_multi_tile == 0 || n_tsb_derived == n_multi_tile, detail);

    /* ---------------------------------------------- entry contract / caps */
    if (!key_base.have || !inter_base.have) {
        printf("  no key/inter baseline\n  RESULT: FAIL\n");
        return 1;
    }
    {
        uint8_t out[TVA_AV1_FRAME_HEADER_MAX];
        VADecPictureParameterBufferAV1 p = key_base.pic;
        tva_av1_frame_extras x = key_base.fx;

        check("NULL-PIC",
              tva_av1_build_frame_header(NULL, &seqx, &x, out, sizeof out) == 0,
              "");
        check("NULL-SEQ",
              tva_av1_build_frame_header(&p, NULL, &x, out, sizeof out) == 0,
              "");
        check("NULL-EXTRAS",
              tva_av1_build_frame_header(&p, &seqx, NULL, out, sizeof out) == 0,
              "");
        check("NULL-OUT",
              tva_av1_build_frame_header(&p, &seqx, &x, NULL, sizeof out) == 0,
              "");
        check("CAP-ZERO",
              tva_av1_build_frame_header(&p, &seqx, &x, out, 0) == 0, "");

        size_t need = tva_av1_build_frame_header(&p, &seqx, &x, out, sizeof out);
        {
            char d[64];
            snprintf(d, sizeof d, "needed=%zu max=%d", need,
                     TVA_AV1_FRAME_HEADER_MAX);
            check("SIZE-WITHIN-BOUND", need > 0 && need <= TVA_AV1_FRAME_HEADER_MAX,
                  d);
        }
        {
            uint8_t exact_buf[TVA_AV1_FRAME_HEADER_MAX];
            int ok = need > 0 &&
                tva_av1_build_frame_header(&p, &seqx, &x, exact_buf, need) == need &&
                memcmp(exact_buf, key_base.bytes, need) == 0;
            check("CAP-EXACT", ok, "exact capacity succeeds");

            uint8_t guard[TVA_AV1_FRAME_HEADER_MAX];
            memset(guard, 0xA5, sizeof guard);
            size_t r = need > 0
                ? tva_av1_build_frame_header(&p, &seqx, &x, guard, need - 1) : 1;
            int clean = (r == 0);
            for (size_t k = 0; k < sizeof guard; k++)
                if (guard[k] != 0xA5)
                    clean = 0;
            check("CAP-ONE-SHORT", clean, "refused, buffer untouched");
        }
        {
            uint8_t guard[128];
            memset(guard, 0xA5, sizeof guard);
            VADecPictureParameterBufferAV1 bad = key_base.pic;
            bad.pic_info_fields.bits.frame_type = 3;    /* SWITCH */
            size_t r = tva_av1_build_frame_header(&bad, &seqx, &x, guard,
                                                  sizeof guard);
            int clean = (r == 0);
            for (size_t k = 0; k < sizeof guard; k++)
                if (guard[k] != 0xA5)
                    clean = 0;
            check("FAIL-ATOMIC-SENTINEL", clean, "buffer untouched");
        }
    }

    /* ---------------------------------------------------- refused inputs --- */
    {
        uint8_t out[TVA_AV1_FRAME_HEADER_MAX];
        VADecPictureParameterBufferAV1 p;
        tva_av1_frame_extras x;
        tva_av1_seq_extras sx;

        /* SWITCH frame */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        p.pic_info_fields.bits.frame_type = 3;
        check("BAD-FRAME-TYPE",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* still picture */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        p.seq_info_fields.fields.still_picture = 1;
        check("STILL-PICTURE",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* frame id numbers: current_frame_id is not in VA */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        sx.frame_id_numbers_present_flag = 1;
        check("FRAME-ID-NUMBERS",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* error resilient inter frame: ref_order_hint[8] is not in VA */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.pic_info_fields.bits.error_resilient_mode = 1;
        p.primary_ref_frame = 7;
        p.pic_info_fields.bits.use_ref_frame_mvs = 0;
        p.pic_info_fields.bits.allow_warped_motion = 0;
        {
            /* With order hints on, this header would code ref_order_hint[8],
             * which VA does not carry, so the build must be refused.  With
             * order hints off there is no such field and the build succeeds
             * (the stream's ER flag is then representable). */
            size_t n = tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out);
            int expect_fail = p.seq_info_fields.fields.enable_order_hint != 0;
            check("ER-INTER-NO-REFOH", (n == 0) == expect_fail,
                  expect_fail ? "refused (needs ref_order_hint)"
                              : "order hints off: representable");
        }

        /* non-identity global motion: PrevGmParams is not in VA */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.wm[0].wmtype = VAAV1TransformationTranslation;
        check("NON-IDENTITY-GM",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* apply_grain = 1: update_grain / ref idx are not in VA */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.seq_info_fields.fields.film_grain_params_present = 1;
        p.film_grain_info.film_grain_info_fields.bits.apply_grain = 1;
        check("FILM-GRAIN-APPLY",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* uniform tile count not reachable from the log2 increments */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        p.tile_cols = 0;
        check("BAD-TILE-COLS",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* context_update_tile_id does not fit in TileColsLog2+TileRowsLog2 */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        p.context_update_tile_id = 4;
        check("BAD-CONTEXT-TILE",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* tile group range */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        x.tg_start = 3;
        x.tg_end = 4;
        check("BAD-TG-RANGE",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* tile_size_bytes_minus_1 is 2 bits */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        x.tile_size_bytes_minus_1 = 4;
        {
            const int multi = p.tile_cols * p.tile_rows > 1;
            size_t n = tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out);
            check("BAD-TILE-SIZE-BYTES", multi ? n == 0 : n > 0,
                  multi ? "coded: refused" : "single tile: field not coded");
        }

        /* allow_high_precision_mv must be 0 when force_integer_mv is 1 */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        p.pic_info_fields.bits.allow_high_precision_mv = 1;
        check("HP-MV-WITH-FORCE-IMV",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* delta_q_present cannot be coded when base_q_idx is 0 */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.base_qindex = 0;
        p.mode_control_fields.bits.delta_q_present_flag = 1;
        check("DQ-WITHOUT-BASEQ",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* V deltas must equal U deltas when separate_uv_delta_q is 0 */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.u_dc_delta_q = 0;
        p.v_dc_delta_q = 1;
        {
            size_t n = tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out);
            int expect_fail = sx.separate_uv_delta_q == 0;
            check("V-DELTA-WITHOUT-SEP", (n == 0) == expect_fail,
                  expect_fail ? "refused" : "separate_uv_delta_q=1: representable");
        }

        /* qm_v must equal qm_u when separate_uv_delta_q is 0 */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.qmatrix_fields.bits.using_qmatrix = 1;
        p.qmatrix_fields.bits.qm_y = 6;
        p.qmatrix_fields.bits.qm_u = 8;
        p.qmatrix_fields.bits.qm_v = 9;
        {
            size_t n = tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out);
            int expect_fail = sx.separate_uv_delta_q == 0;
            check("QM-V-WITHOUT-SEP", (n == 0) == expect_fail,
                  expect_fail ? "refused" : "separate_uv_delta_q=1: representable");
        }

        /* U/V loop filter levels must be 0 when both luma levels are 0 */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.filter_level[0] = 0;
        p.filter_level[1] = 0;
        p.filter_level_u = 1;
        p.filter_level_v = 1;
        {
            /* Monochrome has no U/V planes, so those fields are not part of
             * the syntax and the build must still succeed. */
            size_t n = tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out);
            int expect_zero = !p.seq_info_fields.fields.mono_chrome;
            check("LF-UV-WITH-ZERO-LUMA", (n == 0) == expect_zero,
                  expect_zero ? "refused" : "mono: U/V not coded");
        }

        /* luma loop filter level is a 6-bit field */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.filter_level[0] = 64;
        check("LF-LEVEL-RANGE",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* ref_frame_idx is a 3-bit field */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        p.ref_frame_idx[0] = 8;
        check("REF-IDX-RANGE",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* reserved fields mean the VA header layout is not the one modelled */
        p = key_base.pic; x = key_base.fx; sx = seqx;
        p.seq_info_fields.fields.reserved = 1;
        check("RESERVED-SEQ-INFO",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");
        p = key_base.pic;
        p.pic_info_fields.bits.reserved = 1;
        check("RESERVED-PIC-INFO",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");

        /* skip_mode_present set while the supplied order hints do not allow
         * it: the bit would not be coded at all. */
        p = inter_base.pic; x = inter_base.fx; sx = seqx;
        for (unsigned i = 0; i < 8; i++)
            x.ref_order_hint[i] = 0;
        p.order_hint = 0;
        p.mode_control_fields.bits.skip_mode_present = 1;
        /* reference_select may be 0 on the first inter frame; force 1 so the
         * skip-mode computation runs. */
        p.mode_control_fields.bits.reference_select = 1;
        check("SKIP-MODE-NOT-ALLOWED",
              tva_av1_build_frame_header(&p, &sx, &x, out, sizeof out) == 0, "");
    }

    /* -------------------------------------------- tile group header branch */
    {
        /* A partial tile group must set tile_start_and_end_present_flag and
         * code tg_start/tg_end.  With the sample's 4x1 grid (TileColsLog2=2)
         * that is the byte 1 | 01 | 10 | pad0 = 0xb0 right after the frame
         * header.  For a single-tile frame there is no flag and a partial
         * group is impossible. */
        VADecPictureParameterBufferAV1 p = key_base.pic;
        tva_av1_frame_extras x = key_base.fx;
        uint8_t out[TVA_AV1_FRAME_HEADER_MAX];
        const int multi = p.tile_cols * p.tile_rows > 1;
        if (multi) {
            x.tg_start = 1;
            x.tg_end = 2;
            size_t n = tva_av1_build_frame_header(&p, &seqx, &x, out, sizeof out);
            const unsigned expect = 0xb0;
            int ok = n == key_base.header_bytes + 1 &&
                     out[key_base.header_bytes] == expect &&
                     memcmp(out, key_base.bytes, key_base.header_bytes) == 0;
            char d[96];
            snprintf(d, sizeof d, "len=%zu byte[i=%u]=%02x",
                     n, key_base.header_bytes,
                     n > key_base.header_bytes ? out[key_base.header_bytes] : 0);
            check("TG-PARTIAL-FLAG", ok, d);
        } else {
            x.tg_start = 0;
            x.tg_end = 1;               /* out of range for one tile */
            size_t n = tva_av1_build_frame_header(&p, &seqx, &x, out, sizeof out);
            check("TG-PARTIAL-FLAG", n == 0, "single tile: range refused");
        }
    }

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    free(file);
    return fails ? 1 : 0;
}
