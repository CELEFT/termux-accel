/*
 * tva_av1_obu.h - synthesise an AV1 sequence header OBU from VA-API decode
 *                 parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * ffmpeg's VA-API decoder parses the AV1 sequence header itself and forwards
 * only per-tile data to the driver.  MediaCodec cannot decode AV1 without the
 * sequence header.  Measured on samples/real_av1_4k_60f.ivf: the smoke path
 * (parameter sets taken from the stream) decodes 60/60 frames, the ffmpeg path
 * (tiles only) stores nothing.  The sequence header has to be put back, the
 * same way tva_h264_sps.c puts back the H.264 SPS/PPS.
 *
 * WHAT VA-API CARRIES, AND WHAT IT DOES NOT
 *
 * VADecPictureParameterBufferAV1 carries most sequence-level fields, but not
 * all of them.  Reading /usr/include/va/va_dec_av1.h shows that the following
 * sequence header syntax elements have no field anywhere in the decode
 * parameter buffers:
 *
 *   seq_level_idx, seq_tier                 (no decode buffer carries a level)
 *   enable_superres, enable_restoration     (only the frame-level result)
 *   enable_warped_motion, enable_ref_frame_mvs
 *   seq_force_screen_content_tools / seq_force_integer_mv
 *   separate_uv_delta_q                     (only the per-plane deltas)
 *   color_primaries, transfer_characteristics
 *   frame id numbers and their lengths
 *   chroma_sample_position                   (declared as a deprecated 1-bit
 *                                            field, while the syntax element
 *                                            is 2 bits wide)
 *
 * These are not decoration: most gate frame-header syntax or change how the
 * tile data is parsed, while the colour description and chroma sample
 * position describe the samples and the level is a conformance declaration.
 * A wrong value can be accepted silently and then mis-parse the stream or
 * mislabel it.  They are therefore required inputs, never defaults.  This
 * module does not zero-fill them: pass NULL and it refuses to build anything.
 *
 * The caller is expected to have these facts from the stream's own sequence
 * header (capture it once per sequence, the way the driver already sniffs
 * OBUs) or from configuration that states them explicitly.  Whichever way it
 * gets them, the caller is asserting they match the bitstream.
 *
 * Timing info, initial display delay, decoder model info and additional
 * operating points are deliberately not emitted.  A header without them is
 * complete and valid, and this module targets the synthesis path where the
 * frame header is written to match this header.  VA-API has no field for any
 * of them.  A caller comparing bytes against a stream that signals them will
 * see the difference start at those bits; every field that affects decoding
 * is still the stream's own value.  A driver that forwards the stream's own
 * frame headers instead of synthesising them would need those blocks too.
 */
#ifndef TVA_AV1_OBU_H
#define TVA_AV1_OBU_H

#include <stddef.h>
#include <stdint.h>

#include <va/va.h>

/* Upper bound on a sequence header OBU this builder emits: the largest
 * non-reduced header for the syntax it models is 17 payload bytes, plus the
 * one-byte OBU header and a one-byte leb128 length.  A caller can size its
 * buffer with this without knowing the stream. */
#define TVA_AV1_SEQ_HEADER_MAX 32

/*
 * The sequence-level facts that the AV1 sequence header needs and that
 * VADecPictureParameterBufferAV1 does not carry (see the file comment above).
 *
 * This is an attestation, not a set of hints: every member must be the value
 * the stream's sequence header declares.  Members that the syntax only codes
 * under a condition must still be in range; the builder ignores the ones the
 * chosen profile/feature combination does not code, except where a
 * contradictory value would make the requested header unrepresentable, in
 * which case it refuses.
 */
typedef struct tva_av1_seq_extras {
    /* No VA-API decode buffer carries the level or tier.  The level is a
     * conformance declaration rather than a decode parameter, but it is
     * mandatory syntax and there is no safe default, so it is required. */
    uint8_t seq_level_idx;              /* 0..31               */
    uint8_t seq_tier;                   /* 0..1; coded only when level > 7 */

    /* Sequence-level tool switches.  VA-API only reports the frame-level
     * outcome (use_superres, restoration types, allow_warped_motion,
     * use_ref_frame_mvs), which cannot distinguish "tool off" from "tool on
     * but unused by this frame". */
    uint8_t enable_superres;            /* 0/1 */
    uint8_t enable_restoration;         /* 0/1 */
    uint8_t enable_warped_motion;       /* 0/1 */
    uint8_t enable_ref_frame_mvs;       /* 0/1; coded only with order hint */

    /* How the sequence header answers the frame header's screen-content and
     * integer-MV questions.  2 means SELECT_*: the frame header carries the
     * bit (which VA-API does report per frame).  0 and 1 fix the value for
     * the whole sequence. */
    uint8_t seq_force_screen_content_tools;  /* 0, 1, or 2 */
    uint8_t seq_force_integer_mv;            /* 0, 1, or 2 */

    /* Frame id numbers.  They help a decoder notice dropped frames; they do
     * not change any sample.  Pass 0 for the flag when the stream omits
     * them (the usual case); the two lengths are then not coded. */
    uint8_t frame_id_numbers_present_flag;       /* 0/1 */
    uint8_t delta_frame_id_length_minus_2;       /* 0..15, coded when present */
    uint8_t additional_frame_id_length_minus_1;  /* 0..7,  coded when present */

    /* Colour description.  VA-API carries matrix_coefficients (in the picture
     * buffer) but not the primaries or the transfer function, and AV1 codes a
     * colour description as all three or none.  With the flag at 0 none of
     * the three is written and the two values below are ignored. */
    uint8_t color_description_present_flag;      /* 0/1 */
    uint8_t color_primaries;                     /* ISO/IEC 23091-4; coded when present */
    uint8_t transfer_characteristics;            /* ISO/IEC 23091-4; coded when present */

    /* va_dec_av1.h declares chroma_sample_position as a deprecated 1-bit
     * field although the syntax element is 2 bits and CSP_COLOCATED is 2.
     * Reading it from VA-API would silently truncate, so it comes from here.
     * Coded only for 4:2:0 (subsampling_x && subsampling_y) and not at all
     * for monochrome. */
    uint8_t chroma_sample_position;              /* 0..3 */

    /* separate_uv_delta_q gates the per-plane delta-q syntax in every frame
     * header.  VA-API reports the deltas themselves, which cannot distinguish
     * the two cases. */
    uint8_t separate_uv_delta_q;                 /* 0/1; not coded for mono */
} tva_av1_seq_extras;

/*
 * Build one complete OBU_SEQUENCE_HEADER (OBU header + leb128 length +
 * payload, with the payload's trailing bits) for `pic`.
 *
 * Returns the number of bytes written to `out`, or 0 when the inputs are not
 * representable.  The output buffer is only written when the whole OBU
 * succeeded: on 0 it is untouched, so a caller that trusts the length cannot
 * submit a half-written header.
 *
 * `extras` may not be NULL; see the field comments for why none of its
 * members can be defaulted from `pic`.  `pic` fields that this builder does
 * not model (still pictures, 12-bit outside profile 2, subsampling that
 * contradicts the profile, reserved bits set) are refused rather than
 * approximated.
 *
 * max_frame_width_minus_1 / max_frame_height_minus_1 are taken from
 * pic->frame_width_minus1 / frame_height_minus1.  VA-API fills those with the
 * current picture's size, not the sequence maximum; the two are equal for the
 * usual single-resolution sequence, which is also what the driver can decode
 * without re-sending a header.
 *
 * frame_width_bits_minus_1 / frame_height_bits_minus_1 are emitted minimally:
 * the fewest bits that hold the size.  A frame-header writer (the next piece
 * of this synthesizer) must derive them the same way, or its frame_size
 * syntax will not line up with this header.
 */
size_t tva_av1_build_seq_header(const VADecPictureParameterBufferAV1 *pic,
                                const tva_av1_seq_extras *extras,
                                uint8_t *out, size_t cap);

#endif /* TVA_AV1_OBU_H */
