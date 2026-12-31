/*
 * tva_h264_sps.c - rebuild H.264 SPS/PPS from the VA-API parameter buffers
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * When ffmpeg drives VA-API decode it does NOT hand the driver the parameter
 * sets.  Measured: vaRenderPicture receives VAPictureParameterBufferH264,
 * VAIQMatrixBuffer, VASliceParameterBufferH264 and then a VASliceData buffer
 * whose first bytes are `65 88 84 27` - a bare IDR slice NAL, no start code,
 * no SPS, no PPS.  The x264 stream on disk has them; ffmpeg consumed them and
 * only forwards the slice.
 *
 * MediaCodec cannot decode without the parameter sets, so the driver has to
 * put them back.  That is what Mesa's VA drivers do as well: VA-API hands the
 * driver every field the SPS is built from, in decoded form, precisely so the
 * driver can re-emit it.
 *
 * SCOPE
 *
 * H.264 progressive, 4:2:0, 8-bit, frame_mbs_only.  That covers what ffmpeg
 * produces for this phase.  Everything outside it is refused rather than
 * approximated: a SPS that disagrees with the slice headers makes the decoder
 * reject every slice, and it does so silently.
 */
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include <va/va.h>

/* ------------------------------------------------------------------ bits */
struct bw {
    uint8_t *p;
    size_t   cap;
    size_t   bits;
    int      over;
};

static void bw_init(struct bw *w, uint8_t *p, size_t cap)
{
    w->p = p; w->cap = cap; w->bits = 0; w->over = 0;
}

static void bw_bit(struct bw *w, unsigned v)
{
    size_t byte = w->bits >> 3;
    if (byte >= w->cap) { w->over = 1; w->bits++; return; }
    if (w->bits & 7)
        w->p[byte] |= (uint8_t)((v & 1) << (7 - (w->bits & 7)));
    else
        w->p[byte] = (uint8_t)((v & 1) << 7);
    w->bits++;
}

static void bw_bits(struct bw *w, unsigned v, int n)
{
    for (int i = n - 1; i >= 0; i--)
        bw_bit(w, (v >> i) & 1u);
}

/* Exp-Golomb, ue(v). */
static void bw_ue(struct bw *w, unsigned v)
{
    if (v == 0xFFFFFFFFu) { w->over = 1; return; }   /* v + 1 would wrap */
    unsigned x = v + 1;
    int len = 0;
    for (unsigned t = x; t; t >>= 1)
        len++;
    for (int i = 0; i < len - 1; i++)
        bw_bit(w, 0);
    bw_bits(w, x, len);
}

/* Signed Exp-Golomb, se(v). */
static void bw_se(struct bw *w, int v)
{
    /* Map without signed overflow: negative values would otherwise need
     * -2 * v, which is undefined for v == INT_MIN. */
    unsigned u;
    if (v <= 0) {
        if (v < -0x3FFFFFFF) { w->over = 1; return; }
        u = (unsigned)(-2 * v);
    } else {
        if (v > 0x3FFFFFFF) { w->over = 1; return; }
        u = (unsigned)(2 * v - 1);
    }
    bw_ue(w, u);
}

/* rbsp_trailing_bits: a stop bit, then zeroes to the byte boundary. */
static void bw_trailing(struct bw *w)
{
    bw_bit(w, 1);
    while (w->bits & 7)
        bw_bit(w, 0);
}

/* ------------------------------------------------------------------ NALs */
/* Wrap an RBSP in a NAL header and Annex-B start code, inserting the
 * emulation-prevention bytes required by H.264 7.4.1: any 00 00 00/01/02/03
 * inside the payload must become 00 00 03 xx, or a decoder sees a start code
 * in the middle of the picture header. */
static size_t emit_nal(uint8_t *out, size_t cap, uint8_t nal_ref_idc,
                       uint8_t type, const uint8_t *rbsp, size_t rbsp_len)
{
    size_t o = 0;
    int zeros = 0;
    if (cap < 5 + rbsp_len * 3 / 2 + 8)
        return 0;
    out[o++] = 0; out[o++] = 0; out[o++] = 0; out[o++] = 1;
    out[o++] = (uint8_t)((nal_ref_idc << 5) | (type & 0x1f));
    for (size_t i = 0; i < rbsp_len; i++) {
        if (zeros >= 2 && rbsp[i] <= 3) {
            out[o++] = 3;
            zeros = 0;
        }
        out[o++] = rbsp[i];
        if (rbsp[i] == 0) zeros++;
        else              zeros = 0;
    }
    return o;
}

/* ------------------------------------------------------------- generator */
static uint32_t profile_idc_of(VAProfile p, int *chroma_base)
{
    *chroma_base = 1;                    /* 4:2:0 */
    switch (p) {
    case VAProfileH264ConstrainedBaseline: return 66;
    case VAProfileH264Main:                return 77;
    case VAProfileH264High:                return 100;
    default:                               return 0;
    }
}

/*
 * Build a self-contained Annex-B SPS+PPS pair matching `pic`.
 *
 * Returns the number of bytes written to `out`, or 0 when the parameters are
 * outside what this builder can express.  Zero means "do not fake it": the
 * caller must then leave the stream alone rather than hand MediaCodec a SPS
 * that contradicts the slices.
 */
size_t tva_h264_build_sps_pps_ex(const VAPictureParameterBufferH264 *pic,
                                 int num_ref_l0_default_minus1,
                                 int num_ref_l1_default_minus1,
                                 unsigned int pps_id,
                                 VAProfile profile,
                                 uint8_t *out, size_t cap)
{
    /* pic_parameter_set_id is ue(v) in [0, 255] (H.264 7.3.2.2).  The SPS this
     * builder emits always has seq_parameter_set_id 0 and the PPS references
     * it, so only the PPS's own id is variable (recovered from the slice
     * header by tva_h264_slice.c). */
    if (pps_id > 255)
        return 0;
    /* Contract: NULL inputs or a zero-capacity output are caller errors, and
     * the output buffer is only written when the whole SPS+PPS pair succeeded.
     * A partial parameter set is worse than none - a caller that trusted the
     * length would submit it and the decoder would accept a syntax error. */
    if (!pic || !out || cap == 0)
        return 0;

    uint8_t final[512];
    if (cap > sizeof final)
        cap = sizeof final;
    uint8_t rbsp[256];
    struct bw w;
    size_t total = 0, n;

    int chroma_base = 1;
    uint32_t prof = profile_idc_of(profile, &chroma_base);
    if (!prof)
        return 0;

    /* Only what this builder models.  Anything else is refused. */
    if (pic->seq_fields.bits.chroma_format_idc != 1)     return 0;
    if (!pic->seq_fields.bits.frame_mbs_only_flag)       return 0;
    if (pic->bit_depth_luma_minus8 != 0)                 return 0;
    if (pic->bit_depth_chroma_minus8 != 0)               return 0;
    if (pic->seq_fields.bits.pic_order_cnt_type > 2)     return 0;

    /* ------------------------------------------------------------- SPS --- */
    memset(rbsp, 0, sizeof(rbsp));
    bw_init(&w, rbsp, sizeof(rbsp));

    bw_bits(&w, prof, 8);                            /* profile_idc        */
    bw_bits(&w, 0, 8);                               /* constraint flags   */
    /* level_idc: VAPictureParameterBufferH264 does NOT carry it, so this is
     * a fixed declaration.  It is one of the remaining differences from the
     * stream's own SPS (which says 31) and part of the open bisect. */
    bw_bits(&w, 40, 8);                              /* level_idc (4.0)    */
    bw_ue(&w, 0);                                    /* sps id             */
    if (prof == 100) {
        bw_ue(&w, 1);                                /* chroma_format_idc  */
        bw_ue(&w, 0);                                /* bit_depth_luma - 8 */
        bw_ue(&w, 0);                                /* bit_depth_chroma-8 */
        bw_bit(&w, 0);                               /* qpprime_y_zero     */
        bw_bit(&w, 0);                               /* seq_scaling_matrix */
    }
    bw_ue(&w, pic->seq_fields.bits.log2_max_frame_num_minus4);
    bw_ue(&w, pic->seq_fields.bits.pic_order_cnt_type);
    if (pic->seq_fields.bits.pic_order_cnt_type == 0)
        bw_ue(&w, pic->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4);
    else if (pic->seq_fields.bits.pic_order_cnt_type == 1) {
        bw_bit(&w, pic->seq_fields.bits.delta_pic_order_always_zero_flag);
        bw_se(&w, 0);                                /* offset_for_non_ref */
        bw_se(&w, 0);                                /* offset_for_top_bot */
        bw_ue(&w, 0);                                /* num_ref_frames_in  */
    }
    bw_ue(&w, pic->num_ref_frames);
    bw_bit(&w, 0);                                   /* gaps_in_frame_num  */

    bw_ue(&w, pic->picture_width_in_mbs_minus1);
    /* picture_height_in_mbs_minus1 is in MAP UNITS; with frame_mbs_only=1 a
     * map unit is a frame, so it is the value VA-API reports directly. */
    bw_ue(&w, pic->picture_height_in_mbs_minus1);
    bw_bit(&w, 1);                                   /* frame_mbs_only     */
    bw_bit(&w, pic->seq_fields.bits.direct_8x8_inference_flag);
    bw_bit(&w, 0);                                   /* frame_cropping     */

    /* VUI with timing info only.
     *
     * A minimal SPS with no VUI at all is legal, and a software decoder does
     * not care - but the hardware decoder on this device accepts input and
     * then stops producing after three pictures.  Measured: the identical
     * slices decoded 90/90 when the stream's own SPS/PPS were handed over
     * instead of the synthesised pair, and the only structural difference
     * between the two SPS is this block. */
    bw_bit(&w, 1);                                   /* vui_parameters     */
    bw_bit(&w, 0);                                   /* aspect_ratio_info  */
    bw_bit(&w, 0);                                   /* overscan_info      */
    bw_bit(&w, 0);                                   /* video_signal_type  */
    bw_bit(&w, 0);                                   /* chroma_loc_info    */
    bw_bit(&w, 1);                                   /* timing_info        */
    bw_bits(&w, 1, 32);                              /* num_units_in_tick  */
    bw_bits(&w, 50, 32);                             /* time_scale (25Hz×2) */
    bw_bit(&w, 1);                                   /* fixed_frame_rate   */
    bw_bit(&w, 0);                                   /* nal_hrd_parameters */
    bw_bit(&w, 0);                                   /* vcl_hrd_parameters */
    bw_bit(&w, 0);                                   /* pic_struct_present */
    bw_bit(&w, 0);                                   /* bitstream_restrict */
    bw_trailing(&w);

    if (w.over) return 0;
    n = emit_nal(final, sizeof final, 3, 7, rbsp, (w.bits + 7) / 8);
    if (!n) return 0;
    total = n;

    /* ------------------------------------------------------------- PPS --- */
    memset(rbsp, 0, sizeof(rbsp));
    bw_init(&w, rbsp, sizeof(rbsp));
    bw_ue(&w, pps_id);                               /* pps id             */
    bw_ue(&w, 0);                                    /* sps id             */
    bw_bit(&w, pic->pic_fields.bits.entropy_coding_mode_flag);
    bw_bit(&w, pic->pic_fields.bits.pic_order_present_flag);
    bw_ue(&w, 0);                                    /* num_slice_groups-1 */
    /* These must come from the stream, not from a zero default.  A PPS that
     * claims fewer reference frames than the slices actually use makes the
     * decoder parse the reference indices of every P slice against the wrong
     * list, and a wrong pic_init_qp / chroma_qp_index_offset makes the
     * residual decode fail.  Measured on a real stream: the encoder wrote
     * l0_default=2, pic_init_qp=-3, chroma_qp_offset=-2, while a zero-default
     * PPS let software decode limp through with "negative number of zero
     * coeffs" and a hardware decoder stop after three pictures. */
    /* No silent zero-fill.  An absent or out-of-range default is refused:
     * a PPS that is syntactically valid but semantically wrong is worse than
     * none, because the decoder accepts it and then mis-parses every P slice. */
    if (num_ref_l0_default_minus1 < 0 || num_ref_l0_default_minus1 > 31)
        return 0;
    if (num_ref_l1_default_minus1 < 0 || num_ref_l1_default_minus1 > 31)
        return 0;
    if (pic->pic_init_qp_minus26 < -26 || pic->pic_init_qp_minus26 > 25)
        return 0;
    if (pic->pic_init_qs_minus26 < -26 || pic->pic_init_qs_minus26 > 25)
        return 0;
    if (pic->chroma_qp_index_offset < -12 || pic->chroma_qp_index_offset > 12)
        return 0;
    if (pic->pic_fields.bits.weighted_bipred_idc > 2)
        return 0;
    bw_ue(&w, (unsigned)num_ref_l0_default_minus1);
    bw_ue(&w, (unsigned)num_ref_l1_default_minus1);
    bw_bit(&w, pic->pic_fields.bits.weighted_pred_flag);
    bw_bits(&w, pic->pic_fields.bits.weighted_bipred_idc, 2);
    bw_se(&w, pic->pic_init_qp_minus26);
    bw_se(&w, pic->pic_init_qs_minus26);
    bw_se(&w, pic->chroma_qp_index_offset);
    bw_bit(&w, pic->pic_fields.bits.deblocking_filter_control_present_flag);
    bw_bit(&w, pic->pic_fields.bits.constrained_intra_pred_flag);
    bw_bit(&w, pic->pic_fields.bits.redundant_pic_cnt_present_flag);
    /* High profile (100) puts three more syntax elements in the PPS
     * (7.3.2.2).  Without them every following bit is shifted, the PPS is
     * garbage and the decoder stores nothing - measured on the High-profile
     * streams (VA profile=7) where the synthetic pair gave 0 frames while
     * the stream's own pair gave 90.  VA-API carries all three inputs. */
    if (prof == 100) {
        bw_bit(&w, pic->pic_fields.bits.transform_8x8_mode_flag);
        /* VA-API has only the decoded IQ matrices, not whether a scaling
         * matrix is present in the PPS; no real stream observed here uses
         * one.  pic_scaling_matrix_present_flag = 0 means the default
         * matrices apply when a slice asks for them. */
        bw_bit(&w, 0);
        if (pic->second_chroma_qp_index_offset < -12 ||
            pic->second_chroma_qp_index_offset > 12)
            return 0;
        bw_se(&w, pic->second_chroma_qp_index_offset);
    }
    bw_trailing(&w);

    if (w.over) return 0;
    n = emit_nal(final + total, sizeof final - total, 3, 8, rbsp, (w.bits + 7) / 8);
    if (!n) return 0;
    total += n;

    if (total > cap)          /* caller's buffer is smaller than the result */
        return 0;

    memcpy(out, final, total);        /* only now is the output touched */
    return total;
}

size_t tva_h264_build_sps_pps(const VAPictureParameterBufferH264 *pic,
                              int num_ref_l0_default_minus1,
                              int num_ref_l1_default_minus1,
                              VAProfile profile,
                              uint8_t *out, size_t cap)
{
    return tva_h264_build_sps_pps_ex(pic, num_ref_l0_default_minus1,
                                     num_ref_l1_default_minus1, 0, profile,
                                     out, cap);
}
