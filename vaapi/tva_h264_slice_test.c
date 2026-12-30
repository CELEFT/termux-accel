/*
 * tva_h264_slice_test.c - unit tests for the H.264 slice header parser
 *
 * SPDX-License-Identifier: MIT
 *
 * Two sources of truth:
 *   - round-trip: a bit writer emits a slice RBSP, the parser reads it back;
 *   - a real stream: testdata/h264_baseline.h264's first slice NAL is parsed
 *     with the stream's SPS parameters.
 */
#include "tva_h264_slice.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

#define CHECK(cond, name) do { \
    if (cond) printf("  %-44s PASS\n", name); \
    else { printf("  %-44s FAIL (line %d)\n", name, __LINE__); fails++; } \
} while (0)

/* ------------------------------------------------------------- bit writer */
struct bw { uint8_t b[256]; size_t nbits; };

static void bw_u(struct bw *w, unsigned n, uint32_t v)
{
    for (unsigned i = 0; i < n; i++) {
        unsigned bit = (v >> (n - 1 - i)) & 1;
        if (w->nbits >= sizeof(w->b) * 8)
            return;
        if (bit)
            w->b[w->nbits >> 3] |= (uint8_t)(1u << (7 - (w->nbits & 7)));
        w->nbits++;
    }
}

static void bw_ue(struct bw *w, uint32_t v)
{
    unsigned x = v + 1;
    unsigned k = 0;
    while (x >> (k + 1))
        k++;
    for (unsigned i = 0; i < k; i++)
        bw_u(w, 1, 0);
    bw_u(w, k + 1, x);
}

static size_t bw_bytes(struct bw *w)
{
    return (w->nbits + 7) / 8;
}

/* Frame a RBSP as an Annex-B NAL with the given header byte. */
static int make_nal(uint8_t *out, size_t *len, uint8_t hdr,
                    const struct bw *w)
{
    size_t n = bw_bytes((struct bw *)w);
    if (n + 5 > 512)
        return -1;
    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 1;
    out[4] = hdr;
    memcpy(out + 5, w->b, n);
    *len = 5 + n;
    return 0;
}

static const tva_h264_sps_info_t poc0_sps = {
    .log2_max_frame_num_minus4 = 0,      /* frame_num: 4 bits */
    .pic_order_cnt_type = 0,
    .log2_max_pic_order_cnt_lsb_minus4 = 0,   /* pic_order_cnt_lsb: 4 bits */
    .frame_mbs_only_flag = 1,
    .delta_pic_order_always_zero_flag = 0,
    .redundant_pic_cnt_present_flag = 0,
};

static void build_p_slice(struct bw *w, int override, uint32_t l0)
{
    bw_ue(w, 0);                    /* first_mb_in_slice */
    bw_ue(w, 0);                    /* slice_type = P */
    bw_ue(w, 0);                    /* pic_parameter_set_id */
    bw_u(w, 4, 0);                  /* frame_num */
    bw_u(w, 4, 0);                  /* pic_order_cnt_lsb (poc_type 0) */
    bw_u(w, 1, override);           /* num_ref_idx_active_override_flag */
    if (override)
        bw_ue(w, l0);               /* num_ref_idx_l0_active_minus1 */
}

static void build_b_slice(struct bw *w, int override, uint32_t l0, uint32_t l1)
{
    bw_ue(w, 0);                    /* first_mb_in_slice */
    bw_ue(w, 1);                    /* slice_type = B */
    bw_ue(w, 0);                    /* pic_parameter_set_id */
    bw_u(w, 4, 0);                  /* frame_num */
    bw_u(w, 4, 0);                  /* pic_order_cnt_lsb */
    bw_u(w, 1, 0);                  /* direct_spatial_mv_pred_flag */
    bw_u(w, 1, override);           /* num_ref_idx_active_override_flag */
    if (override) {
        bw_ue(w, l0);               /* num_ref_idx_l0_active_minus1 */
        bw_ue(w, l1);               /* num_ref_idx_l1_active_minus1 */
    }
}

static void build_idr_slice(struct bw *w)
{
    bw_ue(w, 0);                    /* first_mb_in_slice */
    bw_ue(w, 7);                    /* slice_type = I (all slices) */
    bw_ue(w, 0);                    /* pic_parameter_set_id */
    bw_u(w, 4, 0);                  /* frame_num */
    bw_ue(w, 0);                    /* idr_pic_id */
    bw_u(w, 4, 0);                  /* pic_order_cnt_lsb (poc_type 0) */
}

static void test_roundtrip(void)
{
    printf("round-trip\n");
    uint8_t nal[512];
    size_t n;
    tva_h264_slice_hdr_t h;

    struct bw w;
    memset(&w, 0, sizeof(w));
    build_p_slice(&w, 1, 2);
    CHECK(make_nal(nal, &n, 0x21, &w) == 0, "build P slice nal");
    CHECK(tva_h264_slice_parse(nal, n, &poc0_sps, &h) == 0, "parse P override");
    CHECK(h.nal_unit_type == 1 && h.nal_ref_idc == 1, "nal header");
    CHECK(h.is_p && !h.is_b && !h.is_i, "slice_type P");
    CHECK(h.has_override == 1 && h.l0_active_minus1 == 2,
          "override l0 read back");
    CHECK(h.l1_active_minus1 == -1, "P slice has no l1");
    CHECK(h.pic_parameter_set_id == 0, "pps id");

    memset(&w, 0, sizeof(w));
    build_p_slice(&w, 0, 0);
    CHECK(make_nal(nal, &n, 0x21, &w) == 0, "build P no-override");
    CHECK(tva_h264_slice_parse(nal, n, &poc0_sps, &h) == 0, "parse P no-override");
    CHECK(h.has_override == 0 && h.l0_active_minus1 == -1,
          "no override -> l0 unknown (NOT fabricated)");

    memset(&w, 0, sizeof(w));
    build_b_slice(&w, 1, 1, 2);
    CHECK(make_nal(nal, &n, 0x21, &w) == 0, "build B slice");
    CHECK(tva_h264_slice_parse(nal, n, &poc0_sps, &h) == 0, "parse B override");
    CHECK(h.is_b && h.has_override == 1 &&
          h.l0_active_minus1 == 1 && h.l1_active_minus1 == 2,
          "B override l0/l1 read back");

    /* Non-zero pic_parameter_set_id + override with l0=0: the exact case the
     * driver handles from slice_override without needing a PPS file. */
    memset(&w, 0, sizeof(w));
    bw_ue(&w, 0);                   /* first_mb_in_slice */
    bw_ue(&w, 0);                   /* slice_type = P */
    bw_ue(&w, 5);                   /* pic_parameter_set_id = 5 */
    bw_u(&w, 4, 0);                 /* frame_num */
    bw_u(&w, 4, 0);                 /* pic_order_cnt_lsb */
    bw_u(&w, 1, 1);                 /* num_ref_idx_active_override_flag = 1 */
    bw_ue(&w, 0);                   /* num_ref_idx_l0_active_minus1 = 0 */
    CHECK(make_nal(nal, &n, 0x21, &w) == 0, "build P pps_id=5 override l0=0");
    CHECK(tva_h264_slice_parse(nal, n, &poc0_sps, &h) == 0,
          "parse pps_id=5 override");
    CHECK(h.pic_parameter_set_id == 5 && h.has_override == 1 &&
          h.l0_active_minus1 == 0,
          "pps_id=5 and override l0=0 exact (not ambiguous)");

    memset(&w, 0, sizeof(w));
    build_idr_slice(&w);
    CHECK(make_nal(nal, &n, 0x65, &w) == 0, "build IDR nal (hdr 0x65)");
    CHECK(tva_h264_slice_parse(nal, n, &poc0_sps, &h) == 0, "parse IDR");
    CHECK(h.nal_unit_type == 5 && h.is_i && h.idr_pic_id == 0,
          "IDR type/pic id");
    CHECK(h.pic_order_cnt_lsb == 0, "poc lsb parsed");
}

static void test_errors(void)
{
    printf("errors\n");
    tva_h264_slice_hdr_t h;
    uint8_t nal[512];
    size_t n;
    struct bw w;

    CHECK(tva_h264_slice_parse(NULL, 0, &poc0_sps, &h) == -1, "NULL rejected");
    CHECK(tva_h264_slice_parse((const uint8_t *)"", 0, &poc0_sps, &h) == -1,
          "empty rejected");

    memset(&w, 0, sizeof(w));
    bw_ue(&w, 0);
    make_nal(nal, &n, 0x06, &w);    /* SEI, not a slice */
    CHECK(tva_h264_slice_parse(nal, n, &poc0_sps, &h) == -1,
          "non-slice NAL rejected");

    memset(&w, 0, sizeof(w));
    build_p_slice(&w, 1, 2);
    make_nal(nal, &n, 0x21, &w);
    /* Only start code + NAL header, no slice payload: header parse fails. */
    CHECK(tva_h264_slice_parse(nal, 5, &poc0_sps, &h) == -1,
          "truncated nal rejected");

    /* Over-large l0 (33) is out of range for the PPS/SPS field. */
    memset(&w, 0, sizeof(w));
    build_p_slice(&w, 1, 33);
    make_nal(nal, &n, 0x21, &w);
    CHECK(tva_h264_slice_parse(nal, n, &poc0_sps, &h) == -1,
          "l0 > 31 rejected");
}

/* Scan Annex-B stream for the first slice NAL (type 1..5) and parse it. */
static int first_slice(const uint8_t *d, size_t n, const uint8_t **out,
                       size_t *out_len)
{
    size_t i = 0;
    while (i + 3 < n) {
        size_t sc = 0;
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)
            sc = 3;
        else if (i + 4 <= n && d[i] == 0 && d[i + 1] == 0 &&
                 d[i + 2] == 0 && d[i + 3] == 1)
            sc = 4;
        if (!sc) { i++; continue; }
        size_t ho = i + sc;
        if (ho < n) {
            uint32_t t = d[ho] & 0x1f;
            if (t >= 1 && t <= 5) {
                size_t j = ho + 1;
                while (j + 3 < n &&
                       !(d[j] == 0 && d[j + 1] == 0 &&
                         (d[j + 2] == 1 ||
                          (d[j + 2] == 0 && d[j + 3] == 1))))
                    j++;
                *out = d + i;
                *out_len = j - i;
                return 0;
            }
        }
        i = ho;
    }
    return -1;
}

static void test_real_stream(void)
{
    printf("real stream\n");
    FILE *f = NULL;
    const char *paths[] = { "testdata/h264_baseline.h264",
                            "../testdata/h264_baseline.h264" };
    for (size_t p = 0; p < sizeof(paths) / sizeof(paths[0]); p++) {
        f = fopen(paths[p], "rb");
        if (f)
            break;
    }
    if (!f) {
        CHECK(0, "open testdata/h264_baseline.h264");
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)sz);
    CHECK(buf != NULL && fread(buf, 1, (size_t)sz, f) == (size_t)sz,
          "read stream");
    fclose(f);
    if (!buf)
        return;

    /* The baseline stream is poc_type 2 (no POC fields) per the project's
     * own measured SPS. */
    tva_h264_sps_info_t sps = {
        .log2_max_frame_num_minus4 = 0,
        .pic_order_cnt_type = 2,
        .log2_max_pic_order_cnt_lsb_minus4 = 0,
        .frame_mbs_only_flag = 1,
        .delta_pic_order_always_zero_flag = 0,
        .redundant_pic_cnt_present_flag = 0,
    };

    const uint8_t *slice = NULL;
    size_t slen = 0;
    CHECK(first_slice(buf, (size_t)sz, &slice, &slen) == 0 && slice,
          "find first slice NAL");
    tva_h264_slice_hdr_t h;
    CHECK(slice && tva_h264_slice_parse(slice, slen, &sps, &h) == 0,
          "parse real first slice");
    if (slice) {
        CHECK(h.nal_unit_type == 5, "first slice is IDR");
        CHECK(h.is_i, "first slice is I");
        CHECK(h.pic_parameter_set_id == 0, "pps id is 0");
    }
    free(buf);
}

int main(void)
{
    test_roundtrip();
    test_errors();
    test_real_stream();

    if (fails) {
        printf("\nRESULT: FAIL (%d)\n", fails);
        return 1;
    }
    printf("\nRESULT: PASS\n");
    return 0;
}
