/*
 * tva_hevc_ps.c - synthesise HEVC VPS/SPS/PPS from VA-API decode parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * See tva_hevc_ps.h: a VA-API decode path is handed decoded parameters, not
 * parameter sets, and MediaCodec will not decode a slice without VPS, SPS and
 * PPS in front of it.  VAPictureParameterBufferHEVC carries nearly every
 * field those three structures are built from, so they can be re-emitted.
 *
 * SYNTAX ORDER
 *
 * The order below is H.265 7.3.2.1 (VPS), 7.3.2.2 (SPS), 7.3.2.3 (PPS) and
 * 7.3.3 (profile_tier_level), not something to reconstruct from memory: one
 * wrong bit and the decoder parses the rest of the parameter set as other
 * syntax.  The layout here has been checked byte for byte against the VPS,
 * SPS and PPS of four real x265 streams (8-bit and 10-bit), including their
 * emulation prevention bytes - see tva_hevc_ps_test.c, which does that
 * comparison at run time on testdata/hevc_2k.h265.
 *
 * FIELD PROVENANCE
 *
 * From VAPictureParameterBufferHEVC:
 *   pic_width_in_luma_samples, pic_height_in_luma_samples
 *   pic_fields.bits.chroma_format_idc, separate_colour_plane_flag
 *   pic_fields.bits.amp_enabled_flag
 *   pic_fields.bits.sign_data_hiding_enabled_flag
 *   pic_fields.bits.constrained_intra_pred_flag
 *   pic_fields.bits.cu_qp_delta_enabled_flag, transform_skip_enabled_flag
 *   pic_fields.bits.weighted_pred_flag, weighted_bipred_flag
 *   pic_fields.bits.transquant_bypass_enabled_flag
 *   pic_fields.bits.entropy_coding_sync_enabled_flag
 *   pic_fields.bits.pps_loop_filter_across_slices_enabled_flag
 *   pic_fields.bits.scaling_list_enabled_flag, pcm_enabled_flag
 *   bit_depth_luma_minus8, bit_depth_chroma_minus8
 *   sps_max_dec_pic_buffering_minus1
 *   log2_min_luma_coding_block_size_minus3, log2_diff_max_min_luma_coding_block_size
 *   log2_min_transform_block_size_minus2, log2_diff_max_min_transform_block_size
 *   max_transform_hierarchy_depth_inter, max_transform_hierarchy_depth_intra
 *   log2_max_pic_order_cnt_lsb_minus4
 *   slice_parsing_fields.bits.lists_modification_present_flag
 *   slice_parsing_fields.bits.long_term_ref_pics_present_flag
 *   slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag
 *   slice_parsing_fields.bits.cabac_init_present_flag
 *   slice_parsing_fields.bits.output_flag_present_flag
 *   slice_parsing_fields.bits.dependent_slice_segments_enabled_flag
 *   slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag
 *   slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag
 *   slice_parsing_fields.bits.deblocking_filter_override_enabled_flag
 *   slice_parsing_fields.bits.pps_disable_deblocking_filter_flag
 *   slice_parsing_fields.bits.slice_segment_header_extension_present_flag
 *   num_short_term_ref_pic_sets, num_long_term_ref_pic_sps
 *   num_ref_idx_l0_default_active_minus1, num_ref_idx_l1_default_active_minus1
 *   init_qp_minus26, diff_cu_qp_delta_depth
 *   pps_cb_qp_offset, pps_cr_qp_offset
 *   pps_beta_offset_div2, pps_tc_offset_div2
 *   num_extra_slice_header_bits, log2_parallel_merge_level_minus2
 *   tiles_enabled_flag, num_tile_columns_minus1, num_tile_rows_minus1
 *
 * From the VAProfile argument: general_profile_idc, bit depth family.
 *
 * From tva_hevc_ps_extras, because no decode buffer carries them: the rest of
 * profile_tier_level(), the three parameter set ids, the DPB ordering
 * declarations and the whole VUI.  tva_hevc_ps.h lists each one and why it
 * cannot be guessed.
 *
 * SCOPE
 *
 * Main / Main 10, 8 or 10 bit, 4:2:0, progressive, one layer, one sub-layer,
 * no scaling lists, no PCM, no SPS-level reference picture set tables, no
 * long-term references, no tiles.  Everything else is refused rather than
 * approximated; a parameter set that is valid syntax but describes a
 * different stream makes a decoder accept the picture and then mis-parse
 * every slice in it.
 */
#include <stdint.h>
#include <string.h>

#include <va/va.h>

#include "tva_hevc_ps.h"

/* ------------------------------------------------------------------ bits */
/* MSB-first bit writer.  `over` latches when the fixed buffer runs out; the
 * caller checks it once and never has to bound every element separately. */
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
    /* n may be larger than the 32 bits of v: the 35 reserved PTL bits are
     * written with v = 0, and shifting by i >= 32 is undefined (UBSan finds
     * it).  Bits above 31 of the value are zero. */
    for (int i = n - 1; i >= 0; i--)
        bw_bit(w, i < 32 ? (v >> i) & 1u : 0u);
}

/* Exp-Golomb, ue(v). */
static void bw_ue(struct bw *w, unsigned v)
{
    if (v == 0xFFFFFFFFu) {          /* v + 1 would wrap */
        w->over = 1;
        return;
    }
    unsigned x = v + 1;
    int len = 0;
    for (unsigned t = x; t; t >>= 1)
        len++;
    for (int i = 0; i < len - 1; i++)
        bw_bit(w, 0);
    bw_bits(w, x, len);
}

/* Signed Exp-Golomb, se(v), H.265 9.2.4 table 9-3. */
static void bw_se(struct bw *w, int v)
{
    unsigned u;

    if (v <= 0) {
        if (v < -0x3FFFFFFF) {       /* -2 * v would overflow */
            w->over = 1;
            return;
        }
        u = (unsigned)(-2 * v);
    } else {
        if (v > 0x3FFFFFFF) {
            w->over = 1;
            return;
        }
        u = (unsigned)(2 * v - 1);
    }
    bw_ue(w, u);
}

/* rbsp_trailing_bits(): a stop bit, then zeroes to the byte boundary. */
static void bw_trailing(struct bw *w)
{
    bw_bit(w, 1);
    while (w->bits & 7)
        bw_bit(w, 0);
}

/* ------------------------------------------------------------------ NAL */
/*
 * Wrap an RBSP in an Annex-B start code and a two-byte HEVC NAL unit header,
 * inserting the emulation prevention bytes required by H.265 7.4.2.  Without
 * them a decoder sees a start code inside the parameter set.
 *
 * nuh_layer_id is 0 and nuh_temporal_id_plus1 is 1: parameter sets are
 * non-VCL and belong to the base layer, and a temporal id of 0 is forbidden.
 */
static size_t emit_nal(uint8_t *out, size_t cap, unsigned type,
                       const uint8_t *rbsp, size_t rbsp_len)
{
    size_t o = 0;
    int zeros = 0;

    if (cap < 6 + rbsp_len + rbsp_len / 2 + 1)
        return 0;
    out[o++] = 0; out[o++] = 0; out[o++] = 0; out[o++] = 1;
    out[o++] = (uint8_t)((type & 0x3fu) << 1);   /* forbidden_zero_bit = 0 */
    out[o++] = 0x01;                             /* layer 0, temporal id + 1 */
    for (size_t i = 0; i < rbsp_len; i++) {
        if (zeros >= 2 && rbsp[i] <= 3) {
            out[o++] = 3;
            zeros = 0;
        }
        out[o++] = rbsp[i];
        if (rbsp[i] == 0)
            zeros++;
        else
            zeros = 0;
    }
    return o;
}

/* --------------------------------------------------------------- profile */
/*
 * The HEVC decode buffers carry no general_profile_idc; the VA profile is the
 * only place VA-API names one, and this builder maps only the two 4:2:0
 * profiles it can build profile_tier_level() and a chroma format for.
 * Main 12, 4:2:2, 4:4:4, Main Still Picture and SCC need either another
 * profile_tier_level() branch or another chroma format, so they are refused
 * here rather than approximated.
 */
static int profile_of(VAProfile p, unsigned *idc, unsigned *bit_depth)
{
    switch (p) {
    case VAProfileHEVCMain:
        *idc = 1;
        *bit_depth = 8;
        return 1;
    case VAProfileHEVCMain10:
        *idc = 2;
        *bit_depth = 10;
        return 1;
    default:
        return 0;
    }
}

/* Levels defined by H.265 table A.8; general_level_idc is 30 x level. */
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

/* --------------------------------------------------- profile_tier_level */
/* H.265 7.3.3 with profilePresentFlag = 1 and maxNumSubLayersMinus1 = 0. */
static void put_ptl(struct bw *w, const tva_hevc_ptl *p, unsigned idc)
{
    bw_bits(w, p->general_profile_space, 2);
    bw_bit(w, p->general_tier_flag);
    bw_bits(w, idc, 5);
    for (int j = 0; j < 32; j++)
        bw_bit(w, (p->general_profile_compatibility_flags >> j) & 1u);
    bw_bit(w, p->general_progressive_source_flag);
    bw_bit(w, p->general_interlaced_source_flag);
    bw_bit(w, p->general_non_packed_constraint_flag);
    bw_bit(w, p->general_frame_only_constraint_flag);

    /* Not the range-extension branch: profile_of() admits only Main and
     * Main 10 and tva_hevc_build_ps() refuses a compatibility mask that
     * claims 4..11, so this is the "neither" branch.  What it codes is a
     * mostly-reserved block that H.265 requires to be zero, one
     * one-picture-only constraint (0: this builder never emits the
     * still-picture profile) and general_inbld_flag (0 in every stream
     * observed, Main and Main 10 alike; no VA-API field describes it, so a
     * caller that needs 1 is outside this builder).
     * 7 + 1 + 35 + 1 = 44 bits, then the level. */
    bw_bits(w, 0, 7);       /* general_reserved_zero_7bits */
    bw_bit(w, 0);           /* general_one_picture_only_constraint_flag */
    bw_bits(w, 0, 35);      /* general_reserved_zero_35bits */
    bw_bit(w, 0);           /* general_inbld_flag */

    bw_bits(w, p->general_level_idc, 8);

    /* maxNumSubLayersMinus1 is 0, so no sub_layer_profile_present_flag,
     * sub_layer_level_present_flag, reserved_zero_2bits or
     * sub_layer_level_idc follows. */
}

/* ---------------------------------------------------------- vui_parameters */
/* H.265 E.2.1, minus HRD (see tva_hevc_ps.h: refused, no VA-API source). */
static void put_vui(struct bw *w, const tva_hevc_vui *v)
{
    bw_bit(w, v->aspect_ratio_info_present_flag);
    if (v->aspect_ratio_info_present_flag) {
        bw_bits(w, v->aspect_ratio_idc, 8);
        if (v->aspect_ratio_idc == 255) {           /* EXTENDED_SAR */
            bw_bits(w, v->sar_width, 16);
            bw_bits(w, v->sar_height, 16);
        }
    }
    bw_bit(w, v->overscan_info_present_flag);
    if (v->overscan_info_present_flag)
        bw_bit(w, v->overscan_appropriate_flag);

    bw_bit(w, v->video_signal_type_present_flag);
    if (v->video_signal_type_present_flag) {
        bw_bits(w, v->video_format, 3);
        bw_bit(w, v->video_full_range_flag);
        bw_bit(w, v->colour_description_present_flag);
        if (v->colour_description_present_flag) {
            bw_bits(w, v->colour_primaries, 8);
            bw_bits(w, v->transfer_characteristics, 8);
            bw_bits(w, v->matrix_coeffs, 8);
        }
    }
    bw_bit(w, v->chroma_loc_info_present_flag);
    if (v->chroma_loc_info_present_flag) {
        bw_ue(w, v->chroma_sample_loc_type_top_field);
        bw_ue(w, v->chroma_sample_loc_type_bottom_field);
    }
    bw_bit(w, v->neutral_chroma_indication_flag);
    bw_bit(w, v->field_seq_flag);
    bw_bit(w, v->frame_field_info_present_flag);
    bw_bit(w, v->default_display_window_flag);
    if (v->default_display_window_flag) {
        bw_ue(w, v->def_disp_win_left_offset);
        bw_ue(w, v->def_disp_win_right_offset);
        bw_ue(w, v->def_disp_win_top_offset);
        bw_ue(w, v->def_disp_win_bottom_offset);
    }
    bw_bit(w, v->timing_info_present_flag);
    if (v->timing_info_present_flag) {
        bw_bits(w, v->num_units_in_tick, 32);
        bw_bits(w, v->time_scale, 32);
        bw_bit(w, v->poc_proportional_to_timing_flag);
        if (v->poc_proportional_to_timing_flag)
            bw_ue(w, v->num_ticks_poc_diff_one_minus1);
        bw_bit(w, 0);       /* vui_hrd_parameters_present_flag: refused */
    }
    bw_bit(w, v->bitstream_restriction_flag);
    if (v->bitstream_restriction_flag) {
        bw_bit(w, v->tiles_fixed_structure_flag);
        bw_bit(w, v->motion_vectors_over_pic_boundaries_flag);
        bw_bit(w, v->restricted_ref_pic_lists_flag);
        bw_ue(w, v->min_spatial_segmentation_idc);
        bw_ue(w, v->max_bytes_per_pic_denom);
        bw_ue(w, v->max_bits_per_min_cu_denom);
        bw_ue(w, v->log2_max_mv_length_horizontal);
        bw_ue(w, v->log2_max_mv_length_vertical);
    }
}

/* ------------------------------------------------------------------ VPS */
static size_t build_vps(uint8_t *out, size_t cap,
                        const tva_hevc_ps_extras *x, unsigned idc)
{
    uint8_t rbsp[48];
    struct bw w;

    memset(rbsp, 0, sizeof rbsp);
    bw_init(&w, rbsp, sizeof rbsp);

    bw_bits(&w, x->vps_video_parameter_set_id, 4);
    /* Single layer, internally provided.  These two flags say whether a base
     * layer exists elsewhere; with vps_max_layers_minus1 = 0 there is no
     * other layer it could come from, so 1/1 is the only self-consistent
     * declaration and needs no caller input. */
    bw_bit(&w, 1);                       /* vps_base_layer_internal_flag */
    bw_bit(&w, 1);                       /* vps_base_layer_available_flag */
    bw_bits(&w, 0, 6);                   /* vps_max_layers_minus1 */
    bw_bits(&w, 0, 3);                   /* vps_max_sub_layers_minus1 */
    bw_bit(&w, 1);                       /* vps_temporal_id_nesting_flag */
    bw_bits(&w, 0xffff, 16);             /* vps_reserved_0xffff_16bits */

    put_ptl(&w, &x->ptl, idc);

    /* With a single sub-layer this flag selects the same one-iteration loop
     * whether it is 0 or 1 and is used nowhere else, so it is a free choice
     * rather than a guessed value; 1 is what x265 writes. */
    bw_bit(&w, 1);                       /* vps_sub_layer_ordering_info_present_flag */
    bw_ue(&w, x->vps_max_dec_pic_buffering_minus1);
    bw_ue(&w, x->vps_max_num_reorder_pics);
    bw_ue(&w, x->vps_max_latency_increase_plus1);

    bw_bits(&w, 0, 6);                   /* vps_max_layer_id */
    bw_ue(&w, 0);                        /* vps_num_layer_sets_minus1 */
    bw_bit(&w, 0);                       /* vps_timing_info_present_flag */
    bw_bit(&w, 0);                       /* vps_extension_flag */

    bw_trailing(&w);
    if (w.over)
        return 0;
    return emit_nal(out, cap, 32, rbsp, w.bits / 8);
}

/* ------------------------------------------------------------------ SPS */
static size_t build_sps(uint8_t *out, size_t cap,
                        const VAPictureParameterBufferHEVC *pic,
                        const tva_hevc_ps_extras *x, unsigned idc,
                        unsigned bit_depth)
{
    uint8_t rbsp[112];
    struct bw w;
    const unsigned bd = bit_depth - 8;

    memset(rbsp, 0, sizeof rbsp);
    bw_init(&w, rbsp, sizeof rbsp);

    bw_bits(&w, x->vps_video_parameter_set_id, 4);
    bw_bits(&w, 0, 3);                   /* sps_max_sub_layers_minus1 */
    /* H.265 7.4.3.2.1 requires the flag to be 1 when there is only one
     * sub-layer. */
    bw_bit(&w, 1);                       /* sps_temporal_id_nesting_flag */

    put_ptl(&w, &x->ptl, idc);

    bw_ue(&w, x->sps_seq_parameter_set_id);
    bw_ue(&w, pic->pic_fields.bits.chroma_format_idc);
    /* separate_colour_plane_flag is coded only for chroma_format_idc = 3,
     * which tva_hevc_build_ps() refuses. */
    bw_ue(&w, pic->pic_width_in_luma_samples);
    bw_ue(&w, pic->pic_height_in_luma_samples);
    /* VA-API carries no crop rectangle; see tva_hevc_ps.h.  The declared size
     * is the decoded surface size, which is what the decoder outputs. */
    bw_bit(&w, 0);                       /* conformance_window_flag */

    bw_ue(&w, bd);                       /* bit_depth_luma_minus8 */
    bw_ue(&w, bd);                       /* bit_depth_chroma_minus8 */
    bw_ue(&w, pic->log2_max_pic_order_cnt_lsb_minus4);

    bw_bit(&w, 1);                       /* sps_sub_layer_ordering_info_present_flag */
    bw_ue(&w, pic->sps_max_dec_pic_buffering_minus1);
    bw_ue(&w, x->sps_max_num_reorder_pics);
    bw_ue(&w, x->sps_max_latency_increase_plus1);

    bw_ue(&w, pic->log2_min_luma_coding_block_size_minus3);
    bw_ue(&w, pic->log2_diff_max_min_luma_coding_block_size);
    bw_ue(&w, pic->log2_min_transform_block_size_minus2);
    bw_ue(&w, pic->log2_diff_max_min_transform_block_size);
    bw_ue(&w, pic->max_transform_hierarchy_depth_inter);
    bw_ue(&w, pic->max_transform_hierarchy_depth_intra);

    bw_bit(&w, 0);                       /* scaling_list_enabled_flag: refused */
    bw_bit(&w, pic->pic_fields.bits.amp_enabled_flag);
    bw_bit(&w, pic->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag);
    bw_bit(&w, 0);                       /* pcm_enabled_flag: refused */

    /* An SPS-level reference picture set table cannot be reconstructed from
     * VA-API (see tva_hevc_ps.h); tva_hevc_build_ps() refuses a non-zero
     * count. */
    bw_ue(&w, 0);                        /* num_short_term_ref_pic_sets */
    bw_bit(&w, 0);                       /* long_term_ref_pics_present_flag */

    bw_bit(&w, pic->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag);
    bw_bit(&w, pic->pic_fields.bits.strong_intra_smoothing_enabled_flag);

    bw_bit(&w, x->vui.parameters_present_flag);
    if (x->vui.parameters_present_flag)
        put_vui(&w, &x->vui);

    bw_bit(&w, 0);                       /* sps_extension_present_flag */

    bw_trailing(&w);
    if (w.over)
        return 0;
    return emit_nal(out, cap, 33, rbsp, w.bits / 8);
}

/* ------------------------------------------------------------------ PPS */
static size_t build_pps(uint8_t *out, size_t cap,
                        const VAPictureParameterBufferHEVC *pic,
                        const tva_hevc_ps_extras *x)
{
    uint8_t rbsp[48];
    struct bw w;

    memset(rbsp, 0, sizeof rbsp);
    bw_init(&w, rbsp, sizeof rbsp);

    bw_ue(&w, x->pps_pic_parameter_set_id);
    bw_ue(&w, x->sps_seq_parameter_set_id);
    bw_bit(&w, pic->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag);
    bw_bit(&w, pic->slice_parsing_fields.bits.output_flag_present_flag);
    bw_bits(&w, pic->num_extra_slice_header_bits, 3);
    bw_bit(&w, pic->pic_fields.bits.sign_data_hiding_enabled_flag);
    bw_bit(&w, pic->slice_parsing_fields.bits.cabac_init_present_flag);
    bw_ue(&w, pic->num_ref_idx_l0_default_active_minus1);
    bw_ue(&w, pic->num_ref_idx_l1_default_active_minus1);
    bw_se(&w, pic->init_qp_minus26);
    bw_bit(&w, pic->pic_fields.bits.constrained_intra_pred_flag);
    bw_bit(&w, pic->pic_fields.bits.transform_skip_enabled_flag);
    bw_bit(&w, pic->pic_fields.bits.cu_qp_delta_enabled_flag);
    if (pic->pic_fields.bits.cu_qp_delta_enabled_flag)
        bw_ue(&w, pic->diff_cu_qp_delta_depth);
    bw_se(&w, pic->pps_cb_qp_offset);
    bw_se(&w, pic->pps_cr_qp_offset);
    bw_bit(&w, pic->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag);
    bw_bit(&w, pic->pic_fields.bits.weighted_pred_flag);
    bw_bit(&w, pic->pic_fields.bits.weighted_bipred_flag);
    bw_bit(&w, pic->pic_fields.bits.transquant_bypass_enabled_flag);
    bw_bit(&w, 0);                       /* tiles_enabled_flag: refused */
    bw_bit(&w, pic->pic_fields.bits.entropy_coding_sync_enabled_flag);
    bw_bit(&w, pic->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag);

    /*
     * deblocking_filter_control_present_flag has no VA-API field, but unlike
     * the PTL it can be recovered losslessly.  When it is 0 the syntax infers
     * deblocking_filter_override_enabled_flag = 0,
     * pps_deblocking_filter_disabled_flag = 0, pps_beta_offset_div2 = 0 and
     * pps_tc_offset_div2 = 0.  So it must be 1 whenever any of those four is
     * non-zero, and when all four are zero this builder writes 0: the bits
     * saved are bits the decoder would infer to the same values, and the
     * slice header syntax is unaffected because a zero
     * deblocking_filter_override_enabled_flag codes nothing in it either way.
     * Nothing is guessed; the two encodings describe the same PPS.
     */
    {
        const unsigned wrap = pic->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag;
        const unsigned off = pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag;
        const int beta = pic->pps_beta_offset_div2;
        const int tc = pic->pps_tc_offset_div2;
        const unsigned present = (wrap || off || beta != 0 || tc != 0);

        bw_bit(&w, present);
        if (present) {
            bw_bit(&w, wrap);
            bw_bit(&w, off);
            if (!off) {
                bw_se(&w, beta);
                bw_se(&w, tc);
            }
        }
    }

    bw_bit(&w, 0);                       /* pps_scaling_list_data_present_flag */
    bw_bit(&w, pic->slice_parsing_fields.bits.lists_modification_present_flag);
    bw_ue(&w, pic->log2_parallel_merge_level_minus2);
    bw_bit(&w, pic->slice_parsing_fields.bits.slice_segment_header_extension_present_flag);
    bw_bit(&w, 0);                       /* pps_extension_present_flag */

    bw_trailing(&w);
    if (w.over)
        return 0;
    return emit_nal(out, cap, 34, rbsp, w.bits / 8);
}

/* ---------------------------------------------------------------- checks */
/*
 * Everything that can be checked before a single bit is written.  The order of
 * the checks follows the syntax, so a refusal can be read against the spec.
 */
static int inputs_ok(const VAPictureParameterBufferHEVC *pic,
                     const tva_hevc_ps_extras *x, unsigned idc,
                     unsigned bit_depth)
{
    const tva_hevc_ptl *p = &x->ptl;
    const unsigned bd = bit_depth - 8;
    const unsigned cb = pic->log2_min_luma_coding_block_size_minus3;
    const unsigned ctb_log2 = 3 + cb + pic->log2_diff_max_min_luma_coding_block_size;
    const unsigned min_tb_log2 = 2 + pic->log2_min_transform_block_size_minus2;
    const unsigned max_tb_log2 =
        min_tb_log2 + pic->log2_diff_max_min_transform_block_size;

    /* A reserved bit set means the caller's libva does not lay this struct
     * out the way this code was written against.  Refuse rather than read
     * the wrong fields. */
    if (pic->pic_fields.bits.ReservedBits != 0)
        return 0;
    if (pic->slice_parsing_fields.bits.ReservedBits != 0)
        return 0;

    /* ---------------------------------------------------- profile_tier_level */
    if (p->general_profile_space > 3)           /* 2-bit syntax element */
        return 0;
    if (p->general_tier_flag > 1)
        return 0;
    /* The stream's own profile must be in the compatibility set; a stream
     * that declares Main but not Main-compatibility contradicts itself. */
    if (!((p->general_profile_compatibility_flags >> idc) & 1u))
        return 0;
    /* Any of these eight bits selects the range-extension branch of
     * profile_tier_level(), which put_ptl() does not write. */
    if (p->general_profile_compatibility_flags & 0x00000FF0u)
        return 0;
    if (p->general_progressive_source_flag > 1 ||
        p->general_interlaced_source_flag > 1 ||
        p->general_non_packed_constraint_flag > 1 ||
        p->general_frame_only_constraint_flag > 1)
        return 0;
    if (!level_ok(p->general_level_idc))
        return 0;

    /* ------------------------------------------------------------- SPS --- */
    if (pic->pic_fields.bits.chroma_format_idc != 1)    /* 4:2:0 only */
        return 0;
    if (pic->pic_fields.bits.separate_colour_plane_flag != 0)
        return 0;
    /* Zero is the fingerprint of an uninitialised parameter buffer: VA stores
     * the picture size, not minus one, so 0 is never a real picture. */
    if (pic->pic_width_in_luma_samples == 0 || pic->pic_height_in_luma_samples == 0)
        return 0;
    if (pic->bit_depth_luma_minus8 != bd || pic->bit_depth_chroma_minus8 != bd)
        return 0;

    /* H.265 7.4.3.2.1 ranges for the coding tree and transform block sizes. */
    if (cb > 3)                                 /* MinCbLog2SizeY 3..6 */
        return 0;
    if (ctb_log2 > 6)                           /* CtbLog2SizeY <= 6 */
        return 0;
    if (pic->log2_min_transform_block_size_minus2 > 3)  /* MinTbLog2SizeY 2..5 */
        return 0;
    if (max_tb_log2 > 5 || max_tb_log2 > ctb_log2)
        return 0;
    if (pic->max_transform_hierarchy_depth_inter > ctb_log2 - min_tb_log2 ||
        pic->max_transform_hierarchy_depth_intra > ctb_log2 - min_tb_log2)
        return 0;
    if (pic->log2_max_pic_order_cnt_lsb_minus4 > 12)
        return 0;
    if (pic->sps_max_dec_pic_buffering_minus1 > 15)
        return 0;
    if (x->sps_max_num_reorder_pics > pic->sps_max_dec_pic_buffering_minus1)
        return 0;
    if (x->sps_max_latency_increase_plus1 > 0x3FFFFFFFu)
        return 0;
    if (pic->pic_fields.bits.scaling_list_enabled_flag)
        return 0;
    if (pic->pic_fields.bits.pcm_enabled_flag)
        return 0;
    if (pic->num_short_term_ref_pic_sets != 0)
        return 0;
    if (pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag)
        return 0;

    /* ------------------------------------------------------------- VPS --- */
    if (x->vps_video_parameter_set_id > 15)     /* 4-bit syntax element */
        return 0;
    if (x->vps_max_dec_pic_buffering_minus1 > 15)
        return 0;
    if (x->vps_max_num_reorder_pics > x->vps_max_dec_pic_buffering_minus1)
        return 0;
    if (x->vps_max_latency_increase_plus1 > 0x3FFFFFFFu)
        return 0;

    /* ------------------------------------------------------------- PPS --- */
    if (x->sps_seq_parameter_set_id > 15)
        return 0;
    if (x->pps_pic_parameter_set_id > 63)
        return 0;
    if (pic->num_extra_slice_header_bits > 7)   /* 3-bit syntax element */
        return 0;
    if (pic->num_ref_idx_l0_default_active_minus1 > 14 ||
        pic->num_ref_idx_l1_default_active_minus1 > 14)
        return 0;
    /* H.265 7.4.3.3.1: init_qp_minus26 >= -(26 + QpBdOffsetY). */
    if (pic->init_qp_minus26 < -(26 + 6 * (int)bd) || pic->init_qp_minus26 > 25)
        return 0;
    if (pic->pic_fields.bits.cu_qp_delta_enabled_flag &&
        pic->diff_cu_qp_delta_depth > pic->log2_diff_max_min_luma_coding_block_size)
        return 0;
    if (pic->pps_cb_qp_offset < -12 || pic->pps_cb_qp_offset > 12 ||
        pic->pps_cr_qp_offset < -12 || pic->pps_cr_qp_offset > 12)
        return 0;
    if (pic->pps_beta_offset_div2 < -6 || pic->pps_beta_offset_div2 > 6 ||
        pic->pps_tc_offset_div2 < -6 || pic->pps_tc_offset_div2 > 6)
        return 0;
    /* beta/tc are coded only when the filter is enabled; a non-zero offset
     * with the filter disabled contradicts itself and would be silently
     * dropped by the syntax. */
    if (pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag &&
        (pic->pps_beta_offset_div2 != 0 || pic->pps_tc_offset_div2 != 0))
        return 0;
    if (pic->pic_fields.bits.tiles_enabled_flag)
        return 0;
    /* H.265 7.4.3.3.1: log2_parallel_merge_level_minus2 <= CtbLog2SizeY - 2. */
    if ((unsigned)pic->log2_parallel_merge_level_minus2 + 2 > ctb_log2)
        return 0;

    return 1;
}

/* ------------------------------------------------------- VUI range checks */
static int vui_ok(const tva_hevc_vui *v)
{
    if (v->parameters_present_flag > 1)
        return 0;
    if (!v->parameters_present_flag) {
        /* The VUI is not in the SPS at all; its members are unused.  Nothing
         * to check, and nothing is written from them. */
        return 1;
    }
    if (v->aspect_ratio_info_present_flag > 1 ||
        v->overscan_info_present_flag > 1 ||
        v->video_signal_type_present_flag > 1 ||
        v->colour_description_present_flag > 1 ||
        v->chroma_loc_info_present_flag > 1 ||
        v->neutral_chroma_indication_flag > 1 ||
        v->field_seq_flag > 1 ||
        v->frame_field_info_present_flag > 1 ||
        v->default_display_window_flag > 1 ||
        v->timing_info_present_flag > 1 ||
        v->poc_proportional_to_timing_flag > 1 ||
        v->bitstream_restriction_flag > 1 ||
        v->overscan_appropriate_flag > 1 ||
        v->video_full_range_flag > 1)
        return 0;

    if (v->aspect_ratio_info_present_flag && v->aspect_ratio_idc == 255 &&
        (v->sar_width == 0 || v->sar_height == 0))
        return 0;

    /* Table E.2 defines video_format 0..5; 6 and 7 are reserved. */
    if (v->video_signal_type_present_flag && v->video_format > 5)
        return 0;
    /* Table E.1 defines chroma sample locations 0..5. */
    if (v->chroma_loc_info_present_flag &&
        (v->chroma_sample_loc_type_top_field > 5 ||
         v->chroma_sample_loc_type_bottom_field > 5))
        return 0;
    /* The display window offsets are counted in chroma samples from the top
     * left corner of a picture of at most 65535 luma samples, so a larger
     * offset cannot describe any picture this builder can emit.  Refusing it
     * also keeps every ue(v) in the VUI bounded. */
    if (v->default_display_window_flag &&
        (v->def_disp_win_left_offset > 65535 ||
         v->def_disp_win_right_offset > 65535 ||
         v->def_disp_win_top_offset > 65535 ||
         v->def_disp_win_bottom_offset > 65535))
        return 0;

    if (v->timing_info_present_flag) {
        /* H.265 E.2.1: neither may be zero. */
        if (v->num_units_in_tick == 0 || v->time_scale == 0)
            return 0;
        /* vui_hrd_parameters_present_flag is not modelled: put_vui() always
         * writes 0.  There is no member to ask for it, so a caller cannot
         * silently get an HRD-less VUI when it needed HRD. */
        if (v->poc_proportional_to_timing_flag &&
            v->num_ticks_poc_diff_one_minus1 > 0x3FFFFFFFu)
            return 0;
    }

    if (v->bitstream_restriction_flag) {
        if (v->tiles_fixed_structure_flag > 1 ||
            v->motion_vectors_over_pic_boundaries_flag > 1 ||
            v->restricted_ref_pic_lists_flag > 1)
            return 0;
        if (v->min_spatial_segmentation_idc > 4095)
            return 0;
        if (v->max_bytes_per_pic_denom > 16 || v->max_bits_per_min_cu_denom > 16)
            return 0;
        if (v->log2_max_mv_length_horizontal > 16 ||
            v->log2_max_mv_length_vertical > 16)
            return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ entry */
size_t tva_hevc_build_ps(const VAPictureParameterBufferHEVC *pic,
                         const tva_hevc_ps_extras *extras,
                         VAProfile profile,
                         uint8_t *out, size_t cap)
{
    /* Contract: NULL inputs or a zero-capacity output are caller errors, and
     * the output buffer is only written when the whole VPS+SPS+PPS triple
     * succeeded.  A partial parameter set is worse than none: a caller that
     * trusted the length would submit it and the decoder would accept a
     * syntax error. */
    if (!pic || !extras || !out || cap == 0)
        return 0;

    unsigned idc, bit_depth;
    if (!profile_of(profile, &idc, &bit_depth))
        return 0;
    if (!inputs_ok(pic, extras, idc, bit_depth))
        return 0;
    if (!vui_ok(&extras->vui))
        return 0;

    uint8_t final[TVA_HEVC_PS_MAX];
    size_t total = 0, n;

    n = build_vps(final + total, sizeof final - total, extras, idc);
    if (!n)
        return 0;
    total += n;
    n = build_sps(final + total, sizeof final - total, pic, extras, idc, bit_depth);
    if (!n)
        return 0;
    total += n;
    n = build_pps(final + total, sizeof final - total, pic, extras);
    if (!n)
        return 0;
    total += n;

    if (total > cap)            /* caller's buffer is smaller than the result */
        return 0;

    memcpy(out, final, total);  /* only now is the output touched */
    return total;
}

void tva_hevc_auto_extras(const VAPictureParameterBufferHEVC *pic,
                          VAProfile profile, tva_hevc_ps_extras *x)
{
    if (!x) return;
    memset(x, 0, sizeof(*x));
    tva_hevc_ptl *p = &x->ptl;
    p->general_profile_space = 0;
    p->general_tier_flag = 0;
    /* x265 writes 0x6 for Main (profiles 1 and 2) and 0x4 for Main 10. */
    if (profile == VAProfileHEVCMain)
        p->general_profile_compatibility_flags = 0x00000006u;
    else if (profile == VAProfileHEVCMain10)
        p->general_profile_compatibility_flags = 0x00000004u;
    else
        p->general_profile_compatibility_flags = 0x00000002u;
    p->general_progressive_source_flag = 1;
    p->general_interlaced_source_flag = 0;
    p->general_non_packed_constraint_flag = 0;
    p->general_frame_only_constraint_flag = 1;
    p->general_level_idc = 153;    /* 5.1 -> the 4K maximum */
    x->vps_video_parameter_set_id = 0;
    x->sps_seq_parameter_set_id = 0;
    x->pps_pic_parameter_set_id = 0;
    unsigned dpb = pic ? pic->sps_max_dec_pic_buffering_minus1 : 0;
    if (dpb > 15) dpb = 15;
    x->vps_max_dec_pic_buffering_minus1 = (uint8_t)dpb;
    unsigned reorder = (pic && pic->pic_fields.bits.NoPicReorderingFlag) ? 0 : 2;
    if (reorder > dpb) reorder = dpb;
    x->vps_max_num_reorder_pics = (uint8_t)reorder;
    x->vps_max_latency_increase_plus1 = 0;
    x->sps_max_num_reorder_pics = (uint8_t)reorder;
    x->sps_max_latency_increase_plus1 = 0;
    x->vui.parameters_present_flag = 0;
}
