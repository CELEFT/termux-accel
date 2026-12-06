/* Exact-byte PPS tests.
 *
 * The expected parameter set is EXTRACTED FROM THE STREAM at run time.  It is
 * deliberately not written into this file: a hard-coded expectation would
 * still pass if the builder and the constant drifted together.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <va/va.h>

size_t tva_h264_build_sps_pps(const VAPictureParameterBufferH264 *, int, int,
                              VAProfile, uint8_t *, size_t);

static const char *k_paths[] = { "testdata/h264_baseline.h264",
                                 "../testdata/h264_baseline.h264" };

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-22s %s%s%s\n", name, ok ? "PASS" : "FAIL",
           (detail && *detail) ? "  " : "", detail ? detail : "");
    if (!ok) fails++;
}

/* Bounds-safe Annex-B walker.  Every read is guarded by a remaining-length
 * check; the previous version could read one past the end at a NAL boundary. */
static int next_nal(const uint8_t *b, size_t n, size_t *pos,
                    const uint8_t **nal, size_t *len)
{
    size_t i = *pos;
    while (i + 3 <= n) {
        size_t sc = 0;
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) sc = 3;
        else if (i + 4 <= n && b[i] == 0 && b[i + 1] == 0 &&
                 b[i + 2] == 0 && b[i + 3] == 1) sc = 4;
        if (!sc) { i++; continue; }

        size_t h = i + sc;
        if (h >= n) return 0;
        size_t e = h + 1;
        while (e + 3 <= n) {
            if (b[e] == 0 && b[e + 1] == 0 &&
                (b[e + 2] == 1 || (e + 4 <= n && b[e + 2] == 0 && b[e + 3] == 1)))
                break;
            e++;
        }
        if (e + 3 > n) e = n;

        *nal = b + h;
        *len = e - h;
        *pos = e;
        return *len > 0;
    }
    return 0;
}

/* Minimal ue(v)/u(1..n) reader over an RBSP (EPB already removed). */
struct br { const uint8_t *p; size_t n, i; int err; };
static unsigned r_u(struct br *r, int bits)
{
    unsigned v = 0;
    while (bits--) {
        if (r->i / 8 >= r->n) { r->err = 1; return 0; }
        v = (v << 1) | ((r->p[r->i / 8] >> (7 - (r->i % 8))) & 1);
        r->i++;
    }
    return v;
}
static unsigned r_ue(struct br *r)
{
    int z = 0;
    while (!r->err) {
        unsigned b = r_u(r, 1);
        if (r->err) return 0;
        if (b) break;
        if (++z > 31) { r->err = 1; return 0; }
    }
    return (1u << z) - 1 + r_u(r, z);
}

static void unepb(const uint8_t *in, size_t n, uint8_t *out, size_t *on)
{
    size_t o = 0; int zeros = 0;
    for (size_t i = 0; i < n && o < *on; i++) {
        if (zeros >= 2 && in[i] == 3) { zeros = 0; continue; }
        out[o++] = in[i];
        zeros = (in[i] == 0) ? zeros + 1 : 0;
    }
    *on = o;
}

/* Parse the fields this project models, returning l0 through *l0. */
static int parse_pps(const uint8_t *nal, size_t len, int *l0)
{
    if (len < 2 || (nal[0] & 0x1f) != 8) return -1;
    uint8_t rbsp[64]; size_t rn = sizeof rbsp;
    unepb(nal + 1, len - 1, rbsp, &rn);
    struct br r = { rbsp, rn, 0, 0 };

    (void)r_ue(&r);                   /* pps_id */
    (void)r_ue(&r);                   /* sps_id */
    (void)r_u(&r, 1);                 /* entropy_coding_mode */
    (void)r_u(&r, 1);                 /* bottom_field_pic_order */
    if (r_ue(&r) != 0) return -1;     /* num_slice_groups: FMO unsupported */
    *l0 = (int)r_ue(&r);
    return r.err ? -1 : 0;
}

static void base(VAPictureParameterBufferH264 *p)
{
    memset(p, 0, sizeof(*p));
    p->seq_fields.bits.chroma_format_idc = 1;
    p->seq_fields.bits.frame_mbs_only_flag = 1;
    p->seq_fields.bits.direct_8x8_inference_flag = 1;
    p->seq_fields.bits.pic_order_cnt_type = 2;
    p->pic_fields.bits.deblocking_filter_control_present_flag = 1;
    p->num_ref_frames = 3;
    p->picture_width_in_mbs_minus1 = 79;
    p->picture_height_in_mbs_minus1 = 44;
    p->pic_init_qp_minus26 = -3;
    p->pic_init_qs_minus26 = 0;
    p->chroma_qp_index_offset = -2;
}

/* Pull the PPS NAL (header included) out of the builder output. */
static size_t builder_pps(const uint8_t *b, size_t n, uint8_t *out, size_t cap)
{
    size_t pos = 0; const uint8_t *nal = NULL; size_t len = 0;
    while (next_nal(b, n, &pos, &nal, &len))
        if ((nal[0] & 0x1f) == 8) {
            if (len > cap) return 0;
            memcpy(out, nal, len);
            return len;
        }
    return 0;
}

int main(void)
{
    FILE *f = NULL;
    for (size_t k = 0; k < sizeof k_paths / sizeof *k_paths && !f; k++)
        f = fopen(k_paths[k], "rb");
    if (!f) { printf("  cannot open the stream\n  RESULT: FAIL\n"); return 1; }

    static uint8_t buf[4 << 20];
    size_t fn = fread(buf, 1, sizeof buf, f); fclose(f);

    const uint8_t *sps = NULL, *pps = NULL; size_t sps_n = 0, pps_n = 0, pos = 0;
    const uint8_t *nal = NULL; size_t len = 0;
    while (next_nal(buf, fn, &pos, &nal, &len)) {
        if ((nal[0] & 0x1f) == 7 && !sps) { sps = nal; sps_n = len; }
        if ((nal[0] & 0x1f) == 8 && !pps) { pps = nal; pps_n = len; }
        if (sps && pps) break;
    }
    (void)sps_n;
    check("STREAM-HAS-SPS-PPS", sps && pps, sps && pps ? "" : "missing in stream");
    if (!sps || !pps) { printf("\n  RESULT: FAIL\n"); return 1; }

    int l0_stream = -1;
    int okp = parse_pps(pps, pps_n, &l0_stream) == 0;
    {
        char d[96];
        snprintf(d, sizeof d, "len=%zu l0=%d", pps_n, okp ? l0_stream : -1);
        check("STREAM-PPS-PARSES", okp, d);
    }

    VAPictureParameterBufferH264 p; base(&p);
    uint8_t out[512], got[64];
    size_t n = tva_h264_build_sps_pps(&p, l0_stream, 0,
                                      VAProfileH264ConstrainedBaseline,
                                      out, sizeof out);
    size_t gn = n ? builder_pps(out, n, got, sizeof got) : 0;

    {
        int same = gn == pps_n && gn && !memcmp(got, pps, gn);
        char d[192];
        if (same) {
            snprintf(d, sizeof d, "byte-identical to stream (%zu bytes)", gn);
        } else {
            size_t k = 0;
            while (k < gn && k < pps_n && got[k] == pps[k]) k++;
            snprintf(d, sizeof d,
                     "len got=%zu stream=%zu, first diff @%zu got=%02x want=%02x",
                     gn, pps_n, k, k < gn ? got[k] : 0, k < pps_n ? pps[k] : 0);
        }
        check("PPS-BYTE-IDENTICAL", same, d);
    }

    /* L0 single-variable: the field must read back as 0 and nothing else may
     * be asserted away - the parse is what decides. */
    base(&p);
    n = tva_h264_build_sps_pps(&p, 0, 0, VAProfileH264ConstrainedBaseline,
                               out, sizeof out);
    gn = n ? builder_pps(out, n, got, sizeof got) : 0;
    {
        int l0 = -1;
        int ok = gn && parse_pps(got, gn, &l0) == 0 && l0 == 0;
        char d[64]; snprintf(d, sizeof d, "l0 reads back %d", l0);
        check("PPS-L0-0-FIELD", ok, d);
    }

    base(&p);
    n = tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline,
                               out, sizeof out);
    gn = n ? builder_pps(out, n, got, sizeof got) : 0;
    {
        int l0 = -1;
        int ok = gn && parse_pps(got, gn, &l0) == 0 && l0 == 2;
        char d[64]; snprintf(d, sizeof d, "l0 reads back %d", l0);
        check("PPS-L0-2-FIELD", ok, d);
    }

    base(&p);
    check("INVALID-L0-NEG", tva_h264_build_sps_pps(&p, -1, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    check("INVALID-L0-HIGH", tva_h264_build_sps_pps(&p, 32, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    check("INVALID-L1-NEG", tva_h264_build_sps_pps(&p, 2, -1, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    check("INVALID-L1-HIGH", tva_h264_build_sps_pps(&p, 2, 32, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");

    base(&p); p.pic_init_qp_minus26 = 26;
    check("INVALID-QP", tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    base(&p); p.chroma_qp_index_offset = 13;
    check("INVALID-CHROMA", tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    base(&p); p.pic_fields.bits.weighted_bipred_idc = 3;
    check("INVALID-BIPRED", tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    base(&p);
    check("BUFFER-TOO-SMALL", tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, 8) == 0, "");

    /* Entry contract and failure atomicity: a rejected build must not leave a
     * partial SPS/PPS behind for a caller that trusts the length. */
    check("NULL-PIC", tva_h264_build_sps_pps(NULL, 2, 0,
          VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    check("NULL-OUT", tva_h264_build_sps_pps(&p, 2, 0,
          VAProfileH264ConstrainedBaseline, NULL, 64) == 0, "");
    check("CAP-ZERO", tva_h264_build_sps_pps(&p, 2, 0,
          VAProfileH264ConstrainedBaseline, out, 0) == 0, "");

    {
        /* Sentinel fill, then a build that must fail (invalid L0). */
        uint8_t guard[128];
        memset(guard, 0xA5, sizeof guard);
        base(&p);
        size_t r = tva_h264_build_sps_pps(&p, 32, 0,
                       VAProfileH264ConstrainedBaseline, guard, sizeof guard);
        int clean = (r == 0);
        for (size_t k = 0; k < sizeof guard; k++)
            if (guard[k] != 0xA5) clean = 0;
        check("FAIL-ATOMIC-SENTINEL", clean,
              r == 0 ? "buffer untouched" : "returned non-zero");
    }

    {
        /* Exact capacity must succeed; one byte less must fail and stay clean. */
        base(&p);
        uint8_t probe[512];
        size_t need = tva_h264_build_sps_pps(&p, 2, 0,
                          VAProfileH264ConstrainedBaseline, probe, sizeof probe);
        int exact_ok = need > 0 &&
            tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline,
                                   probe, need) == need;
        char d[64]; snprintf(d, sizeof d, "needed=%zu", need);
        check("CAP-EXACT", exact_ok, d);

        uint8_t guard[512];
        memset(guard, 0xA5, sizeof guard);
        size_t r = need > 0 ? tva_h264_build_sps_pps(&p, 2, 0,
                       VAProfileH264ConstrainedBaseline, guard, need - 1) : 1;
        int clean = (r == 0);
        for (size_t k = 0; k < need; k++)
            if (guard[k] != 0xA5) clean = 0;
        check("CAP-ONE-SHORT", clean, "refused, buffer untouched");
    }

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    return fails ? 1 : 0;
}
