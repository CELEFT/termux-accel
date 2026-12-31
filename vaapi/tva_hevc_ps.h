/*
 * tva_hevc_ps.h - synthesise HEVC VPS/SPS/PPS from VA-API decode parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * This is the HEVC counterpart of tva_h264_sps.c.  A VA-API decoder is handed
 * the *decoded* form of the sequence and picture parameters, never the
 * parameter sets themselves, and MediaCodec will not decode a single slice
 * without a VPS, an SPS and a PPS in front of it.  VAPictureParameterBufferHEVC
 * carries almost every field the three parameter sets are built from - the
 * picture size, the block sizes, the tool flags and the PPS values - so the
 * driver can put the parameter sets back, which is also what Mesa's VA
 * drivers do.  This module does exactly that and nothing else.
 *
 * The other HEVC buffers contribute nothing, which is worth stating because
 * it looks as if they should:
 *
 *   VASliceParameterBufferHEVC   holds per-slice values (slice_qp_delta, the
 *                                active reference counts, the weight table).
 *                                Those are slice syntax, not parameter set
 *                                syntax; the one overlapping name,
 *                                num_ref_idx_l0_active_minus1, is the value
 *                                *after* the slice's override, not the PPS
 *                                default this builder has to write.
 *
 *   VAEncSequenceParameterBufferHEVC
 *                                the encode side of the API.  A decode path
 *                                never receives it, and its profile, level and
 *                                VUI fields are the encoder's request rather
 *                                than a declaration about the stream being
 *                                decoded, so it is not a source even when it
 *                                happens to be available in the same process.
 *
 * WHAT THE DECODE BUFFER DOES NOT CARRY, AND WHY NONE OF IT IS ZERO-FILLED
 *
 * Reading /usr/include/va/va_dec_hevc.h shows that the following syntax
 * elements have no field anywhere in the HEVC decode parameter buffers.  Each
 * one changes how a decoder reads the stream (or declares a conformance
 * property a decoder is entitled to rely on), so a zero default would not be
 * "unset", it would be a lie:
 *
 *   general_profile_space, general_tier_flag, general_level_idc
 *       VAPictureParameterBufferHEVC has no profile, tier or level at all.
 *       The profile *family* is expressible through the VAProfile argument
 *       (Main -> profile_idc 1, Main 10 -> 2), but nothing in VA-API names
 *       the tier or the level, and the level is what a decoder checks its DPB
 *       and bitrate budget against.  tva_h264_sps.c shipped a fixed
 *       level_idc = 40 declaration and that difference is still part of an
 *       open bisect; this module does not repeat it.
 *
 *   general_profile_compatibility_flag[0..31]
 *       An encoder's declaration of which profiles the stream also conforms
 *       to (x265 writes {1,2} for Main and {2} for Main 10).  The exact set
 *       decides which branch of profile_tier_level() is coded - see
 *       tva_hevc_build_ps() - so it cannot be invented.
 *
 *   general_progressive_source_flag, general_interlaced_source_flag,
 *   general_non_packed_constraint_flag, general_frame_only_constraint_flag
 *       Source-format constraints.  Four bits, no VA field, and a decoder may
 *       use them to reject or to pick a scan mode.
 *
 *   vps_video_parameter_set_id, sps_seq_parameter_set_id,
 *   pps_pic_parameter_set_id
 *       No HEVC decode buffer carries any parameter set id.  These are not
 *       decoration: the slice segment headers the driver forwards name a PPS
 *       id, and the PPS names an SPS id, so a synthesised parameter set that
 *       picks its own ids would be referenceable by nothing.
 *
 *   vps_max_dec_pic_buffering_minus1[0], vps_max_num_reorder_pics[0],
 *   vps_max_latency_increase_plus1[0]
 *       The VPS codes its own single-sub-layer DPB declaration.
 *       VAPictureParameterBufferHEVC carries the *SPS* copy
 *       (sps_max_dec_pic_buffering_minus1) and no reorder or latency count;
 *       NoPicReorderingFlag reports only "zero or not", which cannot
 *       reconstruct a count.
 *
 *   sps_max_num_reorder_pics[0], sps_max_latency_increase_plus1[0]
 *       Same argument, for the SPS.  These size the reorder buffer a decoder
 *       allocates; VA-API reports the frame-level outcome, not the declared
 *       maximum.
 *
 *   the whole VUI (tva_hevc_vui)
 *       No HEVC decode buffer carries a single VUI field.  Timing info, the
 *       sample aspect ratio and the colour description are what a player uses
 *       to present the frames; tva_h264_sps.c records that omitting VUI from
 *       an otherwise perfect parameter set made this device's decoder stop
 *       producing pictures after three frames.  So the VUI is caller-supplied
 *       rather than omitted, and the builder emits it only when the caller
 *       says the stream has one.
 *
 * This is an attestation, not a set of hints: every member must be the value
 * the stream's own parameter sets declare.  The caller is expected to have
 * them from the stream (capture the parameter sets once per sequence, the way
 * the driver already sniffs NAL units) or from configuration that states them
 * explicitly.  `extras` may not be NULL; pass NULL and the builder refuses to
 * build anything.
 *
 * WHAT IS DELIBERATELY NOT EMITTED (a legal, complete omission - not a
 * zero-filled unknown):
 *
 *   conformance_window_flag = 0 in the SPS.  VA-API carries no crop
 *   rectangle.  A stream that crops (1920x1088 -> 1920x1080 is the common
 *   case) declares the surface size here, which is what the decoder outputs
 *   anyway; only a display path that needs the cropped rectangle loses it.
 *
 *   vps_timing_info_present_flag = 0.  The VPS timing block duplicates the
 *   SPS VUI timing block, which is caller-supplied; nothing reads both.
 *
 *   sps_extension_present_flag, pps_extension_present_flag and
 *   vps_extension_flag = 0.  Range extension, multilayer, 3D and SCC are
 *   outside this builder; VAPictureParameterBufferHEVCRext/Scc are not read.
 *
 * WHAT IS REFUSED RATHER THAN APPROXIMATED
 *
 * Every one of these needs syntax this module cannot reconstruct from VA-API,
 * and each would change how the slices that follow are parsed:
 *
 *   scaling_list_enabled_flag      sps_scaling_list_data_present_flag and the
 *                                 delta-coded scaling_list_data() are absent
 *                                 from VA-API (VAIQMatrixBufferHEVC carries the
 *                                 decoded matrices, not the syntax).
 *   pcm_enabled_flag               the PCM block sizes are in VA-API but the
 *                                 branch is unexercised and the SPS
 *                                 constraints on it are not enforced there.
 *   num_short_term_ref_pic_sets>0  the short_term_ref_pic_set() structures are
 *                                 absent; VASliceParameterBufferHEVC only has
 *                                 st_rps_bits, the length of the inline copy in
 *                                 the slice header, which exists precisely when
 *                                 the SPS has no table.
 *   long_term_ref_pics_present_flag>0
 *                                 num_long_term_ref_pic_sps is in VA-API but
 *                                 lt_ref_pic_poc_lsb_sps[] and
 *                                 used_by_curr_pic_lt_sps_flag[] are not.
 *   tiles_enabled_flag             uniform_spacing_flag is absent from VA-API,
 *                                 so the tile layout cannot be re-emitted.
 *   VUI hrd_parameters_present     no VA field for cpb_cnt_minus1 or any of
 *                                 the per-sub-layer HRD values.
 *   Main 12, 4:2:2, 4:4:4, SCC, 3D, multilayer, field/interlaced coding
 *                                 different profile_tier_level() branches,
 *                                 chroma formats or picture structure.
 *
 * A caller that hits a refusal gets 0 and must leave the stream alone: a
 * parameter set that is syntactically valid but describes a different stream
 * is worse than none, because decoders accept it and then mis-parse every
 * slice that follows.
 */
#ifndef TVA_HEVC_PS_H
#define TVA_HEVC_PS_H

#include <stddef.h>
#include <stdint.h>

#include <va/va.h>

/*
 * Upper bound on the Annex-B byte stream this builder emits for one
 * VPS+SPS+PPS triple, including the three 4-byte start codes and any
 * emulation prevention bytes.  The largest syntax this builder can be asked
 * for (a maximal VUI plus a 65535x65535 picture) is well under this; a caller
 * can size its buffer with it without knowing the stream.
 */
#define TVA_HEVC_PS_MAX 256

/*
 * profile_tier_level() as the caller must attest it (H.265 7.3.3).
 *
 * general_profile_idc is *not* here: it comes from the VAProfile argument to
 * tva_hevc_build_ps(), which is the one profile-level fact VA-API names.
 */
typedef struct tva_hevc_ptl {
    /* No VA-API field.  Declares a proprietary profile when non-zero; 0 is
     * the standard Profiles 1/2 space every conformant stream uses. */
    uint8_t  general_profile_space;             /* 0..3 */

    /* No VA-API field.  Main tier vs high tier; high tier doubles the
     * bitrate budget a decoder must sustain. */
    uint8_t  general_tier_flag;                 /* 0..1 */

    /* No VA-API field.  Bit j is general_profile_compatibility_flag[j].
     * At least the bit for the stream's own profile must be set (x265 writes
     * 0x00000006 for Main and 0x00000004 for Main 10); any bit in 4..11 asks
     * for the range-extension branch of profile_tier_level(), which this
     * builder does not emit and therefore refuses. */
    uint32_t general_profile_compatibility_flags;

    /* No VA-API field.  Source-format constraints, each 0/1.  x265 writes
     * progressive=1, interlaced=0, non_packed=0, frame_only=1. */
    uint8_t  general_progressive_source_flag;
    uint8_t  general_interlaced_source_flag;
    uint8_t  general_non_packed_constraint_flag;
    uint8_t  general_frame_only_constraint_flag;

    /* No VA-API field.  general_level_idc is 30 * level number, one of 30,
     * 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186. */
    uint8_t  general_level_idc;
} tva_hevc_ptl;

/*
 * vui_parameters() as the caller must attest it (H.265 E.2.1).
 *
 * With parameters_present_flag = 0 the SPS codes no VUI at all and every
 * other member is ignored.  All fields are absent from VA-API: the decode
 * buffers carry no VUI, and VAEncSequenceParameterBufferHEVC's VUI block is
 * the encode side of the API, which a decode path never sees.
 *
 * Members that the syntax only codes under a condition must still be in
 * range when the condition is false; the builder ignores them unless their
 * flag asks for them, except where a contradictory value would make the
 * requested VUI unrepresentable, in which case it refuses.
 */
typedef struct tva_hevc_vui {
    uint8_t  parameters_present_flag;           /* 0/1 */

    /* aspect_ratio_idc: 0..255, 255 = EXTENDED_SAR and then sar_width and
     * sar_height are coded and must be non-zero. */
    uint8_t  aspect_ratio_info_present_flag;    /* 0/1 */
    uint8_t  aspect_ratio_idc;
    uint16_t sar_width;                         /* coded only for idc 255 */
    uint16_t sar_height;                        /* coded only for idc 255 */

    uint8_t  overscan_info_present_flag;        /* 0/1 */
    uint8_t  overscan_appropriate_flag;         /* 0/1, coded when present */

    /* video_format: 0..5 (5 = unspecified video, what x265 writes).
     * 6 and 7 are reserved and refused. */
    uint8_t  video_signal_type_present_flag;    /* 0/1 */
    uint8_t  video_format;
    uint8_t  video_full_range_flag;             /* 0/1 */
    /* The colour description is all three or none, as in AV1.  VA-API has no
     * colour primaries, transfer function or matrix coefficients anywhere on
     * the decode path. */
    uint8_t  colour_description_present_flag;   /* 0/1 */
    uint8_t  colour_primaries;
    uint8_t  transfer_characteristics;
    uint8_t  matrix_coeffs;

    uint8_t  chroma_loc_info_present_flag;      /* 0/1 */
    uint8_t  chroma_sample_loc_type_top_field;
    uint8_t  chroma_sample_loc_type_bottom_field;

    uint8_t  neutral_chroma_indication_flag;    /* 0/1 */
    uint8_t  field_seq_flag;                    /* 0/1 */
    uint8_t  frame_field_info_present_flag;     /* 0/1 */

    /* default_display_window_flag and its four offsets, only when the flag
     * is set.  This is a *display* window, not the SPS conformance window. */
    uint8_t  default_display_window_flag;       /* 0/1 */
    uint32_t def_disp_win_left_offset;
    uint32_t def_disp_win_right_offset;
    uint32_t def_disp_win_top_offset;
    uint32_t def_disp_win_bottom_offset;

    /* Timing info.  num_units_in_tick and time_scale must be non-zero: the
     * spec says so, and a frame rate of 0/0 is worse than no timing at all.
     * That is why vui_hrd_parameters_present_flag is not modelled at all:
     * HRD needs cpb_cnt_minus1 and a per-sub-layer block VA-API has nothing
     * for, and this builder refuses a caller that needs it. */
    uint8_t  timing_info_present_flag;          /* 0/1 */
    uint32_t num_units_in_tick;
    uint32_t time_scale;
    uint8_t  poc_proportional_to_timing_flag;   /* 0/1 */
    uint32_t num_ticks_poc_diff_one_minus1;     /* coded when the above is 1 */

    /* Bitstream restriction, all nine elements, all absent from VA-API. */
    uint8_t  bitstream_restriction_flag;        /* 0/1 */
    uint8_t  tiles_fixed_structure_flag;        /* 0/1 */
    uint8_t  motion_vectors_over_pic_boundaries_flag;  /* 0/1 */
    uint8_t  restricted_ref_pic_lists_flag;     /* 0/1 */
    uint16_t min_spatial_segmentation_idc;      /* 0..4095 */
    uint8_t  max_bytes_per_pic_denom;           /* 0..16 */
    uint8_t  max_bits_per_min_cu_denom;         /* 0..16 */
    uint8_t  log2_max_mv_length_horizontal;     /* 0..16 */
    uint8_t  log2_max_mv_length_vertical;       /* 0..16 */
} tva_hevc_vui;

/*
 * Everything the three parameter sets need that no HEVC decode parameter
 * buffer carries (see the file comment above for the per-field argument).
 */
typedef struct tva_hevc_ps_extras {
    tva_hevc_ptl ptl;

    /* No VA-API field; 0..15 and 0..63 respectively.  The builder emits
     * sps_video_parameter_set_id = vps_video_parameter_set_id, so the SPS it
     * writes references the VPS it writes. */
    uint8_t  vps_video_parameter_set_id;
    uint8_t  sps_seq_parameter_set_id;
    uint8_t  pps_pic_parameter_set_id;

    /* The VPS's own single-sub-layer DPB declaration; no VA-API field. */
    uint8_t  vps_max_dec_pic_buffering_minus1;  /* 0..15 */
    uint8_t  vps_max_num_reorder_pics;          /* 0..vps_max_dec_pic_buffering_minus1 */
    uint32_t vps_max_latency_increase_plus1;    /* 0..0x3FFFFFFF */

    /* The SPS's reorder/latency declaration; VA-API has neither.  The SPS
     * DPB size itself is not here: VAPictureParameterBufferHEVC carries it. */
    uint8_t  sps_max_num_reorder_pics;          /* <= sps_max_dec_pic_buffering_minus1 */
    uint32_t sps_max_latency_increase_plus1;    /* 0..0x3FFFFFFF */

    tva_hevc_vui vui;
} tva_hevc_ps_extras;

/*
 * Build a complete Annex-B VPS, SPS and PPS (nal_unit_type 32, 33, 34, in that
 * order, each with a 4-byte start code and a nuh_layer_id 0 /
 * nuh_temporal_id_plus1 1 header) that describes the stream `pic` belongs to.
 *
 * Returns the number of bytes written to `out`, or 0 when the inputs are not
 * representable.  The output buffer is only written when all three parameter
 * sets succeeded: on 0 it is untouched, so a caller that trusts the length
 * cannot submit half a parameter set.
 *
 * `profile` is the VA profile the driver is decoding with; it fixes
 * general_profile_idc (Main -> 1, Main 10 -> 2) and the bit depth, and the
 * picture buffer is checked against it.  Any other profile is refused.
 *
 * `extras` may not be NULL; see above for why none of its members can be
 * defaulted from `pic`.
 *
 * The three parameter sets are emitted for one picture size, one chroma
 * format and one sub-layer.  A stream that changes resolution needs a new SPS:
 * VA-API reports the current picture's size in pic_width_in_luma_samples, so
 * the caller detects the change from the surface size exactly as it must for
 * AV1 (tva_av1_obu.h).
 */
size_t tva_hevc_build_ps(const VAPictureParameterBufferHEVC *pic,
                         const tva_hevc_ps_extras *extras,
                         VAProfile profile,
                         uint8_t *out, size_t cap);


/*
 * Fill the extra fields tva_hevc_build_ps() needs with the *common-stream*
 * defaults, for the zero-config path where no parameter-set file exists.
 *
 * Everything here is a deliberate, documented choice, not a claim about the
 * stream: Main/Main10 profile (from |profile|), Main tier, x265-style
 * compatibility mask and source constraints, ids 0, level 5.1 (covers the
 * 4K maximum this bridge supports), DPB size from VA's
 * sps_max_dec_pic_buffering_minus1, reorder 2 unless VA's
 * NoPicReorderingFlag says 0, latency 0, VUI omitted.
 *
 * Callers still pass the result through tva_hevc_build_ps(), whose checks
 * reject streams that need syntax VA-API cannot reconstruct (tiles, scaling
 * lists, PCM, RPS tables, long-term refs, non-4:2:0, ...).
 */
void tva_hevc_auto_extras(const VAPictureParameterBufferHEVC *pic,
                          VAProfile profile, tva_hevc_ps_extras *out);

#endif /* TVA_HEVC_PS_H */
