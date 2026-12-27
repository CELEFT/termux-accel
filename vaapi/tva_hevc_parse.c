/*
 * tva_hevc_parse.c - read HEVC parameter sets out of a stream, in the form
 *                    tva_hevc_build_ps() needs
 *
 * SPDX-License-Identifier: MIT
 *
 * WHAT THIS DOES
 *
 * Finds the VPS (32), SPS (33) and PPS (34) in an Annex-B buffer, parses them
 * with H.265 7.3.2.1 / 7.3.2.2 / 7.3.2.3 / 7.3.3 / E.2.1, maps every field onto
 * the two inputs the synthesiser takes - VAPictureParameterBufferHEVC and
 * tva_hevc_ps_extras - and then checks the result the only way that cannot
 * be fooled: builds the parameter sets back and compares them with the bytes
 * that came in.  See tva_hevc_parse.h for the contract.
 *
 * WHY A FIELD-BY-FIELD MAP IS SAFE HERE
 *
 * tva_hevc_ps.c derives each syntax element from one of those two inputs,
 * and this file does the inverse.  The two are only correct together: if a
 * field were mapped to the wrong member, or dropped, the rebuilt bytes would
 * differ and the final comparison would refuse the stream.  That is why the
 * mapping can be read against tva_hevc_ps.c's comments without a separate
 * proof.
 *
 * The syntax this parser reads is the syntax the synthesiser emits.  A
 * parameter set that steps outside it is refused by name rather than parsed
 * half way: see the reasons below and in tva_hevc_parse.h.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include <va/va.h>

#include "tva_hevc_parse.h"

/* ------------------------------------------------------------ bit reader */
/* MSB-first reader over an RBSP (emulation prevention already removed). */
struct br {
    const uint8_t *p;
    size_t         pos;      /* bit position */
    size_t         nbits;
    int            err;      /* a read ran past the end */
};

static unsigned r_u(struct br *r, unsigned n)
{
    unsigned v = 0;

    for (unsigned i = 0; i < n; i++) {
        if (r->pos >= r->nbits) {
            r->err = 1;
            return 0;
        }
        v = (v << 1) | ((r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1u);
        r->pos++;
    }
    return v;
}

/* Consume n bits and report whether all of them were zero.  r_u() cannot be
 * used for this: a field wider than 32 bits would shift its own bits off the
 * top, and a non-zero value would read back as zero. */
static int r_all_zero(struct br *r, unsigned n)
{
    unsigned seen = 0;

    for (unsigned i = 0; i < n; i++)
        if (r_u(r, 1))
            seen = 1;
    return !seen && !r->err;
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

/* rbsp_trailing_bits(): exactly one stop bit, then zeroes to the byte
 * boundary, and nothing after it.  This is what turns a wrong field count
 * into a refusal instead of a silently truncated parse. */
static int r_trailing(struct br *r)
{
    size_t left = r->nbits - r->pos;

    if (r->err || left < 1 || left > 8)
        return -1;
    if (r_u(r, 1) != 1)
        return -1;
    while (r->pos < r->nbits)
        if (r_u(r, 1) != 0)
            return -1;
    return r->err ? -1 : 0;
}

/* ---------------------------------------------- emulation prevention (7.4.2) */
/*
 * Remove emulation_prevention_three_byte.  Returns 1 on success, 0 when the
 * destination is too small, -1 when the escape is malformed: H.265 inserts
 * 00 00 03 only before a byte 00..03, so a 00 00 03 followed by anything else,
 * or at the very end, cannot come from a conforming encoder.  Same rule as
 * the driver's parameter-set file loader, so the two agree on what is in a
 * stream.
 */
static int unepb(const uint8_t *in, size_t n, uint8_t *out, size_t cap,
                 size_t *on)
{
    size_t o = 0;
    int zeros = 0;

    for (size_t i = 0; i < n; i++) {
        if (zeros >= 2 && in[i] == 3) {
            if (i + 1 >= n || in[i + 1] > 3)
                return -1;
            zeros = 0;
            continue;
        }
        if (o >= cap)
            return 0;
        out[o++] = in[i];
        zeros = (in[i] == 0) ? zeros + 1 : 0;
    }
    *on = o;
    return 1;
}

/* NAL header check, then the RBSP.  Returns 0 and sets *rn, or -1 with *why. */
static int nal_rbsp(const uint8_t *nal, size_t len, unsigned want_type,
                    uint8_t *rbsp, size_t cap, size_t *rn, const char **why)
{
    int rc;

    if (len < 2 || (nal[0] & 0x80u) != 0 ||
        ((nal[0] >> 1) & 0x3fu) != want_type ||
        ((nal[0] & 1u) << 5 | (nal[1] >> 3)) != 0 ||   /* nuh_layer_id 0 */
        (nal[1] & 7u) != 1) {                          /* TemporalId 0 */
        *why = "hevc_ps_nal_header";
        return -1;
    }
    rc = unepb(nal + 2, len - 2, rbsp, cap, rn);
    if (rc < 0) {
        *why = "hevc_ps_epb";
        return -1;
    }
    if (rc == 0) {
        *why = "hevc_ps_too_large";
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------ Annex-B NAL scan */
/*
 * Collects the first VPS, SPS and PPS of a byte stream, in chunks, keeping
 * only those three NAL units (capped at TVA_HEVC_PS_NAL_MAX each - a longer
 * one could not be reproduced anyway).
 *
 * Start-code handling follows Annex B: zeros between a NAL unit and the next
 * 00 00 01 are leading_zero_8bits / trailing_zero_8bits and are not part of
 * the NAL unit.  A parameter set always ends with the byte holding its rbsp
 * stop bit, which is never zero, so dropping trailing zeros never eats
 * payload.
 */
#define PS_NAL_MAX TVA_HEVC_PS_NAL_MAX

struct scan {
    int      in_nal;            /* a start code has been seen */
    size_t   zeros;             /* zeros since the last non-zero byte */
    size_t   nlen;              /* bytes of the current NAL kept */
    int      overflow;          /* current NAL is longer than PS_NAL_MAX */
    uint8_t  nal[PS_NAL_MAX];
    int      have[3];
    uint8_t  ps[3][PS_NAL_MAX];
    size_t   ps_len[3];
    const char *why;
};

static void scan_put(struct scan *s, uint8_t b)
{
    if (s->nlen < PS_NAL_MAX) {
        s->nal[s->nlen] = b;
        s->nlen++;
    } else {
        s->overflow = 1;
    }
}

static const char *const k_conflict[3] = {
    "hevc_ps_conflicting_vps",
    "hevc_ps_conflicting_sps",
    "hevc_ps_conflicting_pps",
};

/* End the NAL currently being collected. */
static int scan_end_nal(struct scan *s)
{
    unsigned type, k;

    if (!s->in_nal)
        return 0;
    s->in_nal = 0;
    if (s->nlen == 0)                       /* a start code with no NAL */
        return 0;
    type = (s->nal[0] >> 1) & 0x3fu;
    if (type != 32 && type != 33 && type != 34)
        return 0;                           /* SEI, AUD, slice: not ours */
    if (s->overflow) {
        s->why = "hevc_ps_too_large";
        return -1;
    }
    if (s->nlen < 2) {
        s->why = "hevc_ps_nal_header";
        return -1;
    }
    if ((s->nal[0] & 0x80u) != 0 ||
        ((s->nal[0] & 1u) << 5 | (s->nal[1] >> 3)) != 0 ||
        (s->nal[1] & 7u) != 1) {
        s->why = "hevc_ps_nal_header";
        return -1;
    }
    k = type == 32 ? 0 : type == 33 ? 1 : 2;
    if (s->have[k]) {
        if (s->ps_len[k] != s->nlen ||
            memcmp(s->ps[k], s->nal, s->nlen) != 0) {
            s->why = k_conflict[k];
            return -1;
        }
        return 0;                           /* exact duplicate: harmless */
    }
    memcpy(s->ps[k], s->nal, s->nlen);
    s->ps_len[k] = s->nlen;
    s->have[k] = 1;
    return 0;
}

static int scan_byte(struct scan *s, uint8_t b)
{
    if (b == 0) {
        s->zeros++;
        return 0;
    }
    if (b == 1 && s->zeros >= 2) {          /* 00 00 01 ends the last NAL */
        if (scan_end_nal(s) < 0)
            return -1;
        s->zeros = 0;
        s->in_nal = 1;
        s->nlen = 0;
        s->overflow = 0;
        return 0;
    }
    if (!s->in_nal) {
        s->zeros = 0;
        return 0;
    }
    while (s->zeros) {                      /* zeros inside the NAL are payload */
        scan_put(s, 0);
        s->zeros--;
    }
    scan_put(s, b);
    return 0;
}

static int scan_feed(struct scan *s, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (scan_byte(s, p[i]) < 0)
            return -1;
    return 0;
}

static int scan_finish(struct scan *s)
{
    s->zeros = 0;                           /* padding after the last NAL */
    return scan_end_nal(s);
}

/* --------------------------------------------------------- parsed syntax */
struct ptl_ref {
    unsigned profile_space, tier, profile_idc;
    uint32_t compat;            /* bit j = general_profile_compatibility_flag[j] */
    unsigned progressive, interlaced, non_packed, frame_only;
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
    unsigned tiles_fixed_structure, mv_over_pic_boundaries;
    unsigned restricted_ref_pic_lists;
    unsigned min_spatial_segmentation_idc, max_bytes_per_pic_denom;
    unsigned max_bits_per_min_cu_denom;
    unsigned log2_max_mv_length_horizontal, log2_max_mv_length_vertical;
};

struct sps_ref {
    unsigned vps_id, max_sub_layers_minus1, temporal_id_nesting;
    struct ptl_ref ptl;
    unsigned sps_id, chroma_format_idc;
    unsigned width, height;
    unsigned bit_depth_luma_minus8, bit_depth_chroma_minus8;
    unsigned log2_max_poc_lsb_minus4;
    unsigned sub_layer_ordering_info_present;
    unsigned max_dec_pic_buffering_minus1, max_num_reorder_pics;
    uint32_t max_latency_increase_plus1;
    unsigned log2_min_cb_minus3, log2_diff_max_min_cb;
    unsigned log2_min_tb_minus2, log2_diff_max_min_tb;
    unsigned max_td_inter, max_td_intra;
    unsigned amp_enabled, sao_enabled;
    unsigned temporal_mvp_enabled, strong_intra_smoothing;
    struct vui_ref vui;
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
    unsigned entropy_coding_sync_enabled;
    unsigned loop_filter_across_slices_enabled;
    unsigned deblocking_filter_control_present;
    unsigned deblocking_filter_override_enabled;
    unsigned deblocking_filter_disabled;
    int      beta_offset_div2, tc_offset_div2;
    unsigned lists_modification_present;
    unsigned log2_parallel_merge_level_minus2;
    unsigned slice_segment_header_extension_present;
};

/*
 * Refuse with `code` - unless the bit reader already ran out of bits.  A
 * parameter set cut off in the middle is a syntax error whichever later
 * check noticed it first: reporting the field that happened to be read from
 * zeros past the end would send the caller looking in the wrong place.
 */
static int why_now(struct br *r, const char **why, const char *code)
{
    *why = r->err ? "hevc_ps_syntax" : code;
    return -1;
}

/* H.265 table A.8; general_level_idc is 30 x level. */
static int level_ok(unsigned idc)
{
    switch (idc) {
    case 30: case 60: case 63: case 90: case 93: case 120: case 123:
    case 150: case 153: case 156: case 180: case 183: case 186:
        return 1;
    default:
        return 0;
    }
}

/*
 * profile_tier_level() with profilePresentFlag = 1 and
 * maxNumSubLayersMinus1 = 0 (the caller refuses more sub-layers first).
 *
 * The range-extension branch is refused rather than parsed: the synthesiser
 * writes the other branch's 7 + 1 + 35 reserved bits and general_inbld_flag,
 * and a stream that selects this branch would rebuild as different bytes.
 */
static int parse_ptl(struct br *r, struct ptl_ref *p, const char **why)
{
    unsigned rext = 0;

    memset(p, 0, sizeof *p);
    p->profile_space = r_u(r, 2);
    p->tier = r_u(r, 1);
    p->profile_idc = r_u(r, 5);
    for (unsigned j = 0; j < 32; j++)
        p->compat |= r_u(r, 1) << j;
    p->progressive = r_u(r, 1);
    p->interlaced = r_u(r, 1);
    p->non_packed = r_u(r, 1);
    p->frame_only = r_u(r, 1);
    if (p->profile_idc >= 4 && p->profile_idc <= 11)
        rext = 1;
    for (unsigned j = 4; j <= 11; j++)
        if (p->compat & (1u << j))
            rext = 1;
    if (rext)
        return why_now(r, why, "hevc_ps_ptl_rext");
    /* general_reserved_zero_7bits, general_one_picture_only_constraint_flag,
     * general_reserved_zero_35bits, general_inbld_flag.  The synthesiser
     * writes all of them as zero (the only stream shape it models), so a
     * stream that sets one is refused here. */
    if (!r_all_zero(r, 7) || !r_all_zero(r, 1) || !r_all_zero(r, 35) ||
        !r_all_zero(r, 1))
        return why_now(r, why, "hevc_ps_ptl_constraints");
    p->level_idc = r_u(r, 8);
    if (r->err) {
        *why = "hevc_ps_syntax";
        return -1;
    }
    return 0;
}

/* vui_parameters(), H.265 E.2.1, without HRD. */
static int parse_vui(struct br *r, struct vui_ref *v, const char **why)
{
    memset(v, 0, sizeof *v);
    v->present = 1;

    v->aspect_ratio_info_present = r_u(r, 1);
    if (v->aspect_ratio_info_present) {
        v->aspect_ratio_idc = r_u(r, 8);
        if (v->aspect_ratio_idc == 255) {           /* EXTENDED_SAR */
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
        if (r_u(r, 1))                      /* vui_hrd_parameters_present_flag */
            return why_now(r, why, "hevc_ps_vui_hrd");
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
    if (r->err) {
        *why = "hevc_ps_syntax";
        return -1;
    }
    return 0;
}

static int parse_vps(const uint8_t *nal, size_t len, struct vps_ref *v,
                     const char **why)
{
    uint8_t rbsp[PS_NAL_MAX];
    size_t rn;
    struct br r;

    memset(v, 0, sizeof *v);
    if (nal_rbsp(nal, len, 32, rbsp, sizeof rbsp, &rn, why) < 0)
        return -1;
    r.p = rbsp; r.pos = 0; r.nbits = rn * 8; r.err = 0;

    v->vps_id = r_u(&r, 4);
    v->base_layer_internal = r_u(&r, 1);
    v->base_layer_available = r_u(&r, 1);
    v->max_layers_minus1 = r_u(&r, 6);
    v->max_sub_layers_minus1 = r_u(&r, 3);
    if (v->max_sub_layers_minus1 != 0)
        return why_now(&r, why, "hevc_ps_sub_layers");
    v->temporal_id_nesting = r_u(&r, 1);
    if (r_u(&r, 16) != 0xffff)              /* vps_reserved_0xffff_16bits */
        return why_now(&r, why, "hevc_ps_syntax");
    if (parse_ptl(&r, &v->ptl, why) < 0)
        return -1;
    v->sub_layer_ordering_info_present = r_u(&r, 1);
    /* With one sub-layer both values select the same single iteration, but
     * the synthesiser always writes 1, so a stream that wrote 0 cannot be
     * reproduced byte for byte. */
    if (!v->sub_layer_ordering_info_present)
        return why_now(&r, why, "hevc_ps_ordering_flag");
    v->max_dec_pic_buffering_minus1 = r_ue(&r);
    v->max_num_reorder_pics = r_ue(&r);
    v->max_latency_increase_plus1 = r_ue(&r);
    v->max_layer_id = r_u(&r, 6);
    v->num_layer_sets_minus1 = r_ue(&r);
    if (v->num_layer_sets_minus1 != 0)
        return why_now(&r, why, "hevc_ps_vps_layers");
    if (r_u(&r, 1))                         /* vps_timing_info_present_flag */
        return why_now(&r, why, "hevc_ps_vps_timing");
    if (r_u(&r, 1))                         /* vps_extension_flag */
        return why_now(&r, why, "hevc_ps_extension");
    if (r.err) {
        *why = "hevc_ps_syntax";
        return -1;
    }
    if (r_trailing(&r) != 0) {
        *why = "hevc_ps_trailing_bits";
        return -1;
    }
    return 0;
}

static int parse_sps(const uint8_t *nal, size_t len, struct sps_ref *s,
                     const char **why)
{
    uint8_t rbsp[PS_NAL_MAX];
    size_t rn;
    struct br r;

    memset(s, 0, sizeof *s);
    if (nal_rbsp(nal, len, 33, rbsp, sizeof rbsp, &rn, why) < 0)
        return -1;
    r.p = rbsp; r.pos = 0; r.nbits = rn * 8; r.err = 0;

    s->vps_id = r_u(&r, 4);
    s->max_sub_layers_minus1 = r_u(&r, 3);
    if (s->max_sub_layers_minus1 != 0)
        return why_now(&r, why, "hevc_ps_sub_layers");
    s->temporal_id_nesting = r_u(&r, 1);
    if (parse_ptl(&r, &s->ptl, why) < 0)
        return -1;
    s->sps_id = r_ue(&r);
    s->chroma_format_idc = r_ue(&r);
    /* chroma_format_idc = 3 would code separate_colour_plane_flag, and the
     * synthesiser models only 4:2:0; refuse before reading anything whose
     * layout depends on it. */
    if (s->chroma_format_idc != 1)
        return why_now(&r, why, "hevc_ps_chroma");
    s->width = r_ue(&r);
    s->height = r_ue(&r);
    if (r_u(&r, 1))                         /* conformance_window_flag */
        return why_now(&r, why, "hevc_ps_conformance_window");
    s->bit_depth_luma_minus8 = r_ue(&r);
    s->bit_depth_chroma_minus8 = r_ue(&r);
    s->log2_max_poc_lsb_minus4 = r_ue(&r);
    s->sub_layer_ordering_info_present = r_u(&r, 1);
    if (!s->sub_layer_ordering_info_present)
        return why_now(&r, why, "hevc_ps_ordering_flag");
    s->max_dec_pic_buffering_minus1 = r_ue(&r);
    s->max_num_reorder_pics = r_ue(&r);
    s->max_latency_increase_plus1 = r_ue(&r);
    s->log2_min_cb_minus3 = r_ue(&r);
    s->log2_diff_max_min_cb = r_ue(&r);
    s->log2_min_tb_minus2 = r_ue(&r);
    s->log2_diff_max_min_tb = r_ue(&r);
    s->max_td_inter = r_ue(&r);
    s->max_td_intra = r_ue(&r);
    if (r_u(&r, 1))                         /* scaling_list_enabled_flag */
        return why_now(&r, why, "hevc_ps_scaling_list");
    s->amp_enabled = r_u(&r, 1);
    s->sao_enabled = r_u(&r, 1);
    if (r_u(&r, 1))                         /* pcm_enabled_flag */
        return why_now(&r, why, "hevc_ps_pcm");
    if (r_ue(&r) != 0)                      /* num_short_term_ref_pic_sets */
        return why_now(&r, why, "hevc_ps_sps_rps");
    if (r_u(&r, 1))                         /* long_term_ref_pics_present_flag */
        return why_now(&r, why, "hevc_ps_long_term");
    s->temporal_mvp_enabled = r_u(&r, 1);
    s->strong_intra_smoothing = r_u(&r, 1);
    if (r_u(&r, 1)) {                       /* vui_parameters_present_flag */
        if (parse_vui(&r, &s->vui, why) < 0)
            return -1;
    }
    if (r_u(&r, 1))                         /* sps_extension_present_flag */
        return why_now(&r, why, "hevc_ps_extension");
    if (r.err) {
        *why = "hevc_ps_syntax";
        return -1;
    }
    if (r_trailing(&r) != 0) {
        *why = "hevc_ps_trailing_bits";
        return -1;
    }
    return 0;
}

static int parse_pps(const uint8_t *nal, size_t len, struct pps_ref *q,
                     const char **why)
{
    uint8_t rbsp[PS_NAL_MAX];
    size_t rn;
    struct br r;

    memset(q, 0, sizeof *q);
    if (nal_rbsp(nal, len, 34, rbsp, sizeof rbsp, &rn, why) < 0)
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
    if (r_u(&r, 1))                         /* tiles_enabled_flag */
        return why_now(&r, why, "hevc_ps_pps_tiles");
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
    if (r_u(&r, 1))                         /* pps_scaling_list_data_present */
        return why_now(&r, why, "hevc_ps_pps_scaling_list");
    q->lists_modification_present = r_u(&r, 1);
    q->log2_parallel_merge_level_minus2 = r_ue(&r);
    q->slice_segment_header_extension_present = r_u(&r, 1);
    if (r_u(&r, 1))                         /* pps_extension_present_flag */
        return why_now(&r, why, "hevc_ps_extension");
    if (r.err) {
        *why = "hevc_ps_syntax";
        return -1;
    }
    if (r_trailing(&r) != 0) {
        *why = "hevc_ps_trailing_bits";
        return -1;
    }
    return 0;
}

/* --------------------------------------------------- syntax -> builder inputs */

/* Map the parsed VUI onto tva_hevc_vui.  The parsed values are wider than the
 * members they go into (ue(v) into uint8_t, uint16_t), so every value that
 * does not fit - or that tva_hevc_build_ps() would refuse - is rejected here
 * instead of being truncated into something that builds. */
static int vui_map(const struct vui_ref *f, tva_hevc_vui *t, const char **why)
{
    memset(t, 0, sizeof *t);
    if (!f->present)
        return 0;

    if (f->aspect_ratio_info_present && f->aspect_ratio_idc == 255 &&
        (f->sar_width == 0 || f->sar_height == 0)) {
        *why = "hevc_ps_vui_range";
        return -1;
    }
    /* Table E.2 defines video_format 0..5, table E.1 chroma locations 0..5. */
    if (f->video_signal_type_present && f->video_format > 5) {
        *why = "hevc_ps_vui_range";
        return -1;
    }
    if (f->chroma_loc_info_present &&
        (f->chroma_sample_loc_type_top > 5 ||
         f->chroma_sample_loc_type_bottom > 5)) {
        *why = "hevc_ps_vui_range";
        return -1;
    }
    /* The display window offsets are in chroma samples of a picture at most
     * 65535 luma samples wide; a larger value cannot describe one. */
    if (f->default_display_window &&
        (f->ddw_left > 65535 || f->ddw_right > 65535 ||
         f->ddw_top > 65535 || f->ddw_bottom > 65535)) {
        *why = "hevc_ps_vui_range";
        return -1;
    }
    /* H.265 E.2.1: neither timing value may be zero. */
    if (f->timing_info_present &&
        (f->num_units_in_tick == 0 || f->time_scale == 0)) {
        *why = "hevc_ps_vui_range";
        return -1;
    }
    if (f->timing_info_present && f->poc_proportional &&
        f->num_ticks_poc_diff_one_minus1 > 0x3FFFFFFFu) {
        *why = "hevc_ps_vui_range";
        return -1;
    }
    if (f->bitstream_restriction &&
        (f->min_spatial_segmentation_idc > 4095 ||
         f->max_bytes_per_pic_denom > 16 || f->max_bits_per_min_cu_denom > 16 ||
         f->log2_max_mv_length_horizontal > 16 ||
         f->log2_max_mv_length_vertical > 16)) {
        *why = "hevc_ps_vui_range";
        return -1;
    }

    t->parameters_present_flag = 1;
    t->aspect_ratio_info_present_flag = (uint8_t)f->aspect_ratio_info_present;
    t->aspect_ratio_idc = (uint8_t)f->aspect_ratio_idc;
    t->sar_width = (uint16_t)f->sar_width;
    t->sar_height = (uint16_t)f->sar_height;
    t->overscan_info_present_flag = (uint8_t)f->overscan_info_present;
    t->overscan_appropriate_flag = (uint8_t)f->overscan_appropriate;
    t->video_signal_type_present_flag = (uint8_t)f->video_signal_type_present;
    t->video_format = (uint8_t)f->video_format;
    t->video_full_range_flag = (uint8_t)f->video_full_range;
    t->colour_description_present_flag = (uint8_t)f->colour_description_present;
    t->colour_primaries = (uint8_t)f->colour_primaries;
    t->transfer_characteristics = (uint8_t)f->transfer_characteristics;
    t->matrix_coeffs = (uint8_t)f->matrix_coeffs;
    t->chroma_loc_info_present_flag = (uint8_t)f->chroma_loc_info_present;
    t->chroma_sample_loc_type_top_field =
        (uint8_t)f->chroma_sample_loc_type_top;
    t->chroma_sample_loc_type_bottom_field =
        (uint8_t)f->chroma_sample_loc_type_bottom;
    t->neutral_chroma_indication_flag = (uint8_t)f->neutral_chroma_indication;
    t->field_seq_flag = (uint8_t)f->field_seq;
    t->frame_field_info_present_flag = (uint8_t)f->frame_field_info_present;
    t->default_display_window_flag = (uint8_t)f->default_display_window;
    t->def_disp_win_left_offset = f->ddw_left;
    t->def_disp_win_right_offset = f->ddw_right;
    t->def_disp_win_top_offset = f->ddw_top;
    t->def_disp_win_bottom_offset = f->ddw_bottom;
    t->timing_info_present_flag = (uint8_t)f->timing_info_present;
    t->num_units_in_tick = f->num_units_in_tick;
    t->time_scale = f->time_scale;
    t->poc_proportional_to_timing_flag = (uint8_t)f->poc_proportional;
    t->num_ticks_poc_diff_one_minus1 = f->num_ticks_poc_diff_one_minus1;
    t->bitstream_restriction_flag = (uint8_t)f->bitstream_restriction;
    t->tiles_fixed_structure_flag = (uint8_t)f->tiles_fixed_structure;
    t->motion_vectors_over_pic_boundaries_flag =
        (uint8_t)f->mv_over_pic_boundaries;
    t->restricted_ref_pic_lists_flag = (uint8_t)f->restricted_ref_pic_lists;
    t->min_spatial_segmentation_idc = (uint16_t)f->min_spatial_segmentation_idc;
    t->max_bytes_per_pic_denom = (uint8_t)f->max_bytes_per_pic_denom;
    t->max_bits_per_min_cu_denom = (uint8_t)f->max_bits_per_min_cu_denom;
    t->log2_max_mv_length_horizontal = (uint8_t)f->log2_max_mv_length_horizontal;
    t->log2_max_mv_length_vertical = (uint8_t)f->log2_max_mv_length_vertical;
    return 0;
}

static int ptl_same(const struct ptl_ref *a, const struct ptl_ref *b)
{
    return a->profile_space == b->profile_space && a->tier == b->tier &&
           a->profile_idc == b->profile_idc && a->compat == b->compat &&
           a->progressive == b->progressive && a->interlaced == b->interlaced &&
           a->non_packed == b->non_packed && a->frame_only == b->frame_only &&
           a->level_idc == b->level_idc;
}

/* Fill src->extras, src->profile and src->pic from the three parsed sets. */
static int map_source(tva_hevc_ps_source *src, const struct vps_ref *v,
                      const struct sps_ref *s, const struct pps_ref *q,
                      const char **why)
{
    VAProfile profile;
    unsigned idc = s->ptl.profile_idc;
    unsigned bd;

    /* ------------------------------------------------ profile_tier_level */
    /* The synthesiser writes one profile_tier_level() into both the VPS and
     * the SPS, so a stream whose two copies differ cannot be rebuilt. */
    if (!ptl_same(&v->ptl, &s->ptl)) {
        *why = "hevc_ps_ptl_mismatch";
        return -1;
    }
    if (idc == 1) {
        profile = VAProfileHEVCMain;
        bd = 0;
    } else if (idc == 2) {
        profile = VAProfileHEVCMain10;
        bd = 2;
    } else {
        *why = "hevc_ps_profile";
        return -1;
    }
    if (!((s->ptl.compat >> idc) & 1u)) {
        *why = "hevc_ps_ptl_compat";
        return -1;
    }
    if (!level_ok(s->ptl.level_idc)) {
        *why = "hevc_ps_level";
        return -1;
    }
    if (s->bit_depth_luma_minus8 != bd || s->bit_depth_chroma_minus8 != bd) {
        *why = "hevc_ps_bit_depth";
        return -1;
    }
    if (!s->temporal_id_nesting || !v->temporal_id_nesting) {
        *why = "hevc_ps_nesting";
        return -1;
    }
    if (!v->base_layer_internal || !v->base_layer_available) {
        *why = "hevc_ps_vps_base_layer";
        return -1;
    }
    if (v->max_layers_minus1 != 0 || v->max_layer_id != 0) {
        *why = "hevc_ps_vps_layers";
        return -1;
    }
    if (s->vps_id != v->vps_id) {
        *why = "hevc_ps_sps_vps_id";
        return -1;
    }
    if (q->sps_id != s->sps_id) {
        *why = "hevc_ps_pps_sps_id";
        return -1;
    }
    /* The synthesiser writes the deblocking block only when one of its four
     * values is non-zero; a stream that codes the block with all four zero
     * says the same thing in more bits and cannot be matched byte for byte. */
    if (q->deblocking_filter_control_present &&
        !q->deblocking_filter_override_enabled &&
        !q->deblocking_filter_disabled &&
        q->beta_offset_div2 == 0 && q->tc_offset_div2 == 0) {
        *why = "hevc_ps_pps_deblocking_form";
        return -1;
    }

    /* -------------------------------------------------------------- extras */
    memset(&src->extras, 0, sizeof src->extras);
    src->profile = profile;
    src->extras.ptl.general_profile_space = (uint8_t)s->ptl.profile_space;
    src->extras.ptl.general_tier_flag = (uint8_t)s->ptl.tier;
    src->extras.ptl.general_profile_compatibility_flags = s->ptl.compat;
    src->extras.ptl.general_progressive_source_flag = (uint8_t)s->ptl.progressive;
    src->extras.ptl.general_interlaced_source_flag = (uint8_t)s->ptl.interlaced;
    src->extras.ptl.general_non_packed_constraint_flag = (uint8_t)s->ptl.non_packed;
    src->extras.ptl.general_frame_only_constraint_flag = (uint8_t)s->ptl.frame_only;
    src->extras.ptl.general_level_idc = (uint8_t)s->ptl.level_idc;
    src->extras.vps_video_parameter_set_id = (uint8_t)v->vps_id;
    src->extras.sps_seq_parameter_set_id = (uint8_t)s->sps_id;
    src->extras.pps_pic_parameter_set_id = (uint8_t)q->pps_id;
    src->extras.vps_max_dec_pic_buffering_minus1 =
        (uint8_t)v->max_dec_pic_buffering_minus1;
    src->extras.vps_max_num_reorder_pics = (uint8_t)v->max_num_reorder_pics;
    src->extras.vps_max_latency_increase_plus1 = v->max_latency_increase_plus1;
    src->extras.sps_max_num_reorder_pics = (uint8_t)s->max_num_reorder_pics;
    src->extras.sps_max_latency_increase_plus1 = s->max_latency_increase_plus1;
    if (vui_map(&s->vui, &src->extras.vui, why) < 0)
        return -1;

    /* ---------------------------------------------------- picture buffer */
    memset(&src->pic, 0, sizeof src->pic);
    src->pic.pic_width_in_luma_samples = (uint16_t)s->width;
    src->pic.pic_height_in_luma_samples = (uint16_t)s->height;

    src->pic.pic_fields.bits.chroma_format_idc = s->chroma_format_idc;
    src->pic.pic_fields.bits.amp_enabled_flag = s->amp_enabled;
    src->pic.pic_fields.bits.strong_intra_smoothing_enabled_flag =
        s->strong_intra_smoothing;
    src->pic.pic_fields.bits.sign_data_hiding_enabled_flag =
        q->sign_data_hiding_enabled;
    src->pic.pic_fields.bits.constrained_intra_pred_flag = q->constrained_intra_pred;
    src->pic.pic_fields.bits.cu_qp_delta_enabled_flag = q->cu_qp_delta_enabled;
    src->pic.pic_fields.bits.weighted_pred_flag = q->weighted_pred;
    src->pic.pic_fields.bits.weighted_bipred_flag = q->weighted_bipred;
    src->pic.pic_fields.bits.transquant_bypass_enabled_flag =
        q->transquant_bypass_enabled;
    src->pic.pic_fields.bits.transform_skip_enabled_flag = q->transform_skip_enabled;
    src->pic.pic_fields.bits.entropy_coding_sync_enabled_flag =
        q->entropy_coding_sync_enabled;
    src->pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag =
        q->loop_filter_across_slices_enabled;

    src->pic.bit_depth_luma_minus8 = (uint8_t)s->bit_depth_luma_minus8;
    src->pic.bit_depth_chroma_minus8 = (uint8_t)s->bit_depth_chroma_minus8;
    src->pic.sps_max_dec_pic_buffering_minus1 =
        (uint8_t)s->max_dec_pic_buffering_minus1;
    src->pic.log2_min_luma_coding_block_size_minus3 =
        (uint8_t)s->log2_min_cb_minus3;
    src->pic.log2_diff_max_min_luma_coding_block_size =
        (uint8_t)s->log2_diff_max_min_cb;
    src->pic.log2_min_transform_block_size_minus2 =
        (uint8_t)s->log2_min_tb_minus2;
    src->pic.log2_diff_max_min_transform_block_size =
        (uint8_t)s->log2_diff_max_min_tb;
    src->pic.max_transform_hierarchy_depth_inter = (uint8_t)s->max_td_inter;
    src->pic.max_transform_hierarchy_depth_intra = (uint8_t)s->max_td_intra;
    src->pic.init_qp_minus26 = (int8_t)q->init_qp_minus26;
    src->pic.diff_cu_qp_delta_depth = (uint8_t)q->diff_cu_qp_delta_depth;
    src->pic.pps_cb_qp_offset = (int8_t)q->cb_qp_offset;
    src->pic.pps_cr_qp_offset = (int8_t)q->cr_qp_offset;
    src->pic.log2_parallel_merge_level_minus2 =
        (uint8_t)q->log2_parallel_merge_level_minus2;

    src->pic.slice_parsing_fields.bits.lists_modification_present_flag =
        q->lists_modification_present;
    src->pic.slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag =
        s->temporal_mvp_enabled;
    src->pic.slice_parsing_fields.bits.cabac_init_present_flag =
        q->cabac_init_present;
    src->pic.slice_parsing_fields.bits.output_flag_present_flag =
        q->output_flag_present;
    src->pic.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag =
        q->dependent_slice_segments_enabled;
    src->pic.slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag =
        q->slice_chroma_qp_offsets_present;
    src->pic.slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag =
        s->sao_enabled;
    src->pic.slice_parsing_fields.bits.deblocking_filter_override_enabled_flag =
        q->deblocking_filter_override_enabled;
    src->pic.slice_parsing_fields.bits.pps_disable_deblocking_filter_flag =
        q->deblocking_filter_disabled;
    src->pic.slice_parsing_fields.bits.slice_segment_header_extension_present_flag =
        q->slice_segment_header_extension_present;

    src->pic.log2_max_pic_order_cnt_lsb_minus4 =
        (uint8_t)s->log2_max_poc_lsb_minus4;
    src->pic.num_ref_idx_l0_default_active_minus1 =
        (uint8_t)q->num_ref_idx_l0_default_active_minus1;
    src->pic.num_ref_idx_l1_default_active_minus1 =
        (uint8_t)q->num_ref_idx_l1_default_active_minus1;
    src->pic.pps_beta_offset_div2 = (int8_t)q->beta_offset_div2;
    src->pic.pps_tc_offset_div2 = (int8_t)q->tc_offset_div2;
    src->pic.num_extra_slice_header_bits =
        (uint8_t)q->num_extra_slice_header_bits;
    return 0;
}

/* --------------------------------------------------- build-back comparison */
/*
 * The contract check: build from the mapped inputs and compare with the three
 * NAL units that came in.  This is what makes a successful parse a statement
 * about the bytes rather than about the parser agreeing with itself.
 */
static int verify_source(const tva_hevc_ps_source *src, const char **why)
{
    uint8_t built[TVA_HEVC_PS_MAX];
    size_t n, off = 0;

    n = tva_hevc_build_ps(&src->pic, &src->extras, src->profile,
                          built, sizeof built);
    if (n == 0) {
        *why = "hevc_ps_not_buildable";
        return -1;
    }
    for (unsigned k = 0; k < 3; k++) {
        if (off + 4 > n || built[off] != 0 || built[off + 1] != 0 ||
            built[off + 2] != 0 || built[off + 3] != 1) {
            *why = "hevc_ps_rebuild_mismatch";
            return -1;
        }
        off += 4;
        if (off + src->nal_len[k] > n ||
            memcmp(built + off, src->nal[k], src->nal_len[k]) != 0) {
            *why = "hevc_ps_rebuild_mismatch";
            return -1;
        }
        off += src->nal_len[k];
    }
    if (off != n) {
        *why = "hevc_ps_rebuild_mismatch";
        return -1;
    }
    return 0;
}

/* Parse the three collected NAL units and fill `out`. */
static int scan_to_source(struct scan *s, tva_hevc_ps_source *out,
                          const char **why)
{
    struct vps_ref v;
    struct sps_ref sp;
    struct pps_ref pq;
    tva_hevc_ps_source src;

    if (!s->have[0]) {
        *why = "hevc_ps_missing_vps";
        return -1;
    }
    if (!s->have[1]) {
        *why = "hevc_ps_missing_sps";
        return -1;
    }
    if (!s->have[2]) {
        *why = "hevc_ps_missing_pps";
        return -1;
    }
    if (parse_vps(s->ps[0], s->ps_len[0], &v, why) < 0)
        return -1;
    if (parse_sps(s->ps[1], s->ps_len[1], &sp, why) < 0)
        return -1;
    if (parse_pps(s->ps[2], s->ps_len[2], &pq, why) < 0)
        return -1;

    memset(&src, 0, sizeof src);
    for (unsigned k = 0; k < 3; k++) {
        memcpy(src.nal[k], s->ps[k], s->ps_len[k]);
        src.nal_len[k] = s->ps_len[k];
    }
    if (map_source(&src, &v, &sp, &pq, why) < 0)
        return -1;
    if (verify_source(&src, why) < 0)
        return -1;

    *out = src;
    return 0;
}

/* ------------------------------------------------------------ public entry */
int tva_hevc_parse_ps(const uint8_t *buf, size_t len,
                      tva_hevc_ps_source *out, const char **why)
{
    struct scan s;
    const char *dummy;

    if (!why)
        why = &dummy;
    *why = NULL;
    if (!out || !buf) {
        *why = "hevc_ps_bad_arg";
        return -1;
    }
    if (len == 0) {
        *why = "hevc_ps_empty";
        return -1;
    }

    memset(&s, 0, sizeof s);
    if (scan_feed(&s, buf, len) < 0) {
        *why = s.why;
        return -1;
    }
    if (scan_finish(&s) < 0) {
        *why = s.why;
        return -1;
    }
    return scan_to_source(&s, out, why);
}

int tva_hevc_parse_ps_file(const char *path, tva_hevc_ps_source *out,
                           const char **why)
{
    enum { chunk_size = 64 * 1024 };
    uint8_t *chunk;
    struct scan s;
    const char *dummy;
    FILE *f;
    size_t total = 0;
    int read_err;

    if (!why)
        why = &dummy;
    *why = NULL;
    if (!out || !path) {
        *why = "hevc_ps_bad_arg";
        return -1;
    }
    f = fopen(path, "rb");
    if (!f) {
        *why = "hevc_ps_file_open";
        return -1;
    }
    chunk = malloc(chunk_size);
    if (!chunk) {
        fclose(f);
        *why = "hevc_ps_file_read";
        return -1;
    }

    memset(&s, 0, sizeof s);
    for (;;) {
        size_t got = fread(chunk, 1, chunk_size, f);
        if (got == 0)
            break;
        total += got;
        if (scan_feed(&s, chunk, got) < 0) {
            *why = s.why;
            free(chunk);
            fclose(f);
            return -1;
        }
    }
    read_err = ferror(f);
    free(chunk);
    fclose(f);
    if (read_err) {
        *why = "hevc_ps_file_read";
        return -1;
    }
    if (total == 0) {
        *why = "hevc_ps_empty";
        return -1;
    }
    if (scan_finish(&s) < 0) {
        *why = s.why;
        return -1;
    }
    return scan_to_source(&s, out, why);
}
