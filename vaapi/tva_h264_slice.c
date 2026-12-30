/*
 * tva_h264_slice.c - H.264 slice header parser
 *
 * SPDX-License-Identifier: MIT
 */
#include "tva_h264_slice.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- bit reader */
struct br {
    const uint8_t *p;
    size_t nbits;         /* total available bits */
    size_t pos;           /* bits consumed */
};

static unsigned br_bit(struct br *r)
{
    if (r->pos >= r->nbits)
        return 0;               /* caller bounds-checks the important reads */
    unsigned b = (r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1;
    r->pos++;
    return b;
}

/* Return 0 on failure (overflow / would read past the end). */
static int br_u(struct br *r, unsigned n, uint32_t *out)
{
    if (n > 31 || r->pos + n > r->nbits)
        return -1;
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v = (v << 1) | br_bit(r);
    *out = v;
    return 0;
}

/* ue(v): leading zero count + payload; codeNum = 2^k - 1 + payload. */
static int br_ue(struct br *r, uint32_t *out)
{
    unsigned k = 0;
    while (r->pos < r->nbits && br_bit(r) == 0)
        k++;
    if (r->pos + k > r->nbits || k > 31)
        return -1;
    uint32_t payload = 0;
    if (k) {
        if (br_u(r, k, &payload) < 0)
            return -1;
    }
    uint64_t v = ((1ull << k) - 1) + payload;
    if (v > 0xffffffffull)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

/* se(v): codeNum -> signed. */
static int br_se(struct br *r, int32_t *out)
{
    uint32_t k = 0;
    if (br_ue(r, &k) < 0)
        return -1;
    int64_t v = (k & 1) ? (int64_t)((k + 1) / 2)
                        : -(int64_t)(k / 2);
    if (v > 0x7fffffffll || v < -0x80000000ll)
        return -1;
    *out = (int32_t)v;
    return 0;
}

/* ----------------------------------------------------- EPB / start code */
static size_t start_code_len(const uint8_t *d, size_t n)
{
    if (n >= 4 && d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 1)
        return 4;
    if (n >= 3 && d[0] == 0 && d[1] == 0 && d[2] == 1)
        return 3;
    return 0;
}

/* Copy the NAL payload into `rbsp` with emulation prevention bytes removed.
 * Returns the RBSP length or -1 on overflow. */
static int strip_epb(const uint8_t *nal, size_t nlen, uint8_t *rbsp, size_t cap)
{
    size_t o = 0, z = 0;
    for (size_t i = 0; i < nlen; i++) {
        uint8_t b = nal[i];
        if (z >= 2 && b == 3) {
            /* 00 00 03 -> drop the 03 */
            z = 0;
            continue;
        }
        if (o >= cap)
            return -1;
        rbsp[o++] = b;
        z = (b == 0) ? z + 1 : 0;
    }
    return (int)o;
}

int tva_h264_slice_parse(const uint8_t *data, size_t len,
                         const tva_h264_sps_info_t *sps,
                         tva_h264_slice_hdr_t *out)
{
    if (!data || !sps || !out)
        return -1;

    size_t sc = start_code_len(data, len);
    size_t off = sc ? sc : 0;
    if (off + 1 > len)
        return -1;

    uint8_t nalu = data[off];
    uint32_t nal_unit_type = nalu & 0x1f;
    uint32_t nal_ref_idc = (nalu >> 5) & 3;
    if (nal_unit_type < 1 || nal_unit_type > 5)
        return -1;                  /* not a slice NAL */

    size_t payload = len - off - 1;
    uint8_t *rbsp = malloc(payload ? payload : 1);
    if (!rbsp)
        return -1;
    int rlen = strip_epb(data + off + 1, payload, rbsp, payload);
    if (rlen < 0) {
        free(rbsp);
        return -1;
    }

    struct br r = { rbsp, (size_t)rlen * 8, 0 };
    int rc = -1;

    tva_h264_slice_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.nal_unit_type = nal_unit_type;
    h.nal_ref_idc = nal_ref_idc;
    h.l0_active_minus1 = -1;
    h.l1_active_minus1 = -1;
    h.pic_order_cnt_lsb = -1;

    if (br_ue(&r, &h.first_mb_in_slice) < 0)
        goto out;
    if (br_ue(&r, &h.slice_type) < 0)
        goto out;
    if (br_ue(&r, &h.pic_parameter_set_id) < 0)
        goto out;

    uint32_t slice_mod = h.slice_type % 5;
    h.is_p = (slice_mod == 0);
    h.is_b = (slice_mod == 1);
    h.is_i = (slice_mod == 2);

    /* frame_num: log2_max_frame_num_minus4 + 4 bits */
    if (sps->log2_max_frame_num_minus4 > 12)
        goto out;
    unsigned fn_bits = sps->log2_max_frame_num_minus4 + 4;
    if (br_u(&r, fn_bits, &h.frame_num) < 0)
        goto out;

    if (!sps->frame_mbs_only_flag) {
        if (br_u(&r, 1, &h.field_pic_flag) < 0)
            goto out;
        if (h.field_pic_flag && br_u(&r, 1, &h.bottom_field_flag) < 0)
            goto out;
    }

    if (nal_unit_type == 5) {
        if (br_ue(&r, &h.idr_pic_id) < 0)
            goto out;
    }

    if (sps->pic_order_cnt_type == 0) {
        unsigned poc_bits = sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
        uint32_t lsb = 0;
        if (br_u(&r, poc_bits, &lsb) < 0)
            goto out;
        h.pic_order_cnt_lsb = (int32_t)lsb;
        if (!sps->frame_mbs_only_flag && !h.field_pic_flag) {
            int32_t delta = 0;
            if (br_se(&r, &delta) < 0)
                goto out;
        }
    } else if (sps->pic_order_cnt_type == 1 &&
               !sps->delta_pic_order_always_zero_flag) {
        int32_t d = 0;
        if (br_se(&r, &d) < 0)
            goto out;
        if (!sps->frame_mbs_only_flag && !h.field_pic_flag)
            if (br_se(&r, &d) < 0)
                goto out;
    }

    if (sps->redundant_pic_cnt_present_flag) {
        uint32_t rc = 0;
        if (br_ue(&r, &rc) < 0)
            goto out;
    }

    if (h.is_b) {
        if (br_u(&r, 1, &h.has_override) < 0)   /* direct_spatial_mv_pred_flag */
            goto out;
    }

    if (h.is_p || h.is_b) {
        if (br_u(&r, 1, &h.has_override) < 0)
            goto out;
        if (h.has_override) {
            uint32_t l0 = 0;
            if (br_ue(&r, &l0) < 0 || l0 > 31)
                goto out;
            h.l0_active_minus1 = (int32_t)l0;
            if (h.is_b) {
                uint32_t l1 = 0;
                if (br_ue(&r, &l1) < 0 || l1 > 31)
                    goto out;
                h.l1_active_minus1 = (int32_t)l1;
            }
        }
    }

    rc = 0;
    *out = h;

out:
    free(rbsp);
    return rc;
}
