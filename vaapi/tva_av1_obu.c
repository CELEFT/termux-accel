/*
 * tva_av1_obu.c - synthesise an AV1 sequence header OBU from VA-API decode
 *                 parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * ffmpeg's VA-API AV1 decoder parses the sequence header itself and forwards
 * only per-tile data.  MediaCodec needs the sequence header to decode at all.
 * Measured on samples/real_av1_4k_60f.ivf: smoke path (header from the stream)
 * 60/60 frames; ffmpeg + VA-API (tiles only) stored nothing.  This file puts
 * the header back from the fields VA-API does forward, exactly as
 * tva_h264_sps.c puts back the H.264 parameter sets.
 *
 * SCOPE
 *
 * Non-reduced sequence headers for video sequences (still_picture = 0).  The
 * syntax order below is AV1 spec 5.5.1, not something to reconstruct from
 * memory: one wrong bit in this header makes every following OBU unparseable,
 * and the decoder reports success while producing no frames.
 *
 * FIELD PROVENANCE
 *
 * From VADecPictureParameterBufferAV1:
 *   seq_profile                        profile
 *   still_picture                      seq_info_fields.fields.still_picture
 *   use_128x128_superblock             seq_info_fields.fields.use_128x128_superblock
 *   enable_filter_intra                seq_info_fields.fields.enable_filter_intra
 *   enable_intra_edge_filter           seq_info_fields.fields.enable_intra_edge_filter
 *   enable_interintra_compound         seq_info_fields.fields.enable_interintra_compound
 *   enable_masked_compound             seq_info_fields.fields.enable_masked_compound
 *   enable_dual_filter                 seq_info_fields.fields.enable_dual_filter
 *   enable_order_hint                  seq_info_fields.fields.enable_order_hint
 *   enable_jnt_comp                    seq_info_fields.fields.enable_jnt_comp
 *   enable_cdef                        seq_info_fields.fields.enable_cdef
 *   order_hint_bits_minus_1            order_hint_bits_minus_1
 *   high_bitdepth / twelve_bit         bit_depth_idx
 *   mono_chrome                        seq_info_fields.fields.mono_chrome
 *   matrix_coefficients                matrix_coefficients (only coded when
 *                                      the colour description is present)
 *   color_range                        seq_info_fields.fields.color_range
 *   subsampling_x / subsampling_y      seq_info_fields.fields.subsampling_*
 *   max_frame_width_minus_1            frame_width_minus1
 *   max_frame_height_minus_1           frame_height_minus1
 *   film_grain_params_present          seq_info_fields.fields.film_grain_params_present
 *
 * From tva_av1_seq_extras, because no VA-API decode buffer carries them:
 *   seq_level_idx, seq_tier, enable_superres, enable_restoration,
 *   enable_warped_motion, enable_ref_frame_mvs,
 *   seq_force_screen_content_tools, seq_force_integer_mv, the frame id
 *   numbers, color_description_present_flag, color_primaries,
 *   transfer_characteristics, chroma_sample_position and
 *   separate_uv_delta_q.
 *
 * Deliberately not emitted (a header without them is complete and valid, and
 * this module is for the synthesis path, where the frame header is written to
 * match this header):
 *   timing_info_present_flag = 0
 *   initial_display_delay_present_flag = 0
 *   decoder_model_info_present_flag = 0 (follows from the previous two)
 *   operating_points_cnt_minus_1 = 0, operating_point_idc[0] = 0
 *   reduced_still_picture_header = 0
 * For a stream that signals timing info, an initial display delay or several
 * operating points, a byte comparison against the stream will differ from
 * those bits on; every field that affects decoding is still the stream's own
 * value.  This is feature omission, not zero-filling an unknown field: the
 * caller never has to invent these values.  It does mean that a driver which
 * forwards the *stream's* frame headers instead of synthesising them would
 * need these blocks too; no such path exists here.
 *
 * frame_width_bits_minus_1 / frame_height_bits_minus_1 are emitted minimally:
 * the fewest bits that can hold max_frame_*_minus_1.  A stream's encoder may
 * have chosen a wider field; the syntax stays valid, but a frame-header
 * synthesiser must use the same width this builder chose.  VA-API does not
 * carry the encoder's choice.
 *
 * VADecPictureParameterBufferAV1.frame_width_minus1 is the current picture's
 * width, not the sequence maximum.  For the usual single-resolution sequence
 * they are equal.  A sequence that changes resolution must re-emit this
 * header with the new size anyway, and the driver has to notice that change
 * from the surface size.
 */
#include <stdint.h>
#include <string.h>

#include <va/va.h>

#include "tva_av1_obu.h"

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
    for (int i = n - 1; i >= 0; i--)
        bw_bit(w, (v >> i) & 1u);
}

/* trailing_bits(): one stop bit, zeroes to the byte boundary.  The OBU size
 * is chosen from the final bit count, so this also finishes the payload. */
static void bw_trailing(struct bw *w)
{
    bw_bit(w, 1);
    while (w->bits & 7)
        bw_bit(w, 0);
}

/* --------------------------------------------------------------- leb128 */
/* obu_size is leb128() (AV1 spec 4.10.5): little-endian base-128 groups,
 * high bit set while more groups follow. */
static size_t put_leb128(uint8_t *p, uint32_t v)
{
    size_t n = 0;
    do {
        uint8_t b = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v)
            b |= 0x80u;
        p[n++] = b;
    } while (v);
    return n;
}

/* Fewest bits that can hold v (v >= 1). */
static unsigned bits_for(uint32_t v)
{
    unsigned n = 1;
    while (v >>= 1)
        n++;
    return n;
}

/* ------------------------------------------------------------- builder */
size_t tva_av1_build_seq_header(const VADecPictureParameterBufferAV1 *pic,
                                const tva_av1_seq_extras *x,
                                uint8_t *out, size_t cap)
{
    /* Entry contract.  NULL extras is a refusal, not "use defaults": every
     * field it carries is missing from VA-API, and a zero default would make
     * the header lie about the sequence. */
    if (!pic || !x || !out || cap == 0)
        return 0;

    const unsigned profile      = pic->profile;
    const unsigned still        = pic->seq_info_fields.fields.still_picture;
    const unsigned mono         = pic->seq_info_fields.fields.mono_chrome;
    const unsigned color_range  = pic->seq_info_fields.fields.color_range;
    const unsigned sub_x        = pic->seq_info_fields.fields.subsampling_x;
    const unsigned sub_y        = pic->seq_info_fields.fields.subsampling_y;
    const unsigned wide_sb      = pic->seq_info_fields.fields.use_128x128_superblock;
    const unsigned filter_intra = pic->seq_info_fields.fields.enable_filter_intra;
    const unsigned intra_edge   = pic->seq_info_fields.fields.enable_intra_edge_filter;
    const unsigned interintra   = pic->seq_info_fields.fields.enable_interintra_compound;
    const unsigned masked       = pic->seq_info_fields.fields.enable_masked_compound;
    const unsigned dual_filter  = pic->seq_info_fields.fields.enable_dual_filter;
    const unsigned order_hint   = pic->seq_info_fields.fields.enable_order_hint;
    const unsigned jnt_comp     = pic->seq_info_fields.fields.enable_jnt_comp;
    const unsigned cdef         = pic->seq_info_fields.fields.enable_cdef;
    const unsigned film_grain   = pic->seq_info_fields.fields.film_grain_params_present;

    const uint32_t w_m1 = pic->frame_width_minus1;
    const uint32_t h_m1 = pic->frame_height_minus1;

    /* ------------------------------------------------ what can be said --- */

    /* seq_profile is 3 bits; 3..7 are reserved by the spec. */
    if (profile > 2)
        return 0;

    /* reduced_still_picture_header is not in VA-API, and a still picture may
     * legally use either header form.  Guessing would change the frame header
     * syntax, so still-picture sequences are outside this builder. */
    if (still)
        return 0;

    /* A reserved bit set means the header layout this code was written
     * against is not the layout the caller's libva is using.  Refuse rather
     * than read the wrong fields. */
    if (pic->seq_info_fields.fields.reserved != 0)
        return 0;

    if (pic->bit_depth_idx > 2)
        return 0;
    const unsigned depth = pic->bit_depth_idx == 0 ? 8 :
                           pic->bit_depth_idx == 1 ? 10 : 12;
    /* twelve_bit is only coded for profile 2, so 12 bit in profiles 0/1 is
     * not representable at all. */
    if (depth == 12 && profile != 2)
        return 0;
    /* color_config() does not code mono_chrome for profile 1 and fixes it to
     * 0; a monochrome profile 1 request cannot be expressed. */
    if (profile == 1 && mono)
        return 0;

    /* VA-API stores width/height minus one.  A zero value would claim a 1x1
     * frame, which is also the exact fingerprint of an all-zero or
     * uninitialised parameter buffer.  No AV1 decode path on this device
     * produces one, so this is refused instead of emitted. */
    if (w_m1 < 1 || h_m1 < 1)
        return 0;
    const unsigned w_bits = bits_for(w_m1);
    const unsigned h_bits = bits_for(h_m1);
    if (w_bits > 16 || h_bits > 16)         /* not reachable with uint16_t */
        return 0;

    /* ------------------------------------------- extras must be in range --- */
    if (x->seq_level_idx > 31)
        return 0;
    if (x->seq_tier > 1)
        return 0;
    /* The syntax only codes the tier for levels above 7 and fixes it to 0
     * otherwise. */
    if (x->seq_level_idx <= 7 && x->seq_tier != 0)
        return 0;
    if (x->enable_superres > 1 || x->enable_restoration > 1 ||
        x->enable_warped_motion > 1 || x->enable_ref_frame_mvs > 1 ||
        x->separate_uv_delta_q > 1 ||
        x->frame_id_numbers_present_flag > 1 ||
        x->color_description_present_flag > 1)
        return 0;
    if (x->seq_force_screen_content_tools > 2 ||
        x->seq_force_integer_mv > 2)
        return 0;
    /* With seq_force_screen_content_tools == 0 the syntax assigns
     * SELECT_INTEGER_MV and codes no integer-MV flag; ask for that value so
     * a contradictory request is visible instead of silently ignored. */
    if (x->seq_force_screen_content_tools == 0 &&
        x->seq_force_integer_mv != 2)
        return 0;

    /* chroma_sample_position is a 2-bit syntax element. */
    if (x->chroma_sample_position > 3)
        return 0;

    if (order_hint) {
        if (pic->order_hint_bits_minus_1 > 7)   /* 3-bit syntax element */
            return 0;
    } else {
        /* Both are coded only when order hints are on; the syntax forces
         * them to 0 otherwise.  A non-zero VA/extra value here means the
         * inputs disagree about the sequence. */
        if (jnt_comp)
            return 0;
        if (x->enable_ref_frame_mvs)
            return 0;
    }

    if (x->frame_id_numbers_present_flag) {
        if (x->delta_frame_id_length_minus_2 > 15)      /* 4-bit */
            return 0;
        if (x->additional_frame_id_length_minus_1 > 7)  /* 3-bit */
            return 0;
    }

    /* ------------------------------------------------------------ colour --- */
    const unsigned have_cd = x->color_description_present_flag;
    /* When the description is absent, color_primaries/transfer/matrix are
     * not coded; the spec assigns CP/TC/MC_UNSPECIFIED (2) to the derived
     * values, and the MC_IDENTITY special case cannot trigger. */
    const unsigned cp = have_cd ? x->color_primaries : 2;
    const unsigned tc = have_cd ? x->transfer_characteristics : 2;
    const unsigned mc = have_cd ? pic->matrix_coefficients : 2;

    /* Spec 6.4.2: MC_IDENTITY requires 4:4:4. */
    if (have_cd && mc == 0 && (sub_x || sub_y))
        return 0;

    /* The CP_BT_709 / TC_SRGB / MC_IDENTITY colour case is the one branch of
     * color_config() that codes neither color_range nor subsampling: it
     * implies full range 4:4:4.  That combination is only conformant for
     * profile 1 (8/10-bit) or profile 2 at 12 bit. */
    const unsigned special = !mono && have_cd &&
                             cp == 1 && tc == 13 && mc == 0;
    if (special && !(profile == 1 || (profile == 2 && depth == 12)))
        return 0;

    if (mono) {
        /* color_config()'s monochrome branch returns before
         * separate_uv_delta_q is coded, and the syntax fixes 4:0:0. */
        if (sub_x != 1 || sub_y != 1)
            return 0;
        if (x->separate_uv_delta_q != 0)
            return 0;
    } else if (special) {
        /* The picture buffer has to agree with the values the syntax will
         * imply, or the header describes a different format than the frames
         * the driver has. */
        if (color_range != 1)
            return 0;
        if (sub_x != 0 || sub_y != 0)
            return 0;
    } else {
        /* Every other branch codes color_range, then derives subsampling
         * from the profile and bit depth; VA-API reports what it derived.
         * Refuse a mismatch instead of writing a header that disagrees with
         * the pictures. */
        if (profile == 2 && depth == 12) {
            /* Both bits are coded, but subsampling_y only when x is 1. */
            if (sub_x == 0 && sub_y != 0)
                return 0;
        } else if (profile == 2) {
            if (sub_x != 1 || sub_y != 0)       /* 4:2:2 is implied */
                return 0;
        } else if (profile == 1) {
            if (sub_x != 0 || sub_y != 0)       /* 4:4:4 is implied */
                return 0;
        } else {
            if (sub_x != 1 || sub_y != 1)       /* 4:2:0 is implied */
                return 0;
        }
    }

    /* ----------------------------------------------------------- payload --- */
    uint8_t payload[24];
    _Static_assert(sizeof payload + 2 <= TVA_AV1_SEQ_HEADER_MAX,
                   "sequence header payload bound is stale");

    struct bw w;
    memset(payload, 0, sizeof payload);
    bw_init(&w, payload, sizeof payload);

    bw_bits(&w, profile, 3);            /* seq_profile */
    bw_bit(&w, 0);                      /* still_picture (refused above) */
    bw_bit(&w, 0);                      /* reduced_still_picture_header */
    bw_bit(&w, 0);                      /* timing_info_present_flag */
    bw_bit(&w, 0);                      /* initial_display_delay_present_flag */
    bw_bits(&w, 0, 5);                  /* operating_points_cnt_minus_1 */
    bw_bits(&w, 0, 12);                 /* operating_point_idc[0] */
    bw_bits(&w, x->seq_level_idx, 5);   /* seq_level_idx[0] */
    if (x->seq_level_idx > 7)
        bw_bit(&w, x->seq_tier);        /* seq_tier[0] */

    bw_bits(&w, w_bits - 1, 4);         /* frame_width_bits_minus_1 */
    bw_bits(&w, h_bits - 1, 4);         /* frame_height_bits_minus_1 */
    bw_bits(&w, w_m1, (int)w_bits);     /* max_frame_width_minus_1 */
    bw_bits(&w, h_m1, (int)h_bits);     /* max_frame_height_minus_1 */

    bw_bit(&w, x->frame_id_numbers_present_flag);
    if (x->frame_id_numbers_present_flag) {
        bw_bits(&w, x->delta_frame_id_length_minus_2, 4);
        bw_bits(&w, x->additional_frame_id_length_minus_1, 3);
    }

    bw_bit(&w, wide_sb);                /* use_128x128_superblock */
    bw_bit(&w, filter_intra);           /* enable_filter_intra */
    bw_bit(&w, intra_edge);             /* enable_intra_edge_filter */
    bw_bit(&w, interintra);             /* enable_interintra_compound */
    bw_bit(&w, masked);                 /* enable_masked_compound */
    bw_bit(&w, x->enable_warped_motion);
    bw_bit(&w, dual_filter);            /* enable_dual_filter */
    bw_bit(&w, order_hint);             /* enable_order_hint */
    if (order_hint) {
        bw_bit(&w, jnt_comp);           /* enable_jnt_comp */
        bw_bit(&w, x->enable_ref_frame_mvs);
    }

    /* seq_choose_screen_content_tools / seq_force_screen_content_tools.
     * A requested force value of 2 is written as "choose" (one bit); 0/1 is
     * written as choose=0 followed by the value. */
    if (x->seq_force_screen_content_tools == 2) {
        bw_bit(&w, 1);
    } else {
        bw_bit(&w, 0);
        bw_bit(&w, x->seq_force_screen_content_tools);
    }
    if (x->seq_force_screen_content_tools > 0) {
        if (x->seq_force_integer_mv == 2) {
            bw_bit(&w, 1);
        } else {
            bw_bit(&w, 0);
            bw_bit(&w, x->seq_force_integer_mv);
        }
    }

    if (order_hint)
        bw_bits(&w, pic->order_hint_bits_minus_1, 3);

    bw_bit(&w, x->enable_superres);
    bw_bit(&w, cdef);                   /* enable_cdef */
    bw_bit(&w, x->enable_restoration);

    /* ------------------------------------------------------ color_config --- */
    const unsigned high_bitdepth = depth >= 10;
    bw_bit(&w, high_bitdepth);
    if (profile == 2 && high_bitdepth)
        bw_bit(&w, depth == 12);        /* twelve_bit */
    if (profile != 1)                   /* mono_chrome is not coded for profile 1 */
        bw_bit(&w, mono);
    bw_bit(&w, have_cd);
    if (have_cd) {
        bw_bits(&w, x->color_primaries, 8);
        bw_bits(&w, x->transfer_characteristics, 8);
        bw_bits(&w, pic->matrix_coefficients, 8);
    }

    if (mono) {
        /* No subsampling bits, no chroma_sample_position, no
         * separate_uv_delta_q in this branch. */
        bw_bit(&w, color_range);
    } else if (!special) {
        bw_bit(&w, color_range);
        if (profile == 2 && depth == 12) {
            bw_bit(&w, sub_x);
            if (sub_x)
                bw_bit(&w, sub_y);
        }
        /* profile 0 implies 4:2:0, profile 1 4:4:4, profile 2 at 8/10 bit
         * 4:2:2; the syntax codes no bits for those. */
        if (sub_x && sub_y)
            bw_bits(&w, x->chroma_sample_position, 2);
    }
    /* The special colour case codes neither color_range nor subsampling. */

    if (!mono)
        bw_bit(&w, x->separate_uv_delta_q);

    bw_bit(&w, film_grain);             /* film_grain_params_present */
    bw_trailing(&w);

    if (w.over)
        return 0;

    /* -------------------------------------------------------------- OBU --- */
    const size_t payload_len = w.bits / 8;   /* trailing bits aligned it */

    uint8_t obu[TVA_AV1_SEQ_HEADER_MAX];
    size_t o = 0;
    /* obu_forbidden_bit=0, obu_type=OBU_SEQUENCE_HEADER(1),
     * obu_extension_flag=0, obu_has_size_field=1, obu_reserved_1bit=0. */
    obu[o++] = (uint8_t)((1u << 3) | (1u << 1));
    o += put_leb128(obu + o, (uint32_t)payload_len);
    if (o + payload_len > sizeof obu)
        return 0;
    memcpy(obu + o, payload, payload_len);
    o += payload_len;

    /* Refuse rather than truncate.  The output is written only now, so a
     * failed build leaves the caller's buffer byte-for-byte untouched. */
    if (o > cap)
        return 0;
    memcpy(out, obu, o);
    return o;
}
