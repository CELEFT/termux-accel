/*
 * tva_av1_frame.h - synthesise the AV1 frame header from VA-API decode
 *                   parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * ffmpeg's VA-API AV1 decoder parses the frame header itself and hands the
 * driver only the tile group data - for samples/real_av1_4k_60f.ivf frame 0
 * that starts at byte 14 of the OBU_FRAME payload (the tile group body, which
 * begins with the tile_size_minus_1 fields), not at byte 0.  The driver
 * forwards those bytes to MediaCodec as the access unit; MediaCodec sees no
 * sequence header and no frame header, stores nothing, and reports success.
 * Measured: smoke path (full OBUs) 60/60 frames, ffmpeg path 0 frames.
 *
 * The sequence header half is tva_av1_obu.c.  This file is the other half:
 * the 14 bytes of the OBU_FRAME payload that precede the tile data in frame 0
 * (20 bytes for the inter frames), rebuilt from
 * VADecPictureParameterBufferAV1 and the sequence-level facts that
 * tva_av1_obu.h already requires.
 *
 * WHAT IS EMITTED
 *
 * The returned buffer is the OBU_FRAME payload prefix up to the tile data:
 *
 *   uncompressed_header( )        AV1 spec 5.9.2, bit exact
 *   byte_alignment( )             frame_obu( ) after frame_header_obu( )
 *   tile_group_obu( ) header      tile_start_and_end_present_flag when there
 *                                 is more than one tile, tg_start/tg_end only
 *                                 when the group is not all tiles, then
 *                                 byte_alignment( )
 *
 * The first two parts are the frame header proper (13 bytes for the sample's
 * keyframe, 19 for its inter frames); the tile group header adds the one
 * byte that makes 14 / 20.  The tile sizes and the tile data themselves are
 * already in the driver's slice buffer and are NOT written here.
 *
 * FIELD PROVENANCE
 *
 * From VADecPictureParameterBufferAV1 (all values decoded by ffmpeg's AV1
 * parser, which is why they line up with the syntax):
 *   frame_type, show_frame, showable_frame, error_resilient_mode,
 *   disable_cdf_update, allow_screen_content_tools, force_integer_mv,
 *   allow_intrabc, use_superres, superres_scale_denominator,
 *   allow_high_precision_mv, is_motion_mode_switchable, use_ref_frame_mvs,
 *   disable_frame_end_update_cdf, uniform_tile_spacing_flag,
 *   allow_warped_motion, primary_ref_frame, order_hint, ref_frame_idx[7],
 *   tile_cols, tile_rows, width_in_sbs_minus_1, height_in_sbs_minus_1,
 *   context_update_tile_id, interp_filter, filter_level[2], filter_level_u/v,
 *   loop_filter_info_fields, ref_deltas, mode_deltas, base_qindex and the
 *   delta-q fields, qmatrix_fields, seg_info, mode_control_fields,
 *   cdef_* (yes, including cdef_bits == 0), loop_restoration_fields, wm[7],
 *   film_grain_info, frame_width_minus1, frame_height_minus1.
 *   Sequence-level fields are from pic->seq_info_fields and
 *   pic->order_hint_bits_minus_1.
 *
 * From tva_av1_seq_extras (the same struct tva_av1_build_seq_header takes, so
 * the two headers cannot disagree):
 *   enable_superres, enable_restoration, enable_warped_motion,
 *   enable_ref_frame_mvs, seq_force_screen_content_tools,
 *   seq_force_integer_mv, frame_id_numbers_present_flag (must be 0 here),
 *   separate_uv_delta_q.
 *
 * From tva_av1_frame_extras, because VA-API has no field for them:
 *   refresh_frame_flags   every inter frame codes 8 bits that decide which
 *                         reference slots the decoder overwrites; the VA
 *                         picture buffer has no member for them at all.
 *   ref_order_hint[8]     RefOrderHint[] of the eight reference slots before
 *                         this frame.  Needed to decide whether
 *                         skip_mode_present is coded and, through that, where
 *                         every later bit of the header starts.  The driver
 *                         has to track it from previous frames' order_hint and
 *                         refresh_frame_flags (or capture it).
 *   tile_size_bytes_minus_1  the 2-bit width of the tile_size_minus_1 fields
 *                         in the tile group body.  The driver can derive it
 *                         from VASliceParameterBufferAV1: the difference
 *                         between consecutive slices' slice_data_offset minus
 *                         the previous slice_data_size is this width; for all
 *                         62 coded frames of the sample it is also exactly the
 *                         fewest bytes that hold the largest tile's
 *                         slice_data_size.  Only coded when the frame has
 *                         more than one tile.
 *   tg_start, tg_end      tiles covered by this tile group.  ffmpeg's slice
 *                         buffer is one tile group; derive these from
 *                         tile_row/tile_column of the slice parameters.
 *                         A group covering all tiles writes the flag as 0.
 *
 * DELIBERATE, SEMANTICALLY DON'T-CARE CHOICES (documented because the bytes
 * differ from a stream that chose the other value):
 *   show_existing_frame = 0      this builder is for coded frames with tiles
 *   frame_size_override_flag = 0  the frame uses the maximum size; pair it
 *                                with a sequence header whose max size is the
 *                                frame size (that is what tva_av1_obu.c
 *                                writes when given a picture from this frame)
 *   render_and_frame_size_different = 0  render size = frame size; VA has no
 *                                render size and it does not affect decoding
 *   frame_refs_short_signaling = 0  the seven ref_frame_idx values VA carries
 *                                are written explicitly; the derived
 *                                reference set is identical
 *   coded force_integer_mv on intra frames = 0  the syntax overrides it to 1
 *                                for intra frames, and VA only reports the
 *                                overridden value; the coded bit has no
 *                                effect on decoding
 *   loop filter per-entry update bits = 1  when loop_filter_delta_update is 1
 *                                the syntax codes one update bit per reference
 *                                and mode delta; VA has only the flag and the
 *                                final values, so all eight + two entries are
 *                                written as updated with those final values
 *   tile_start_and_end_present_flag = 0 when the group covers all tiles
 *
 * REFUSED (returns 0, never approximated):
 *   SWITCH_FRAME                 the syntax forces frame_size_override_flag and
 *                                VA does not carry the rest of that path
 *   still_picture = 1            reduced_still_picture_header is not in VA
 *   frame_id_numbers_present_flag = 1   current_frame_id and the per-ref delta
 *                                frame ids are not in VA
 *   error_resilient_mode on a non-intra frame (with enable_order_hint)  the 8
 *                                ref_order_hint syntax values are not in VA
 *   non-identity global motion  encoding it needs PrevGmParams, i.e. the
 *                                saved gm_params of the primary reference
 *                                frame, which VA does not carry
 *   apply_grain = 1              update_grain / film_grain_params_ref_idx are
 *                                not in VA (apply_grain = 0 is emitted)
 *   values the syntax would override (delta_q_present with base_q_idx == 0,
 *   forced force_integer_mv/allow_high_precision_mv mismatches, V/U deltas or
 *   qm_v/qm_u different while separate_uv_delta_q == 0, loop filter U/V levels
 *   nonzero while both luma levels are zero, a luma level above 63, ...)
 *
 * ASSUMPTIONS ABOUT THE SEQUENCE HEADER
 *
 * The caller must send a sequence header built by tva_av1_build_seq_header
 * with the same tva_av1_seq_extras.  That pins the values this header has no
 * way to know: decoder_model_info_present_flag = 0 (no temporal_point_info,
 * no buffer_removal_time_present_flag), reduced_still_picture_header = 0,
 * max_frame_width/height equal to the picture size used here, and
 * frame_width_bits_minus_1 minimal (not needed while frame_size_override_flag
 * is 0, but the frame size is the sequence maximum).
 */
#ifndef TVA_AV1_FRAME_H
#define TVA_AV1_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include <va/va.h>

#include "tva_av1_obu.h"

/* Upper bound for the prefix this builder emits: uncompressed_header bits
 * (the largest supported shape, segmentation plus 64x64 non-uniform tiles, is
 * well under 400 bytes), byte alignment, and the tile group header. */
#define TVA_AV1_FRAME_HEADER_MAX 512

/* Per-frame facts VADecPictureParameterBufferAV1 does not carry.  Like
 * tva_av1_seq_extras this is an attestation, not a bag of hints: every member
 * must be the stream's value.  Passing NULL refuses the build. */
typedef struct tva_av1_frame_extras {
    /* 8 bits, coded on every frame except KEY_FRAME + show_frame and
     * SWITCH_FRAME (both forced to 0xff by the syntax). */
    uint8_t refresh_frame_flags;

    /* RefOrderHint[0..7] before this frame.  Only read when order hints are
     * enabled and skip mode can apply; still part of the contract. */
    uint8_t ref_order_hint[8];

    /* 2-bit tile_size_bytes_minus_1; coded when the frame has more than one
     * tile.  0..3. */
    uint8_t tile_size_bytes_minus_1;

    /* Tile group this slice buffer belongs to.  For a single group covering
     * the whole frame pass 0 and TileCols*TileRows-1 (the tile counts are in
     * the picture buffer). */
    uint16_t tg_start;
    uint16_t tg_end;
} tva_av1_frame_extras;

/*
 * Build the OBU_FRAME payload prefix for one coded frame (see "WHAT IS
 * EMITTED" above) into `out`.
 *
 * Returns the number of bytes written, or 0 when the inputs are outside what
 * this builder models.  `out` is only written when the whole prefix
 * succeeded; on 0 it is byte-for-byte untouched.
 *
 * `pic` is the frame's VADecPictureParameterBufferAV1, `seq` the sequence
 * facts used for tva_av1_build_seq_header, `extras` the per-frame facts above.
 */
size_t tva_av1_build_frame_header(const VADecPictureParameterBufferAV1 *pic,
                                  const tva_av1_seq_extras *seq,
                                  const tva_av1_frame_extras *extras,
                                  uint8_t *out, size_t cap);

#endif /* TVA_AV1_FRAME_H */
