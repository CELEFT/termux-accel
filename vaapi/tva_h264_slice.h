/*
 * tva_h264_slice.h - H.264 slice header parser (Phase 1, source tagging)
 *
 * SPDX-License-Identifier: MIT
 *
 * Parses the slice_header() syntax (H.264 7.3.3) far enough to recover the
 * picture parameter set id and the reference-list override values.  The point
 * is NOT to recover the PPS default (impossible when the slice's
 * num_ref_idx_active_override_flag is 0 - the active counts then live in the
 * PPS, not the slice), but to know, per slice, whether the override flag is
 * set and, when it is, what the slice actually declared.  See
 * doc/VAAPI-FULL-AND-VKVIDEO-DESIGN.md Phase 1 and the hard constraints in
 * doc/TERMUX-ACCEL.md (do not turn VA-reported values into a PPS default).
 */
#ifndef TVA_H264_SLICE_H
#define TVA_H264_SLICE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SPS-level fields needed to size u(v) fields in the slice header.  All come
 * from VAPictureParameterBufferH264.seq_fields at runtime; this struct keeps
 * the parser free of any VA dependency so it can be unit tested alone. */
typedef struct tva_h264_sps_info {
    uint32_t log2_max_frame_num_minus4;      /* 0..12 */
    uint32_t pic_order_cnt_type;             /* 0..2 */
    uint32_t log2_max_pic_order_cnt_lsb_minus4;
    uint32_t frame_mbs_only_flag;
    uint32_t delta_pic_order_always_zero_flag;
    uint32_t redundant_pic_cnt_present_flag;
} tva_h264_sps_info_t;

typedef struct tva_h264_slice_hdr {
    uint32_t nal_unit_type;          /* 1..5 for slice data */
    uint32_t nal_ref_idc;
    uint32_t first_mb_in_slice;
    uint32_t slice_type;             /* 0..9 (mod 5: I/P/B/SP/SI) */
    uint32_t pic_parameter_set_id;
    uint32_t frame_num;
    uint32_t field_pic_flag;
    uint32_t bottom_field_flag;
    uint32_t idr_pic_id;             /* valid iff nal_unit_type == 5 */
    int32_t  pic_order_cnt_lsb;      /* valid iff poc_type == 0; -1 otherwise */
    uint32_t has_override;           /* num_ref_idx_active_override_flag */
    int32_t  l0_active_minus1;       /* valid iff has_override && P/B */
    int32_t  l1_active_minus1;       /* valid iff has_override && B */
    uint32_t is_i, is_p, is_b;
} tva_h264_slice_hdr_t;

/*
 * Parse an Annex-B slice NAL.  `data`/`len` may include a 3- or 4-byte start
 * code; the NAL header is expected to be a slice (type 1..5).  Emulation
 * prevention bytes (00 00 03) are removed before parsing.
 *
 * Returns 0 on success, -1 on a structural error (truncated, illegal
 * Exp-Golomb, unexpected NAL type).  On error `out` is left untouched.
 */
int tva_h264_slice_parse(const uint8_t *data, size_t len,
                         const tva_h264_sps_info_t *sps,
                         tva_h264_slice_hdr_t *out);

#ifdef __cplusplus
}
#endif
#endif /* TVA_H264_SLICE_H */
