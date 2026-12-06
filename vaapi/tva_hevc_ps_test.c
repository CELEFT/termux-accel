/* Exact-byte HEVC VPS/SPS/PPS tests.
 *
 * The expected parameter sets are EXTRACTED FROM THE SAMPLE STREAM at run
 * time and parsed with an independent parser written from H.265 7.3.2.1
 * (VPS), 7.3.2.2 (SPS), 7.3.2.3 (PPS) and 7.3.3 (profile_tier_level), plus
 * E.2.1 for the VUI.  Nothing is hard-coded: a constant copied out of the
 * stream would still pass if the builder and the constant drifted together.
 * The stream is the ground truth, and the comparison is byte for byte over
 * every NAL, including its two-byte header and its emulation prevention
 * bytes.
 *
 * The reference parser implements every branch this builder can emit,
 * including both profile_tier_level() constraint branches, the whole VUI up
 * to (but not including) HRD, and the conditional PPS blocks.  It refuses
 * syntax the builder cannot express (scaling lists, PCM, SPS-level reference
 * picture set tables, long-term references, tiles, HRD, extensions) instead
 * of guessing at it, so a stream that uses them fails loudly rather than
 * being compared against something that means something else.
 *
 * The sample is testdata/hevc_2k.h265: 2560x1440, x265, Main profile, 8 bit.
 * An optional argv[1] selects a different Annex-B HEVC file; the same
 * byte-exact check then runs against that stream's first VPS/SPS/PPS (a
 * 10-bit x265 stream has been checked this way during development, which is
 * what proves the Main 10 branch).
 *
 * The tests read back what they compare: build -> parse -> rebuild must
 * reproduce the same bytes, so a case cannot pass by agreeing with itself.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <va/va.h>

#include "tva_hevc_ps.h"

static const char *k_paths[] = {
    "../testdata/hevc_2k.h265",
    "testdata/hevc_2k.h265",
};

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-28s %s%s%s\n", name, ok ? "PASS" : "FAIL",
           (detail && *detail) ? "  " : "", detail ? detail : "");
    if (!ok)
        fails++;
}

/* ------------------------------------------------------------ bit reader */
struct br {
    const uint8_t *p;
    size_t         pos;      /* bit position */
    size_t         nbits;
    int            err;
};

static unsigned r_u(struct br *r, unsigned n)
{
    unsigned v = 0;

    for (unsigned i = 0; i < n; i++) {
        if (r->pos >= r->nbits) {
            r->err = 1;
            return 0;
        }
        v = (v << 1) |
            ((r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1u);
        r->pos++;
    }
    return v;
}

/* ue(v). */
static unsigned r_ue(struct br *r)
{
    unsigned z = 0;

    for (;;) {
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
    return (1u << z) - 1 + r_u(r, z);
}

/* se(v), H.265 9.2.4 table 9-3. */
static int r_se(struct br *r)
{
    unsigned k = r_ue(r);
    if (r->err)
        return 0;
    return (k & 1u) ? (int)((k + 1) / 2) : -(int)(k / 2);
}

/* rbsp_trailing_bits(): exactly one stop bit then zeroes to the byte
 * boundary, with no extra bytes after it.  This is what makes a wrong bit
 * count in the builder visible instead of silently tolerated. */
static int r_trailing(struct br *r)
{
    size_t left;

    if (r->err)
        return -1;
    left = r->nbits - r->pos;
    if (left < 1 || left > 8)
        return -1;
    if (r_u(r, 1) != 1)
        return -1;
    while (r->pos < r->nbits)
        if (r_u(r, 1) != 0)
            return -1;
    return r->err ? -1 : 0;
}

/* Remove emulation prevention bytes (H.265 7.4.2).  Returns the RBSP length,
 * or 0 when the destination is too small. */
static size_t unepb(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    size_t o = 0;
    int zeros = 0;

    for (size_t i = 0; i < n; i++) {
        if (zeros >= 2 && in[i] == 3) {
            zeros = 0;
            continue;
        }
        if (o >= cap)
            return 0;
        out[o++] = in[i];
        zeros = (in[i] == 0) ? zeros + 1 : 0;
    }
    return o;
}

/* ------------------------------------------------ reference syntax trees */
struct ptl_ref {
    unsigned profile_space, tier, profile_idc;
    uint32_t compat;            /* bit j = general_profile_compatibility_flag[j] */
    unsigned progressive, interlaced, non_packed, frame_only;
    unsigned rext_branch;
    unsigned level_idc;
};

struct vps_ref {
    unsigned vps_id, base_layer_internal, base_layer_available;
    unsigned max_layers_minus1, max_sub_layers_minus1, temporal_id_nesting;
    struct ptl_ref ptl;
    unsigned sub_layer_ordering_info_present;
    unsigned max_dec_pic_buffering_minus1, max_num_reorder_pics;
    uint32_t max_latency_increase_plus1;
    unsigned max_layer_id, num_layer_sets_minus1;
    unsigned timing_info_present, extension;
};

struct vui_ref {
    unsigned present;
    unsigned aspect_ratio_info_present, aspect_ratio_idc, sar_width, sar_height;
    unsigned overscan_info_present, overscan_appropriate;
    unsigned video_signal_type_present, video_format, video_full_range;
    unsigned colour_description_present;
    unsigned colour_primaries, transfer_characteristics, matrix_coeffs;
    unsigned chroma_loc_info_present, chroma_sample_loc_type_top;
    unsigned chroma_sample_loc_type_bottom;
    unsigned neutral_chroma_indication, field_seq, frame_field_info_present;
    unsigned default_display_window;
    unsigned ddw_left, ddw_right, ddw_top, ddw_bottom;
    unsigned timing_info_present;
    unsigned num_units_in_tick, time_scale, poc_proportional;
    unsigned num_ticks_poc_diff_one_minus1;
    unsigned bitstream_restriction;
    unsigned tiles_fixed_structure, mv_over_pic_boundaries, restricted_ref_pic_lists;
    unsigned min_spatial_segmentation_idc, max_bytes_per_pic_denom;
    unsigned max_bits_per_min_cu_denom;
    unsigned log2_max_mv_length_horizontal, log2_max_mv_length_vertical;
};

struct sps_ref {
    unsigned vps_id, max_sub_layers_minus1, temporal_id_nesting;
    struct ptl_ref ptl;
    unsigned sps_id, chroma_format_idc, separate_colour_plane;
    unsigned width, height;
    unsigned conformance_window;
    unsigned conf_win_left, conf_win_right, conf_win_top, conf_win_bottom;
    unsigned bit_depth_luma_minus8, bit_depth_chroma_minus8;
    unsigned log2_max_poc_lsb_minus4;
    unsigned sub_layer_ordering_info_present;
    unsigned max_dec_pic_buffering_minus1, max_num_reorder_pics;
    uint32_t max_latency_increase_plus1;
    unsigned log2_min_cb_minus3, log2_diff_max_min_cb;
    unsigned log2_min_tb_minus2, log2_diff_max_min_tb;
    unsigned max_td_inter, max_td_intra;
    unsigned scaling_list_enabled, amp_enabled, sao_enabled, pcm_enabled;
    unsigned num_st_rps, long_term_ref_pics_present;
    unsigned temporal_mvp_enabled, strong_intra_smoothing;
    struct vui_ref vui;
    unsigned extension_present;
};

struct pps_ref {
    unsigned pps_id, sps_id;
    unsigned dependent_slice_segments_enabled, output_flag_present;
    unsigned num_extra_slice_header_bits;
    unsigned sign_data_hiding_enabled, cabac_init_present;
    unsigned num_ref_idx_l0_default_active_minus1;
    unsigned num_ref_idx_l1_default_active_minus1;
    int      init_qp_minus26;
    unsigned constrained_intra_pred, transform_skip_enabled;
    unsigned cu_qp_delta_enabled, diff_cu_qp_delta_depth;
    int      cb_qp_offset, cr_qp_offset;
    unsigned slice_chroma_qp_offsets_present;
    unsigned weighted_pred, weighted_bipred, transquant_bypass_enabled;
    unsigned tiles_enabled, entropy_coding_sync_enabled;
    unsigned loop_filter_across_slices_enabled;
    unsigned deblocking_filter_control_present;
    unsigned deblocking_filter_override_enabled;
    unsigned deblocking_filter_disabled;
    int      beta_offset_div2, tc_offset_div2;
    unsigned scaling_list_data_present, lists_modification_present;
    unsigned log2_parallel_merge_level_minus2;
    unsigned slice_segment_header_extension_present, extension_present;
};

struct ps_ref {
    struct vps_ref vps;
    struct sps_ref sps;
    struct pps_ref pps;
    const uint8_t *nal[3];          /* as framed in the source buffer */
    size_t         nal_len[3];
};

/* profile_tier_level(1, 0), H.265 7.3.3.  Both constraint branches are
 * implemented; they occupy the same 44 bits before general_level_idc, which
 * is why a conflict between the branch test here and in a decoder does not
 * shift the parse. */
static int parse_ptl(struct br *r, struct ptl_ref *p, unsigned max_sublayers)
{
    memset(p, 0, sizeof *p);
    if (max_sublayers != 0)     /* the builder models one sub-layer */
        return -1;

    p->profile_space = r_u(r, 2);
    p->tier = r_u(r, 1);
    p->profile_idc = r_u(r, 5);
    for (unsigned j = 0; j < 32; j++)
        p->compat |= r_u(r, 1) << j;
    p->progressive = r_u(r, 1);
    p->interlaced = r_u(r, 1);
    p->non_packed = r_u(r, 1);
    p->frame_only = r_u(r, 1);
    p->rext_branch = 0;
    for (unsigned j = 4; j <= 11; j++)
        if (p->compat & (1u << j))
            p->rext_branch = 1;
    if (p->profile_idc >= 4 && p->profile_idc <= 11)
        p->rext_branch = 1;
    if (p->rext_branch) {
        /* Nine constraint flags, then 34 reserved bits. */
        (void)r_u(r, 9);
        (void)r_u(r, 34);
    } else {
        /* seven reserved, one-picture-only, 35 reserved, inbld. */
        (void)r_u(r, 7);
        (void)r_u(r, 1);
        (void)r_u(r, 35);
        (void)r_u(r, 1);
    }
    p->level_idc = r_u(r, 8);
    return r->err ? -1 : 0;
}

/* vui_parameters(), H.265 E.2.1, without HRD. */
static int parse_vui(struct br *r, struct vui_ref *v)
{
    memset(v, 0, sizeof *v);
    v->present = 1;

    v->aspect_ratio_info_present = r_u(r, 1);
    if (v->aspect_ratio_info_present) {
        v->aspect_ratio_idc = r_u(r, 8);
        if (v->aspect_ratio_idc == 255) {
            v->sar_width = r_u(r, 16);
            v->sar_height = r_u(r, 16);
        }
    }
    v->overscan_info_present = r_u(r, 1);
    if (v->overscan_info_present)
        v->overscan_appropriate = r_u(r, 1);
    v->video_signal_type_present = r_u(r, 1);
    if (v->video_signal_type_present) {
        v->video_format = r_u(r, 3);
        v->video_full_range = r_u(r, 1);
        v->colour_description_present = r_u(r, 1);
        if (v->colour_description_present) {
            v->colour_primaries = r_u(r, 8);
            v->transfer_characteristics = r_u(r, 8);
            v->matrix_coeffs = r_u(r, 8);
        }
    }
    v->chroma_loc_info_present = r_u(r, 1);
    if (v->chroma_loc_info_present) {
        v->chroma_sample_loc_type_top = r_ue(r);
        v->chroma_sample_loc_type_bottom = r_ue(r);
    }
    v->neutral_chroma_indication = r_u(r, 1);
    v->field_seq = r_u(r, 1);
    v->frame_field_info_present = r_u(r, 1);
    v->default_display_window = r_u(r, 1);
    if (v->default_display_window) {
        v->ddw_left = r_ue(r);
        v->ddw_right = r_ue(r);
        v->ddw_top = r_ue(r);
        v->ddw_bottom = r_ue(r);
    }
    v->timing_info_present = r_u(r, 1);
    if (v->timing_info_present) {
        v->num_units_in_tick = r_u(r, 32);
        v->time_scale = r_u(r, 32);
        v->poc_proportional = r_u(r, 1);
        if (v->poc_proportional)
            v->num_ticks_poc_diff_one_minus1 = r_ue(r);
        if (r_u(r, 1))          /* vui_hrd_parameters_present_flag */
            return -1;          /* HRD is outside what the builder emits */
    }
    v->bitstream_restriction = r_u(r, 1);
    if (v->bitstream_restriction) {
        v->tiles_fixed_structure = r_u(r, 1);
        v->mv_over_pic_boundaries = r_u(r, 1);
        v->restricted_ref_pic_lists = r_u(r, 1);
        v->min_spatial_segmentation_idc = r_ue(r);
        v->max_bytes_per_pic_denom = r_ue(r);
        v->max_bits_per_min_cu_denom = r_ue(r);
        v->log2_max_mv_length_horizontal = r_ue(r);
        v->log2_max_mv_length_vertical = r_ue(r);
    }
    return r->err ? -1 : 0;
}

/* ------------------------------------------------------ NAL unit framing */
/*
 * Annex-B walker.  Returns the next NAL unit with the start code removed and
 * the trailing_zero_8bits padding stripped: the last byte of a parameter set
 * always carries the rbsp stop bit and is therefore never zero, so trailing
 * zeros are Annex-B padding, not payload.
 */
static int next_nal(const uint8_t *b, size_t n, size_t *pos,
                    const uint8_t **nal, size_t *len)
{
    size_t i = *pos;

    while (i + 3 <= n) {
        size_t sc = 0, h, e;

        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
            sc = 3;
        else if (i + 4 <= n && b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 0 &&
                 b[i + 3] == 1)
            sc = 4;
        if (!sc) {
            i++;
            continue;
        }
        h = i + sc;
        if (h + 2 > n)
            return 0;
        e = h;
        while (e + 3 <= n) {
            if (b[e] == 0 && b[e + 1] == 0 &&
                (b[e + 2] == 1 ||
                 (e + 4 <= n && b[e + 2] == 0 && b[e + 3] == 1)))
                break;
            e++;
        }
        if (e + 3 > n)
            e = n;
        while (e > h + 2 && b[e - 1] == 0)
            e--;
        *nal = b + h;
        *len = e - h;
        *pos = e;
        return *len >= 2;
    }
    return 0;
}

/* First NAL unit of the given nal_unit_type, exactly as framed. */
static int find_nal(const uint8_t *b, size_t n, unsigned type,
                    const uint8_t **nal, size_t *len)
{
    size_t pos = 0;

    while (next_nal(b, n, &pos, nal, len))
        if (((*nal)[0] >> 1 & 0x3fu) == type)
            return 1;
    return 0;
}

/* Check the two-byte NAL header of a parameter set and unescape its payload.
 * Returns the RBSP length, or 0 on a malformed NAL. */
static size_t nal_rbsp(const uint8_t *nal, size_t len, unsigned want_type,
                       uint8_t *rbsp, size_t cap)
{
    if (!nal || len < 3)
        return 0;
    if (nal[0] & 0x80u)                 /* forbidden_zero_bit */
        return 0;
    if (((nal[0] >> 1) & 0x3fu) != want_type)
        return 0;
    if ((nal[0] & 1u) != 0 || nal[1] != 0x01)   /* layer 0, temporal id + 1 */
        return 0;
    return unepb(nal + 2, len - 2, rbsp, cap);
}

/* --------------------------------------------------- the three parsers */
static int parse_vps(const uint8_t *nal, size_t len, struct vps_ref *v)
{
    uint8_t rbsp[64];
    struct br r;
    size_t rn = nal_rbsp(nal, len, 32, rbsp, sizeof rbsp);

    memset(v, 0, sizeof *v);
    if (!rn)
        return -1;
    r.p = rbsp; r.pos = 0; r.nbits = rn * 8; r.err = 0;

    v->vps_id = r_u(&r, 4);
    v->base_layer_internal = r_u(&r, 1);
    v->base_layer_available = r_u(&r, 1);
    v->max_layers_minus1 = r_u(&r, 6);
    v->max_sub_layers_minus1 = r_u(&r, 3);
    v->temporal_id_nesting = r_u(&r, 1);
    if (r_u(&r, 16) != 0xffff)              /* vps_reserved_0xffff_16bits */
        return -1;
    if (parse_ptl(&r, &v->ptl, v->max_sub_layers_minus1) != 0)
        return -1;
    v->sub_layer_ordering_info_present = r_u(&r, 1);
    /* With one sub-layer there is exactly one iteration whether the flag is
     * 0 or 1; the parser reads the same three elements either way. */
    v->max_dec_pic_buffering_minus1 = r_ue(&r);
    v->max_num_reorder_pics = r_ue(&r);
    v->max_latency_increase_plus1 = r_ue(&r);
    v->max_layer_id = r_u(&r, 6);
    v->num_layer_sets_minus1 = r_ue(&r);
    if (v->num_layer_sets_minus1 != 0)      /* multi-layer: not modelled */
        return -1;
    v->timing_info_present = r_u(&r, 1);
    if (v->timing_info_present)             /* VPS timing: not emitted */
        return -1;
    v->extension = r_u(&r, 1);
    if (v->extension)
        return -1;
    if (r_trailing(&r) != 0)
        return -1;
    return 0;
}

static int parse_sps(const uint8_t *nal, size_t len, struct sps_ref *s)
{
    uint8_t rbsp[128];
    struct br r;
    size_t rn = nal_rbsp(nal, len, 33, rbsp, sizeof rbsp);

    memset(s, 0, sizeof *s);
    if (!rn)
        return -1;
    r.p = rbsp; r.pos = 0; r.nbits = rn * 8; r.err = 0;

    s->vps_id = r_u(&r, 4);
    s->max_sub_layers_minus1 = r_u(&r, 3);
    s->temporal_id_nesting = r_u(&r, 1);
    if (parse_ptl(&r, &s->ptl, s->max_sub_layers_minus1) != 0)
        return -1;
    s->sps_id = r_ue(&r);
    s->chroma_format_idc = r_ue(&r);
    if (s->chroma_format_idc == 3)
        s->separate_colour_plane = r_u(&r, 1);
    s->width = r_ue(&r);
    s->height = r_ue(&r);
    s->conformance_window = r_u(&r, 1);
    if (s->conformance_window) {
        s->conf_win_left = r_ue(&r);
        s->conf_win_right = r_ue(&r);
        s->conf_win_top = r_ue(&r);
        s->conf_win_bottom = r_ue(&r);
    }
    s->bit_depth_luma_minus8 = r_ue(&r);
    s->bit_depth_chroma_minus8 = r_ue(&r);
    s->log2_max_poc_lsb_minus4 = r_ue(&r);
    s->sub_layer_ordering_info_present = r_u(&r, 1);
    s->max_dec_pic_buffering_minus1 = r_ue(&r);
    s->max_num_reorder_pics = r_ue(&r);
    s->max_latency_increase_plus1 = r_ue(&r);
    s->log2_min_cb_minus3 = r_ue(&r);
    s->log2_diff_max_min_cb = r_ue(&r);
    s->log2_min_tb_minus2 = r_ue(&r);
    s->log2_diff_max_min_tb = r_ue(&r);
    s->max_td_inter = r_ue(&r);
    s->max_td_intra = r_ue(&r);
    s->scaling_list_enabled = r_u(&r, 1);
    if (s->scaling_list_enabled)            /* the delta-coded lists: refused */
        return -1;
    s->amp_enabled = r_u(&r, 1);
    s->sao_enabled = r_u(&r, 1);
    s->pcm_enabled = r_u(&r, 1);
    if (s->pcm_enabled)                     /* PCM block: not modelled */
        return -1;
    s->num_st_rps = r_ue(&r);
    if (s->num_st_rps != 0)                 /* SPS-level RPS tables: refused */
        return -1;
    s->long_term_ref_pics_present = r_u(&r, 1);
    if (s->long_term_ref_pics_present)      /* the two arrays are not in VA-API */
        return -1;
    s->temporal_mvp_enabled = r_u(&r, 1);
    s->strong_intra_smoothing = r_u(&r, 1);
    if (r_u(&r, 1)) {                       /* vui_parameters_present_flag */
        if (parse_vui(&r, &s->vui) != 0)
            return -1;
    }
    s->extension_present = r_u(&r, 1);
    if (s->extension_present)
        return -1;
    if (r_trailing(&r) != 0)
        return -1;
    return 0;
}

static int parse_pps(const uint8_t *nal, size_t len, struct pps_ref *q)
{
    uint8_t rbsp[64];
    struct br r;
    size_t rn = nal_rbsp(nal, len, 34, rbsp, sizeof rbsp);

    memset(q, 0, sizeof *q);
    if (!rn)
        return -1;
    r.p = rbsp; r.pos = 0; r.nbits = rn * 8; r.err = 0;

    q->pps_id = r_ue(&r);
    q->sps_id = r_ue(&r);
    q->dependent_slice_segments_enabled = r_u(&r, 1);
    q->output_flag_present = r_u(&r, 1);
    q->num_extra_slice_header_bits = r_u(&r, 3);
    q->sign_data_hiding_enabled = r_u(&r, 1);
    q->cabac_init_present = r_u(&r, 1);
    q->num_ref_idx_l0_default_active_minus1 = r_ue(&r);
    q->num_ref_idx_l1_default_active_minus1 = r_ue(&r);
    q->init_qp_minus26 = r_se(&r);
    q->constrained_intra_pred = r_u(&r, 1);
    q->transform_skip_enabled = r_u(&r, 1);
    q->cu_qp_delta_enabled = r_u(&r, 1);
    if (q->cu_qp_delta_enabled)
        q->diff_cu_qp_delta_depth = r_ue(&r);
    q->cb_qp_offset = r_se(&r);
    q->cr_qp_offset = r_se(&r);
    q->slice_chroma_qp_offsets_present = r_u(&r, 1);
    q->weighted_pred = r_u(&r, 1);
    q->weighted_bipred = r_u(&r, 1);
    q->transquant_bypass_enabled = r_u(&r, 1);
    q->tiles_enabled = r_u(&r, 1);
    if (q->tiles_enabled)                   /* tile geometry: not modelled */
        return -1;
    q->entropy_coding_sync_enabled = r_u(&r, 1);
    q->loop_filter_across_slices_enabled = r_u(&r, 1);
    q->deblocking_filter_control_present = r_u(&r, 1);
    if (q->deblocking_filter_control_present) {
        q->deblocking_filter_override_enabled = r_u(&r, 1);
        q->deblocking_filter_disabled = r_u(&r, 1);
        if (!q->deblocking_filter_disabled) {
            q->beta_offset_div2 = r_se(&r);
            q->tc_offset_div2 = r_se(&r);
        }
    }
    q->scaling_list_data_present = r_u(&r, 1);
    if (q->scaling_list_data_present)       /* scaling_list_data(): refused */
        return -1;
    q->lists_modification_present = r_u(&r, 1);
    q->log2_parallel_merge_level_minus2 = r_ue(&r);
    q->slice_segment_header_extension_present = r_u(&r, 1);
    q->extension_present = r_u(&r, 1);
    if (q->extension_present)               /* range/SCC extensions: refused */
        return -1;
    if (r_trailing(&r) != 0)
        return -1;
    return 0;
}

/* Parse a buffer that holds exactly one VPS, one SPS and one PPS, in that
 * order - the shape tva_hevc_build_ps() emits. */
static int parse_ps_triple(const uint8_t *b, size_t n, struct ps_ref *r)
{
    static const unsigned want[3] = { 32, 33, 34 };
    const uint8_t *nal;
    size_t pos = 0, len;

    memset(r, 0, sizeof *r);
    for (unsigned k = 0; k < 3; k++) {
        if (!next_nal(b, n, &pos, &nal, &len))
            return -1;
        if (((nal[0] >> 1) & 0x3fu) != want[k])   /* also checks nal[0] */
            return -1;
        r->nal[k] = nal;
        r->nal_len[k] = len;
        if (k == 0 && parse_vps(nal, len, &r->vps) != 0)
            return -1;
        if (k == 1 && parse_sps(nal, len, &r->sps) != 0)
            return -1;
        if (k == 2 && parse_pps(nal, len, &r->pps) != 0)
            return -1;
    }
    if (next_nal(b, n, &pos, &nal, &len))       /* exactly three NAL units */
        return -1;
    return 0;
}

/* ------------------------------------- stream parameters -> VA parameters */
/* The VA profile that corresponds to general_profile_idc.  This is the
 * mapping an application (or ffmpeg) makes from the stream's own profile. */
static int profile_from_idc(unsigned idc, VAProfile *p)
{
    switch (idc) {
    case 1: *p = VAProfileHEVCMain;   return 1;
    case 2: *p = VAProfileHEVCMain10; return 1;
    default: return 0;
    }
}

/* Everything the builder takes from VAPictureParameterBufferHEVC.  Only the
 * fields the builder reads are filled in; the rest of a real parameter buffer
 * (the DPB, the slice parsing helpers) is not syntax and does not matter
 * here. */
static void pic_from_refs(VAPictureParameterBufferHEVC *p,
                          const struct sps_ref *s, const struct pps_ref *q)
{
    memset(p, 0, sizeof *p);
    p->pic_width_in_luma_samples = (uint16_t)s->width;
    p->pic_height_in_luma_samples = (uint16_t)s->height;

    p->pic_fields.bits.chroma_format_idc = s->chroma_format_idc;
    p->pic_fields.bits.separate_colour_plane_flag = s->separate_colour_plane;
    p->pic_fields.bits.amp_enabled_flag = s->amp_enabled;
    p->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag = s->sao_enabled;
    p->pic_fields.bits.scaling_list_enabled_flag = s->scaling_list_enabled;
    p->pic_fields.bits.pcm_enabled_flag = s->pcm_enabled;
    p->pic_fields.bits.strong_intra_smoothing_enabled_flag =
        s->strong_intra_smoothing;
    p->pic_fields.bits.sign_data_hiding_enabled_flag =
        q->sign_data_hiding_enabled;
    p->pic_fields.bits.constrained_intra_pred_flag = q->constrained_intra_pred;
    p->pic_fields.bits.transform_skip_enabled_flag = q->transform_skip_enabled;
    p->pic_fields.bits.cu_qp_delta_enabled_flag = q->cu_qp_delta_enabled;
    p->pic_fields.bits.weighted_pred_flag = q->weighted_pred;
    p->pic_fields.bits.weighted_bipred_flag = q->weighted_bipred;
    p->pic_fields.bits.transquant_bypass_enabled_flag =
        q->transquant_bypass_enabled;
    p->pic_fields.bits.tiles_enabled_flag = q->tiles_enabled;
    p->pic_fields.bits.entropy_coding_sync_enabled_flag =
        q->entropy_coding_sync_enabled;
    p->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag =
        q->loop_filter_across_slices_enabled;
    p->pic_fields.bits.pcm_loop_filter_disabled_flag = 0;

    p->bit_depth_luma_minus8 = s->bit_depth_luma_minus8;
    p->bit_depth_chroma_minus8 = s->bit_depth_chroma_minus8;
    p->sps_max_dec_pic_buffering_minus1 = s->max_dec_pic_buffering_minus1;
    p->log2_min_luma_coding_block_size_minus3 = s->log2_min_cb_minus3;
    p->log2_diff_max_min_luma_coding_block_size = s->log2_diff_max_min_cb;
    p->log2_min_transform_block_size_minus2 = s->log2_min_tb_minus2;
    p->log2_diff_max_min_transform_block_size = s->log2_diff_max_min_tb;
    p->max_transform_hierarchy_depth_inter = s->max_td_inter;
    p->max_transform_hierarchy_depth_intra = s->max_td_intra;
    p->init_qp_minus26 = (int8_t)q->init_qp_minus26;
    p->diff_cu_qp_delta_depth = q->diff_cu_qp_delta_depth;
    p->pps_cb_qp_offset = (int8_t)q->cb_qp_offset;
    p->pps_cr_qp_offset = (int8_t)q->cr_qp_offset;
    p->log2_parallel_merge_level_minus2 = q->log2_parallel_merge_level_minus2;

    p->slice_parsing_fields.bits.lists_modification_present_flag =
        q->lists_modification_present;
    p->slice_parsing_fields.bits.long_term_ref_pics_present_flag =
        s->long_term_ref_pics_present;
    p->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag =
        s->temporal_mvp_enabled;
    p->slice_parsing_fields.bits.cabac_init_present_flag = q->cabac_init_present;
    p->slice_parsing_fields.bits.output_flag_present_flag =
        q->output_flag_present;
    p->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag =
        q->dependent_slice_segments_enabled;
    p->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag =
        q->slice_chroma_qp_offsets_present;
    p->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag =
        q->deblocking_filter_override_enabled;
    p->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag =
        q->deblocking_filter_disabled;
    p->slice_parsing_fields.bits.slice_segment_header_extension_present_flag =
        q->slice_segment_header_extension_present;

    p->log2_max_pic_order_cnt_lsb_minus4 = s->log2_max_poc_lsb_minus4;
    p->num_short_term_ref_pic_sets = s->num_st_rps;
    p->num_long_term_ref_pic_sps = 0;
    p->num_ref_idx_l0_default_active_minus1 =
        q->num_ref_idx_l0_default_active_minus1;
    p->num_ref_idx_l1_default_active_minus1 =
        q->num_ref_idx_l1_default_active_minus1;
    p->pps_beta_offset_div2 = (int8_t)q->beta_offset_div2;
    p->pps_tc_offset_div2 = (int8_t)q->tc_offset_div2;
    p->num_extra_slice_header_bits = q->num_extra_slice_header_bits;
}

/* Everything the builder takes from tva_hevc_ps_extras. */
static void extras_from_refs(tva_hevc_ps_extras *x, const struct vps_ref *v,
                             const struct sps_ref *s, const struct pps_ref *q)
{
    memset(x, 0, sizeof *x);

    x->ptl.general_profile_space = v->ptl.profile_space;
    x->ptl.general_tier_flag = v->ptl.tier;
    x->ptl.general_profile_compatibility_flags = v->ptl.compat;
    x->ptl.general_progressive_source_flag = v->ptl.progressive;
    x->ptl.general_interlaced_source_flag = v->ptl.interlaced;
    x->ptl.general_non_packed_constraint_flag = v->ptl.non_packed;
    x->ptl.general_frame_only_constraint_flag = v->ptl.frame_only;
    x->ptl.general_level_idc = v->ptl.level_idc;

    x->vps_video_parameter_set_id = v->vps_id;
    x->sps_seq_parameter_set_id = s->sps_id;
    x->pps_pic_parameter_set_id = q->pps_id;

    x->vps_max_dec_pic_buffering_minus1 = v->max_dec_pic_buffering_minus1;
    x->vps_max_num_reorder_pics = v->max_num_reorder_pics;
    x->vps_max_latency_increase_plus1 = v->max_latency_increase_plus1;
    x->sps_max_num_reorder_pics = s->max_num_reorder_pics;
    x->sps_max_latency_increase_plus1 = s->max_latency_increase_plus1;

    x->vui.parameters_present_flag = s->vui.present;
    x->vui.aspect_ratio_info_present_flag = s->vui.aspect_ratio_info_present;
    x->vui.aspect_ratio_idc = s->vui.aspect_ratio_idc;
    x->vui.sar_width = (uint16_t)s->vui.sar_width;
    x->vui.sar_height = (uint16_t)s->vui.sar_height;
    x->vui.overscan_info_present_flag = s->vui.overscan_info_present;
    x->vui.overscan_appropriate_flag = s->vui.overscan_appropriate;
    x->vui.video_signal_type_present_flag = s->vui.video_signal_type_present;
    x->vui.video_format = s->vui.video_format;
    x->vui.video_full_range_flag = s->vui.video_full_range;
    x->vui.colour_description_present_flag = s->vui.colour_description_present;
    x->vui.colour_primaries = s->vui.colour_primaries;
    x->vui.transfer_characteristics = s->vui.transfer_characteristics;
    x->vui.matrix_coeffs = s->vui.matrix_coeffs;
    x->vui.chroma_loc_info_present_flag = s->vui.chroma_loc_info_present;
    x->vui.chroma_sample_loc_type_top_field = s->vui.chroma_sample_loc_type_top;
    x->vui.chroma_sample_loc_type_bottom_field =
        s->vui.chroma_sample_loc_type_bottom;
    x->vui.neutral_chroma_indication_flag = s->vui.neutral_chroma_indication;
    x->vui.field_seq_flag = s->vui.field_seq;
    x->vui.frame_field_info_present_flag = s->vui.frame_field_info_present;
    x->vui.default_display_window_flag = s->vui.default_display_window;
    x->vui.def_disp_win_left_offset = s->vui.ddw_left;
    x->vui.def_disp_win_right_offset = s->vui.ddw_right;
    x->vui.def_disp_win_top_offset = s->vui.ddw_top;
    x->vui.def_disp_win_bottom_offset = s->vui.ddw_bottom;
    x->vui.timing_info_present_flag = s->vui.timing_info_present;
    x->vui.num_units_in_tick = s->vui.num_units_in_tick;
    x->vui.time_scale = s->vui.time_scale;
    x->vui.poc_proportional_to_timing_flag = s->vui.poc_proportional;
    x->vui.num_ticks_poc_diff_one_minus1 =
        s->vui.num_ticks_poc_diff_one_minus1;
    x->vui.bitstream_restriction_flag = s->vui.bitstream_restriction;
    x->vui.tiles_fixed_structure_flag = s->vui.tiles_fixed_structure;
    x->vui.motion_vectors_over_pic_boundaries_flag = s->vui.mv_over_pic_boundaries;
    x->vui.restricted_ref_pic_lists_flag = s->vui.restricted_ref_pic_lists;
    x->vui.min_spatial_segmentation_idc =
        (uint16_t)s->vui.min_spatial_segmentation_idc;
    x->vui.max_bytes_per_pic_denom = (uint8_t)s->vui.max_bytes_per_pic_denom;
    x->vui.max_bits_per_min_cu_denom = (uint8_t)s->vui.max_bits_per_min_cu_denom;
    x->vui.log2_max_mv_length_horizontal =
        (uint8_t)s->vui.log2_max_mv_length_horizontal;
    x->vui.log2_max_mv_length_vertical =
        (uint8_t)s->vui.log2_max_mv_length_vertical;
}

/* ------------------------------------------------------- builder plumbing */
static size_t build(const VAPictureParameterBufferHEVC *p,
                    const tva_hevc_ps_extras *x, VAProfile prof,
                    uint8_t *out, size_t cap)
{
    return tva_hevc_build_ps(p, x, prof, out, cap);
}

/* Build and require the result to be exactly one VPS, SPS and PPS that the
 * reference parser accepts. */
static int build_ok(const VAPictureParameterBufferHEVC *p,
                    const tva_hevc_ps_extras *x, VAProfile prof)
{
    uint8_t b[TVA_HEVC_PS_MAX];
    struct ps_ref r;
    size_t n = build(p, x, prof, b, sizeof b);

    if (!n || n > sizeof b)
        return 0;
    return parse_ps_triple(b, n, &r) == 0;
}

/* Parse -> VA parameters -> build must reproduce the same bytes.  This is
 * what makes the byte-exact result a statement about the builder rather than
 * about two copies of a constant. */
static int rebuild_matches(const uint8_t *bytes, size_t n,
                           const struct ps_ref *r)
{
    VAPictureParameterBufferHEVC p;
    tva_hevc_ps_extras x;
    VAProfile prof;
    uint8_t out[TVA_HEVC_PS_MAX];
    size_t n2;

    if (!profile_from_idc(r->sps.ptl.profile_idc, &prof))
        return 0;
    pic_from_refs(&p, &r->sps, &r->pps);
    extras_from_refs(&x, &r->vps, &r->sps, &r->pps);
    n2 = build(&p, &x, prof, out, sizeof out);
    return n2 == n && memcmp(out, bytes, n) == 0;
}

static size_t first_diff(const uint8_t *a, const uint8_t *b, size_t na,
                         size_t nb)
{
    size_t n = na < nb ? na : nb;

    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return i;
    return n;
}

/* One line describing why two NAL units differ, or "N bytes identical". */
static void diff_detail(char *d, size_t cap, const uint8_t *built, size_t nb,
                        const uint8_t *stream, size_t ns)
{
    size_t at = first_diff(built, stream, nb, ns);

    if (nb == ns && at == nb)
        snprintf(d, cap, "%zu bytes identical", nb);
    else
        snprintf(d, cap, "built %zu, stream %zu, first diff at %zu "
                 "(built %02x, stream %02x)", nb, ns, at,
                 at < nb ? built[at] : 0, at < ns ? stream[at] : 0);
}

/* ------------------------------------------------------- stream plumbing */
static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    size_t got;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len = got;
    return buf;
}

/* ----------------------------------------------- stream-derived baseline */
/* The negative cases below perturb these instead of a hand-written fixture:
 * starting from a real encoder's values means each case changes exactly one
 * thing, and the baseline is proven valid by the byte-exact test above. */
static VAPictureParameterBufferHEVC g_pic;
static tva_hevc_ps_extras g_extras;
static VAProfile g_profile;

/* One-line negative case. */
#define REFUSE(name, what) do {                                         \
        VAPictureParameterBufferHEVC p_ = g_pic;                        \
        tva_hevc_ps_extras x_ = g_extras;                               \
        what;                                                           \
        check(name, build_ok(&p_, &x_, g_profile) == 0, "");             \
    } while (0)

/* --------------------------------------------------------------- main --- */
int main(int argc, char **argv)
{
    uint8_t *file = NULL;
    size_t file_len = 0;
    const uint8_t *nal;
    size_t nal_len;
    int have_vps, have_sps, have_pps;

    if (argc > 1)
        file = read_file(argv[1], &file_len);
    for (size_t k = 0; !file && k < sizeof k_paths / sizeof *k_paths; k++)
        file = read_file(k_paths[k], &file_len);
    if (!file) {
        printf("  cannot open testdata/hevc_2k.h265\n  RESULT: FAIL\n");
        return 1;
    }

    /* ------------------------------------ the stream's own parameter sets */
    have_vps = find_nal(file, file_len, 32, &nal, &nal_len);
    check("SAMPLE-HAS-VPS", have_vps, have_vps ? "" : "no nal_unit_type 32");
    if (!have_vps) {
        free(file);
        printf("\n  RESULT: FAIL\n");
        return 1;
    }
    struct ps_ref stream;
    memset(&stream, 0, sizeof stream);
    stream.nal[0] = nal;
    stream.nal_len[0] = nal_len;
    int vps_ok = parse_vps(nal, nal_len, &stream.vps) == 0;
    check("STREAM-VPS-PARSES", vps_ok, vps_ok ? "" : "VPS did not parse");

    have_sps = find_nal(file, file_len, 33, &nal, &nal_len);
    check("SAMPLE-HAS-SPS", have_sps, have_sps ? "" : "no nal_unit_type 33");
    int sps_ok = have_sps && parse_sps(nal, nal_len, &stream.sps) == 0;
    if (have_sps) {
        stream.nal[1] = nal;
        stream.nal_len[1] = nal_len;
    }
    {
        char d[160];
        if (sps_ok)
            snprintf(d, sizeof d,
                     "%ux%u, profile %u, level %u, %u-bit, ids %u/%u",
                     stream.sps.width, stream.sps.height,
                     stream.sps.ptl.profile_idc, stream.sps.ptl.level_idc,
                     8 + stream.sps.bit_depth_luma_minus8,
                     stream.vps.vps_id, stream.sps.sps_id);
        else
            snprintf(d, sizeof d, "SPS did not parse");
        check("STREAM-SPS-PARSES", sps_ok, d);
    }

    have_pps = find_nal(file, file_len, 34, &nal, &nal_len);
    check("SAMPLE-HAS-PPS", have_pps, have_pps ? "" : "no nal_unit_type 34");
    int pps_ok = have_pps && parse_pps(nal, nal_len, &stream.pps) == 0;
    if (have_pps) {
        stream.nal[2] = nal;
        stream.nal_len[2] = nal_len;
    }
    check("STREAM-PPS-PARSES", pps_ok, pps_ok ? "" : "PPS did not parse");

    if (!vps_ok || !sps_ok || !pps_ok) {
        free(file);
        printf("\n  RESULT: FAIL\n");
        return 1;
    }

    /* State what the builder deliberately does not emit, instead of silently
     * tolerating it.  On the shipped sample all of it is absent, so the byte
     * comparison below is total: every byte of all three NAL units is
     * accounted for by syntax the builder writes. */
    {
        /* HRD, scaling lists, PCM, SPS-level RPS tables, long-term
         * references, tiles and the extension blocks are refused by the
         * reference parser, so they cannot reach this point.  What is left
         * are the elements the builder declares rather than copies. */
        int plain = stream.sps.conformance_window == 0 &&
                    stream.sps.extension_present == 0 &&
                    stream.pps.extension_present == 0 &&
                    stream.vps.timing_info_present == 0 &&
                    stream.vps.extension == 0;
        check("STREAM-NO-UNMODELLED-SYNTAX", plain,
              plain ? "no crop or extension or VPS timing: compare is total"
                    : "stream signals syntax the builder does not emit");
    }

    /* ---------------------------------------------- the byte-exact test */
    {
        char d[224];
        int idc_ok = profile_from_idc(stream.sps.ptl.profile_idc, &g_profile);

        check("STREAM-PROFILE-IS-MODELLED", idc_ok,
              idc_ok ? "Main or Main 10" : "profile outside this builder");

        if (!idc_ok) {
            free(file);
            printf("\n  RESULT: FAIL\n");
            return 1;
        }
        pic_from_refs(&g_pic, &stream.sps, &stream.pps);
        extras_from_refs(&g_extras, &stream.vps, &stream.sps, &stream.pps);

        uint8_t built[TVA_HEVC_PS_MAX];
        struct ps_ref b;
        size_t n = build(&g_pic, &g_extras, g_profile, built, sizeof built);
        int ok = n > 0 && n <= sizeof built && parse_ps_triple(built, n, &b) == 0;

        snprintf(d, sizeof d, "%zu bytes, VPS+SPS+PPS", n);
        check("BUILD-FROM-VA-BUFFER", ok, ok ? d : "builder refused");
        if (ok) {
            size_t total_stream = 0;
            int all = 1;

            for (unsigned k = 0; k < 3; k++) {
                static const char *names[3] = {
                    "VPS-BYTE-EXACT-VS-STREAM",
                    "SPS-BYTE-EXACT-VS-STREAM",
                    "PPS-BYTE-EXACT-VS-STREAM",
                };
                int same = b.nal_len[k] == stream.nal_len[k] &&
                           memcmp(b.nal[k], stream.nal[k], b.nal_len[k]) == 0;
                diff_detail(d, sizeof d, b.nal[k], b.nal_len[k],
                            stream.nal[k], stream.nal_len[k]);
                check(names[k], same, d);
                all &= same;
                total_stream += stream.nal_len[k];
            }
            snprintf(d, sizeof d, "%zu stream bytes, %zu elements",
                     total_stream, n);
            check("ALL-THREE-IDENTICAL", all, all ? d : "see the three above");

            /* Framing: each NAL unit is preceded by a four-byte start code.
             * The gap between one NAL's last byte and the next NAL's first
             * byte is exactly the start code, so four bytes means 00 00 00 01
             * and three would mean 00 00 01.  The headers themselves (type,
             * nuh_layer_id 0, nuh_temporal_id_plus1 1) were checked by
             * parse_ps_triple(). */
            {
                int gap = n > 12 && built[0] == 0 && built[1] == 0 &&
                          built[2] == 0 && built[3] == 1 &&
                          b.nal[0] == built + 4 &&
                          b.nal[1] == b.nal[0] + b.nal_len[0] + 4 &&
                          b.nal[2] == b.nal[1] + b.nal_len[1] + 4 &&
                          b.nal[2] + b.nal_len[2] == built + n;
                check("ANNEX-B-4-BYTE-START-CODES", gap,
                      gap ? "three 00 00 00 01 start codes, no gaps"
                          : "bad start code length or trailing bytes");
            }
            check("REBUILD-STABLE", rebuild_matches(built, n, &b),
                  "parse -> rebuild is identical");
        } else {
            check("ALL-THREE-IDENTICAL", 0, "no output to compare");
        }
    }

    /* ------------------------------------------- entry contract / caps */
    {
        uint8_t out[TVA_HEVC_PS_MAX];
        size_t need;

        check("NULL-PIC",
              build(NULL, &g_extras, g_profile, out, sizeof out) == 0, "");
        check("NULL-EXTRAS",
              build(&g_pic, NULL, g_profile, out, sizeof out) == 0, "");
        check("NULL-OUT",
              build(&g_pic, &g_extras, g_profile, NULL, sizeof out) == 0, "");
        check("CAP-ZERO", build(&g_pic, &g_extras, g_profile, out, 0) == 0, "");

        need = build(&g_pic, &g_extras, g_profile, out, sizeof out);
        {
            char d[64];
            snprintf(d, sizeof d, "needed=%zu max=%d", need,
                     TVA_HEVC_PS_MAX);
            check("SIZE-WITHIN-BOUND", need > 0 && need <= TVA_HEVC_PS_MAX, d);
        }

        {
            uint8_t exact[TVA_HEVC_PS_MAX];
            int ok = need > 0 &&
                     build(&g_pic, &g_extras, g_profile, exact, need) == need &&
                     memcmp(exact, out, need) == 0;
            check("CAP-EXACT", ok, "exact capacity succeeds");
        }
        {
            /* The documented bound has to hold for the largest thing this
             * builder can be asked for: a 65535x65535 picture with every
             * optional VUI element present and every field at its maximum.
             * A bound that is only checked against the sample would be a
             * guess, and a caller sizing its buffer from it would be
             * overflowed by a different stream. */
            VAPictureParameterBufferHEVC p = g_pic;
            tva_hevc_ps_extras x = g_extras;
            uint8_t big[TVA_HEVC_PS_MAX];
            struct ps_ref r;
            char d[96];
            size_t n;

            p.pic_width_in_luma_samples = 65535;
            p.pic_height_in_luma_samples = 65535;
            p.log2_min_luma_coding_block_size_minus3 = 3;
            p.log2_diff_max_min_luma_coding_block_size = 0;
            p.log2_min_transform_block_size_minus2 = 3;
            p.log2_diff_max_min_transform_block_size = 0;
            p.max_transform_hierarchy_depth_inter = 1;
            p.max_transform_hierarchy_depth_intra = 1;
            p.diff_cu_qp_delta_depth = 0;
            p.log2_parallel_merge_level_minus2 = 4;
            p.log2_max_pic_order_cnt_lsb_minus4 = 12;
            p.sps_max_dec_pic_buffering_minus1 = 15;
            p.num_ref_idx_l0_default_active_minus1 = 14;
            p.num_ref_idx_l1_default_active_minus1 = 14;
            p.num_extra_slice_header_bits = 7;
            p.init_qp_minus26 = 25;
            p.pps_cb_qp_offset = 12;
            p.pps_cr_qp_offset = 12;
            x.sps_max_num_reorder_pics = 15;
            x.sps_max_latency_increase_plus1 = 0x3FFFFFFFu;
            x.vps_max_dec_pic_buffering_minus1 = 15;
            x.vps_max_num_reorder_pics = 15;
            x.vps_max_latency_increase_plus1 = 0x3FFFFFFFu;
            x.vui.aspect_ratio_info_present_flag = 1;
            x.vui.aspect_ratio_idc = 255;
            x.vui.sar_width = 65535;
            x.vui.sar_height = 65535;
            x.vui.overscan_info_present_flag = 1;
            x.vui.overscan_appropriate_flag = 1;
            x.vui.video_signal_type_present_flag = 1;
            x.vui.video_format = 5;
            x.vui.video_full_range_flag = 1;
            x.vui.colour_description_present_flag = 1;
            x.vui.colour_primaries = 255;
            x.vui.transfer_characteristics = 255;
            x.vui.matrix_coeffs = 255;
            x.vui.chroma_loc_info_present_flag = 1;
            x.vui.chroma_sample_loc_type_top_field = 5;
            x.vui.chroma_sample_loc_type_bottom_field = 5;
            x.vui.neutral_chroma_indication_flag = 1;
            x.vui.field_seq_flag = 1;
            x.vui.frame_field_info_present_flag = 1;
            x.vui.default_display_window_flag = 1;
            x.vui.def_disp_win_left_offset = 65535;
            x.vui.def_disp_win_right_offset = 65535;
            x.vui.def_disp_win_top_offset = 65535;
            x.vui.def_disp_win_bottom_offset = 65535;
            x.vui.timing_info_present_flag = 1;
            x.vui.num_units_in_tick = 0xFFFFFFFFu;
            x.vui.time_scale = 0xFFFFFFFFu;
            x.vui.poc_proportional_to_timing_flag = 1;
            x.vui.num_ticks_poc_diff_one_minus1 = 0x3FFFFFFFu;
            x.vui.bitstream_restriction_flag = 1;
            x.vui.tiles_fixed_structure_flag = 1;
            x.vui.motion_vectors_over_pic_boundaries_flag = 1;
            x.vui.restricted_ref_pic_lists_flag = 1;
            x.vui.min_spatial_segmentation_idc = 4095;
            x.vui.max_bytes_per_pic_denom = 16;
            x.vui.max_bits_per_min_cu_denom = 16;
            x.vui.log2_max_mv_length_horizontal = 16;
            x.vui.log2_max_mv_length_vertical = 16;

            n = build(&p, &x, g_profile, big, sizeof big);
            snprintf(d, sizeof d, "worst case %zu bytes, bound %d", n,
                     TVA_HEVC_PS_MAX);
            check("MAX-SIZE-WITHIN-BOUND",
                  n > 0 && n <= TVA_HEVC_PS_MAX &&
                  parse_ps_triple(big, n, &r) == 0, d);
            check("MAX-SIZE-WITHIN-BOUND-STABLE",
                  n > 0 && rebuild_matches(big, n, &r),
                  "parse -> rebuild is identical");
        }
        {
            /* One byte short: refuse, and leave the caller's buffer alone. */
            uint8_t guard[TVA_HEVC_PS_MAX];
            size_t r;
            int clean;

            memset(guard, 0xA5, sizeof guard);
            r = need > 0
                ? build(&g_pic, &g_extras, g_profile, guard, need - 1)
                : 1;
            clean = (r == 0);
            for (size_t k = 0; k < sizeof guard; k++)
                if (guard[k] != 0xA5)
                    clean = 0;
            check("CAP-ONE-SHORT", clean, "refused, buffer untouched");
        }
        {
            /* A rejected build must not leave a partial triple behind. */
            uint8_t guard[TVA_HEVC_PS_MAX];
            tva_hevc_ps_extras bad = g_extras;
            size_t r;
            int clean;

            memset(guard, 0xA5, sizeof guard);
            bad.ptl.general_level_idc = 31;         /* not a level */
            r = build(&g_pic, &bad, g_profile, guard, sizeof guard);
            clean = (r == 0);
            for (size_t k = 0; k < sizeof guard; k++)
                if (guard[k] != 0xA5)
                    clean = 0;
            check("FAIL-ATOMIC-SENTINEL", clean, "buffer untouched");
        }
    }

    /* -------------------------------------------------- refused inputs --- */
    {
        VAPictureParameterBufferHEVC p = g_pic;
        uint8_t out[TVA_HEVC_PS_MAX];
        int ok = tva_hevc_build_ps(&p, &g_extras, VAProfileHEVCMain12,
                                   out, sizeof out) == 0;
        check("PROFILE-MAIN12", ok, "");
        ok = tva_hevc_build_ps(&p, &g_extras, VAProfileNone,
                               out, sizeof out) == 0;
        check("PROFILE-NONE", ok, "");
    }

    /* The picture buffer: one field at a time. */
    REFUSE("ZEROED-PIC", (memset(&p_, 0, sizeof p_)));
    REFUSE("DIM-W-ZERO", (p_.pic_width_in_luma_samples = 0));
    REFUSE("DIM-H-ZERO", (p_.pic_height_in_luma_samples = 0));
    REFUSE("CHROMA-4-4-4", (p_.pic_fields.bits.chroma_format_idc = 3));
    REFUSE("SEPARATE-COLOUR-PLANE",
           (p_.pic_fields.bits.separate_colour_plane_flag = 1));
    /* These four are written against the profile and block sizes the sample
     * actually declares, so they stay refusals whatever argv[1] is. */
    REFUSE("BIT-DEPTH-VS-PROFILE",
           (p_.bit_depth_luma_minus8 =
            (uint8_t)(p_.bit_depth_luma_minus8 ? 0 : 2)));
    REFUSE("CHROMA-BIT-DEPTH-DIFFERS",
           (p_.bit_depth_chroma_minus8 =
            (uint8_t)(p_.bit_depth_luma_minus8 ? 0 : 2)));
    REFUSE("SCALING-LISTS",
           (p_.pic_fields.bits.scaling_list_enabled_flag = 1));
    REFUSE("PCM", (p_.pic_fields.bits.pcm_enabled_flag = 1));
    REFUSE("SPS-RPS-TABLE", (p_.num_short_term_ref_pic_sets = 1));
    REFUSE("LONG-TERM-REFS",
           (p_.slice_parsing_fields.bits.long_term_ref_pics_present_flag = 1));
    REFUSE("TILES", (p_.pic_fields.bits.tiles_enabled_flag = 1));
    REFUSE("PIC-RESERVED-BITS", (p_.pic_fields.bits.ReservedBits = 1));
    REFUSE("SLICE-RESERVED-BITS",
           (p_.slice_parsing_fields.bits.ReservedBits = 1));
    REFUSE("CB-SIZE-RANGE", (p_.log2_min_luma_coding_block_size_minus3 = 4));
    REFUSE("CTB-TOO-BIG",
           (p_.log2_diff_max_min_luma_coding_block_size = 7));
    REFUSE("TB-SIZE-RANGE", (p_.log2_min_transform_block_size_minus2 = 4));
    REFUSE("TB-ABOVE-CTB",
           (p_.log2_diff_max_min_transform_block_size = 6));
    REFUSE("TD-DEPTH-TOO-DEEP",
           (p_.max_transform_hierarchy_depth_intra = 6));
    REFUSE("TD-INTER-TOO-DEEP",
           (p_.max_transform_hierarchy_depth_inter = 6));
    REFUSE("POC-LSB-RANGE", (p_.log2_max_pic_order_cnt_lsb_minus4 = 13));
    REFUSE("DPB-RANGE", (p_.sps_max_dec_pic_buffering_minus1 = 16));
    REFUSE("REF-IDX-RANGE", (p_.num_ref_idx_l0_default_active_minus1 = 15));
    REFUSE("REF-IDX-L1-RANGE", (p_.num_ref_idx_l1_default_active_minus1 = 15));
    REFUSE("INIT-QP-RANGE", (p_.init_qp_minus26 = 26));
    REFUSE("INIT-QP-BELOW-RANGE",
           (p_.init_qp_minus26 =
            (int8_t)(-27 - 6 * p_.bit_depth_luma_minus8)));
    REFUSE("DIFF-QP-DEPTH-RANGE",
           (p_.diff_cu_qp_delta_depth =
            (uint8_t)(p_.log2_diff_max_min_luma_coding_block_size + 1)));
    REFUSE("CB-QP-OFFSET-RANGE", (p_.pps_cb_qp_offset = 13));
    REFUSE("CR-QP-OFFSET-RANGE", (p_.pps_cr_qp_offset = -13));
    REFUSE("BETA-RANGE", (p_.pps_beta_offset_div2 = 7));
    REFUSE("TC-RANGE", (p_.pps_tc_offset_div2 = -7));
    REFUSE("BETA-WITH-FILTER-DISABLED",
           (p_.pps_beta_offset_div2 = 1,
            p_.slice_parsing_fields.bits.pps_disable_deblocking_filter_flag = 1));
    REFUSE("PARALLEL-MERGE-RANGE",
           (p_.log2_parallel_merge_level_minus2 =
            (uint8_t)(2 + p_.log2_min_luma_coding_block_size_minus3 +
                      p_.log2_diff_max_min_luma_coding_block_size)));
    REFUSE("EXTRA-SLICE-BITS-RANGE", (p_.num_extra_slice_header_bits = 8));

    /* The extras: the fields VA-API does not carry. */
    REFUSE("COMPAT-MISSING-OWN-PROFILE",
           (x_.ptl.general_profile_compatibility_flags = 0));
    REFUSE("COMPAT-REXT-BRANCH",
           (x_.ptl.general_profile_compatibility_flags |= 1u << 5));
    REFUSE("BAD-LEVEL", (x_.ptl.general_level_idc = 31));
    REFUSE("BAD-TIER", (x_.ptl.general_tier_flag = 2));
    REFUSE("BAD-PROFILE-SPACE", (x_.ptl.general_profile_space = 4));
    REFUSE("BAD-SOURCE-FLAG", (x_.ptl.general_progressive_source_flag = 2));
    REFUSE("VPS-ID-RANGE", (x_.vps_video_parameter_set_id = 16));
    REFUSE("SPS-ID-RANGE", (x_.sps_seq_parameter_set_id = 16));
    REFUSE("PPS-ID-RANGE", (x_.pps_pic_parameter_set_id = 64));
    REFUSE("VPS-DPB-RANGE", (x_.vps_max_dec_pic_buffering_minus1 = 16));
    REFUSE("VPS-REORDER-ABOVE-DPB",
           (x_.vps_max_num_reorder_pics =
            (uint8_t)(x_.vps_max_dec_pic_buffering_minus1 + 1)));
    REFUSE("SPS-REORDER-ABOVE-DPB",
           (x_.sps_max_num_reorder_pics =
            (uint8_t)(p_.sps_max_dec_pic_buffering_minus1 + 1)));
    REFUSE("VPS-LATENCY-RANGE", (x_.vps_max_latency_increase_plus1 = 0x40000000u));
    REFUSE("SPS-LATENCY-RANGE", (x_.sps_max_latency_increase_plus1 = 0x40000000u));

    /* The VUI. */
    REFUSE("VUI-BAD-VIDEO-FORMAT",
           (x_.vui.video_signal_type_present_flag = 1,
            x_.vui.video_format = 6));
    REFUSE("VUI-SAR-ZERO",
           (x_.vui.aspect_ratio_info_present_flag = 1,
            x_.vui.aspect_ratio_idc = 255, x_.vui.sar_width = 0,
            x_.vui.sar_height = 1));
    REFUSE("VUI-TICK-ZERO",
           (x_.vui.timing_info_present_flag = 1,
            x_.vui.num_units_in_tick = 0, x_.vui.time_scale = 30));
    REFUSE("VUI-TIME-SCALE-ZERO",
           (x_.vui.timing_info_present_flag = 1,
            x_.vui.num_units_in_tick = 1, x_.vui.time_scale = 0));
    REFUSE("VUI-FLAG-RANGE", (x_.vui.field_seq_flag = 2));
    REFUSE("VUI-SEGMENTATION-RANGE",
           (x_.vui.bitstream_restriction_flag = 1,
            x_.vui.min_spatial_segmentation_idc = 4096));
    REFUSE("VUI-MV-LENGTH-RANGE",
           (x_.vui.bitstream_restriction_flag = 1,
            x_.vui.log2_max_mv_length_horizontal = 17));
    REFUSE("VUI-CHROMA-LOC-RANGE",
           (x_.vui.chroma_loc_info_present_flag = 1,
            x_.vui.chroma_sample_loc_type_top_field = 6));
    REFUSE("VUI-DDW-OFFSET-RANGE",
           (x_.vui.default_display_window_flag = 1,
            x_.vui.def_disp_win_right_offset = 65536));
    REFUSE("VUI-PRESENT-FLAG-RANGE", (x_.vui.parameters_present_flag = 2));
    REFUSE("VUI-BYTES-DENOM-RANGE",
           (x_.vui.bitstream_restriction_flag = 1,
            x_.vui.max_bytes_per_pic_denom = 17));

    /* ---------------------------------- branches the sample does not use */
    {
        VAPictureParameterBufferHEVC p;
        tva_hevc_ps_extras x;
        uint8_t b[TVA_HEVC_PS_MAX];
        struct ps_ref r;
        size_t n;
        char d[160];
        int ok;

        /* Main 10: profile 2, 10-bit, 4:2:0.  Nothing else changes; the
         * profile_tier_level() constraint branch is the same one Main uses,
         * which is why the same builder serves both.  Verified against a
         * real x265 Main 10 stream during development. */
        p = g_pic;
        x = g_extras;
        p.bit_depth_luma_minus8 = 2;
        p.bit_depth_chroma_minus8 = 2;
        p.init_qp_minus26 = -30;        /* legal for 10 bit, not for 8 */
        x.ptl.general_profile_compatibility_flags = 1u << 2;
        n = build(&p, &x, VAProfileHEVCMain10, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0;
        ok = ok && r.sps.ptl.profile_idc == 2 &&
             r.sps.bit_depth_luma_minus8 == 2 && r.sps.sps_id == 0;
        snprintf(d, sizeof d, "%zu bytes, 10-bit, init_qp_minus26 %d",
                 n, r.pps.init_qp_minus26);
        check("RT-MAIN10", ok, ok ? d : "build/parse mismatch");
        check("RT-MAIN10-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* The ids belong to the caller: the SPS must reference the VPS that
         * is emitted and the PPS the SPS, whatever those ids are.  This is
         * what makes the synthesised triple referenceable by the slice
         * headers the driver forwards. */
        p = g_pic;
        x = g_extras;
        x.vps_video_parameter_set_id = 3;
        x.sps_seq_parameter_set_id = 2;
        x.pps_pic_parameter_set_id = 5;
        n = build(&p, &x, g_profile, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0;
        ok = ok && r.vps.vps_id == 3 && r.sps.vps_id == 3 &&
             r.sps.sps_id == 2 && r.pps.sps_id == 2 && r.pps.pps_id == 5;
        snprintf(d, sizeof d, "%zu bytes, ids 3/2/5", n);
        check("RT-NONZERO-IDS", ok, ok ? d : "build/parse mismatch");
        check("RT-NONZERO-IDS-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* Every optional VUI branch at once: EXTENDED_SAR, overscan, a colour
         * description, chroma location, a default display window,
         * POC-proportional timing and bitstream restriction. */
        p = g_pic;
        x = g_extras;
        x.vui.aspect_ratio_info_present_flag = 1;
        x.vui.aspect_ratio_idc = 255;
        x.vui.sar_width = 4;
        x.vui.sar_height = 3;
        x.vui.overscan_info_present_flag = 1;
        x.vui.overscan_appropriate_flag = 1;
        x.vui.video_signal_type_present_flag = 1;
        x.vui.video_format = 5;
        x.vui.video_full_range_flag = 0;
        x.vui.colour_description_present_flag = 1;
        x.vui.colour_primaries = 1;
        x.vui.transfer_characteristics = 1;
        x.vui.matrix_coeffs = 5;
        x.vui.chroma_loc_info_present_flag = 1;
        x.vui.chroma_sample_loc_type_top_field = 2;
        x.vui.chroma_sample_loc_type_bottom_field = 3;
        x.vui.neutral_chroma_indication_flag = 1;
        x.vui.field_seq_flag = 1;
        x.vui.frame_field_info_present_flag = 1;
        x.vui.default_display_window_flag = 1;
        x.vui.def_disp_win_left_offset = 1;
        x.vui.def_disp_win_right_offset = 2;
        x.vui.def_disp_win_top_offset = 3;
        x.vui.def_disp_win_bottom_offset = 4;
        x.vui.timing_info_present_flag = 1;
        x.vui.num_units_in_tick = 1001;
        x.vui.time_scale = 30000;
        x.vui.poc_proportional_to_timing_flag = 1;
        x.vui.num_ticks_poc_diff_one_minus1 = 7;
        x.vui.bitstream_restriction_flag = 1;
        x.vui.tiles_fixed_structure_flag = 1;
        x.vui.motion_vectors_over_pic_boundaries_flag = 1;
        x.vui.restricted_ref_pic_lists_flag = 1;
        x.vui.min_spatial_segmentation_idc = 4095;
        x.vui.max_bytes_per_pic_denom = 16;
        x.vui.max_bits_per_min_cu_denom = 16;
        x.vui.log2_max_mv_length_horizontal = 16;
        x.vui.log2_max_mv_length_vertical = 16;
        n = build(&p, &x, g_profile, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0;
        ok = ok && r.sps.vui.present && r.sps.vui.aspect_ratio_idc == 255 &&
             r.sps.vui.sar_width == 4 && r.sps.vui.sar_height == 3 &&
             r.sps.vui.overscan_appropriate == 1 &&
             r.sps.vui.colour_description_present == 1 &&
             r.sps.vui.colour_primaries == 1 &&
             r.sps.vui.transfer_characteristics == 1 &&
             r.sps.vui.matrix_coeffs == 5 &&
             r.sps.vui.chroma_sample_loc_type_top == 2 &&
             r.sps.vui.chroma_sample_loc_type_bottom == 3 &&
             r.sps.vui.neutral_chroma_indication == 1 &&
             r.sps.vui.field_seq == 1 &&
             r.sps.vui.frame_field_info_present == 1 &&
             r.sps.vui.ddw_right == 2 && r.sps.vui.ddw_bottom == 4 &&
             r.sps.vui.num_units_in_tick == 1001 &&
             r.sps.vui.time_scale == 30000 &&
             r.sps.vui.poc_proportional == 1 &&
             r.sps.vui.num_ticks_poc_diff_one_minus1 == 7 &&
             r.sps.vui.min_spatial_segmentation_idc == 4095 &&
             r.sps.vui.max_bytes_per_pic_denom == 16 &&
             r.sps.vui.log2_max_mv_length_vertical == 16;
        snprintf(d, sizeof d, "%zu bytes, every VUI block present", n);
        check("RT-VUI-FULL", ok, ok ? d : "build/parse mismatch");
        check("RT-VUI-FULL-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* VUI absent: the SPS must still be a complete SPS. */
        p = g_pic;
        x = g_extras;
        x.vui.parameters_present_flag = 0;
        n = build(&p, &x, g_profile, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0 && !r.sps.vui.present &&
             r.sps.vui.timing_info_present == 0;
        snprintf(d, sizeof d, "%zu bytes, no VUI", n);
        check("RT-VUI-ABSENT", ok, ok ? d : "build/parse mismatch");
        check("RT-VUI-ABSENT-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* deblocking_filter_control_present has no VA-API field; when the
         * filter is wrapped and offset, the builder must emit the block, and
         * the offsets must survive. */
        p = g_pic;
        x = g_extras;
        p.slice_parsing_fields.bits.deblocking_filter_override_enabled_flag = 1;
        p.pps_beta_offset_div2 = -6;
        p.pps_tc_offset_div2 = 6;
        n = build(&p, &x, g_profile, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0;
        ok = ok && r.pps.deblocking_filter_control_present == 1 &&
             r.pps.deblocking_filter_override_enabled == 1 &&
             r.pps.deblocking_filter_disabled == 0 &&
             r.pps.beta_offset_div2 == -6 && r.pps.tc_offset_div2 == 6;
        snprintf(d, sizeof d, "%zu bytes, wrapped, beta/tc -6/6", n);
        check("RT-DEBLOCK-ON", ok, ok ? d : "build/parse mismatch");
        check("RT-DEBLOCK-ON-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* Filter disabled: beta/tc are not coded at all, so zero offsets are
         * not a contradiction, and the block is still present. */
        p = g_pic;
        x = g_extras;
        p.slice_parsing_fields.bits.pps_disable_deblocking_filter_flag = 1;
        n = build(&p, &x, g_profile, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0;
        ok = ok && r.pps.deblocking_filter_control_present == 1 &&
             r.pps.deblocking_filter_disabled == 1 &&
             r.pps.beta_offset_div2 == 0 && r.pps.tc_offset_div2 == 0;
        snprintf(d, sizeof d, "%zu bytes, disabled", n);
        check("RT-DEBLOCK-DISABLED", ok, ok ? d : "build/parse mismatch");
        check("RT-DEBLOCK-DISABLED-STABLE",
              ok && rebuild_matches(b, n, &r), "");

        /* Proprietary profile space, high tier, the highest level, and PPS
         * flags the sample leaves at zero. */
        p = g_pic;
        x = g_extras;
        x.ptl.general_profile_space = 1;
        x.ptl.general_tier_flag = 1;
        x.ptl.general_level_idc = 186;
        p.num_extra_slice_header_bits = 3;
        p.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag = 1;
        p.slice_parsing_fields.bits.output_flag_present_flag = 1;
        p.slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag = 1;
        p.slice_parsing_fields.bits.slice_segment_header_extension_present_flag = 1;
        p.slice_parsing_fields.bits.cabac_init_present_flag = 1;
        p.slice_parsing_fields.bits.lists_modification_present_flag = 1;
        p.pps_cb_qp_offset = -12;
        p.pps_cr_qp_offset = 12;
        p.init_qp_minus26 = 25;
        p.num_ref_idx_l0_default_active_minus1 = 14;
        p.num_ref_idx_l1_default_active_minus1 = 14;
        p.pic_fields.bits.cu_qp_delta_enabled_flag = 0;     /* depth not coded */
        p.diff_cu_qp_delta_depth = 3;                        /* ignored */
        p.pic_fields.bits.transquant_bypass_enabled_flag = 1;
        p.pic_fields.bits.weighted_bipred_flag = 1;
        p.pic_fields.bits.constrained_intra_pred_flag = 1;
        p.pic_fields.bits.transform_skip_enabled_flag = 1;
        n = build(&p, &x, g_profile, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0;
        ok = ok && r.sps.ptl.profile_space == 1 && r.sps.ptl.tier == 1 &&
             r.sps.ptl.level_idc == 186 && r.vps.ptl.profile_space == 1 &&
             r.pps.num_extra_slice_header_bits == 3 &&
             r.pps.dependent_slice_segments_enabled == 1 &&
             r.pps.output_flag_present == 1 &&
             r.pps.slice_chroma_qp_offsets_present == 1 &&
             r.pps.slice_segment_header_extension_present == 1 &&
             r.pps.cabac_init_present == 1 &&
             r.pps.lists_modification_present == 1 &&
             r.pps.cb_qp_offset == -12 && r.pps.cr_qp_offset == 12 &&
             r.pps.init_qp_minus26 == 25 &&
             r.pps.num_ref_idx_l0_default_active_minus1 == 14 &&
             r.pps.num_ref_idx_l1_default_active_minus1 == 14 &&
             r.pps.cu_qp_delta_enabled == 0 &&
             r.pps.transquant_bypass_enabled == 1 &&
             r.pps.weighted_bipred == 1 &&
             r.pps.constrained_intra_pred == 1 &&
             r.pps.transform_skip_enabled == 1;
        snprintf(d, sizeof d, "%zu bytes, profile_space 1, level 186", n);
        check("RT-PTL-AND-PPS-FLAGS", ok, ok ? d : "build/parse mismatch");
        check("RT-PTL-AND-PPS-FLAGS-STABLE",
              ok && rebuild_matches(b, n, &r), "");

        /* An SPS with the smallest legal coding tree, which changes every
         * log2 derived constraint the builder checks. */
        p = g_pic;
        x = g_extras;
        p.log2_min_luma_coding_block_size_minus3 = 3;    /* MinCb 64 */
        p.log2_diff_max_min_luma_coding_block_size = 0;  /* Ctb 64 */
        p.log2_min_transform_block_size_minus2 = 3;      /* MinTb 32 */
        p.log2_diff_max_min_transform_block_size = 0; /* MaxTb 32 */
        p.max_transform_hierarchy_depth_inter = 1;
        p.max_transform_hierarchy_depth_intra = 1;
        p.diff_cu_qp_delta_depth = 0;
        p.log2_parallel_merge_level_minus2 = 4;
        n = build(&p, &x, g_profile, b, sizeof b);
        ok = n > 0 && parse_ps_triple(b, n, &r) == 0;
        ok = ok && r.sps.log2_min_cb_minus3 == 3 &&
             r.sps.log2_diff_max_min_cb == 0 &&
             r.sps.log2_min_tb_minus2 == 3 &&
             r.sps.log2_diff_max_min_tb == 0 &&
             r.sps.max_td_intra == 1 &&
             r.pps.log2_parallel_merge_level_minus2 == 4;
        snprintf(d, sizeof d, "%zu bytes, 64x64 CTB", n);
        check("RT-BLOCK-SIZES", ok, ok ? d : "build/parse mismatch");
        check("RT-BLOCK-SIZES-STABLE", ok && rebuild_matches(b, n, &r), "");
    }

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    free(file);
    return fails ? 1 : 0;
}
