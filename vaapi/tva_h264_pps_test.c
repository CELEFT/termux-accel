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

size_t tva_h264_build_sps_pps_ex(const VAPictureParameterBufferH264 *, int, int,
                                 unsigned int, VAProfile, uint8_t *, size_t);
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

/* Everything the tests read back out of a PPS.  Kept as a struct rather than
 * two out-parameters so a caller cannot silently ignore the ids. */
struct pps_info { unsigned pps_id, sps_id; int l0, l1; };

/* Parse the fields this project models.  The ids are read, not assumed: a test
 * that only trusts the variable it passed in would still pass if the encoder
 * dropped the field entirely. */
static int parse_pps_full(const uint8_t *nal, size_t len, struct pps_info *ps)
{
    if (!nal || !ps || len < 2 || (nal[0] & 0x1f) != 8) return -1;
    uint8_t rbsp[64]; size_t rn = sizeof rbsp;
    unepb(nal + 1, len - 1, rbsp, &rn);
    struct br r = { rbsp, rn, 0, 0 };

    ps->pps_id = r_ue(&r);
    ps->sps_id = r_ue(&r);
    (void)r_u(&r, 1);                 /* entropy_coding_mode */
    (void)r_u(&r, 1);                 /* bottom_field_pic_order */
    if (r_ue(&r) != 0) return -1;     /* num_slice_groups: FMO unsupported */
    ps->l0 = (int)r_ue(&r);
    ps->l1 = (int)r_ue(&r);
    return r.err ? -1 : 0;
}

/* Parse the fields this project models, returning l0 through *l0. */
static int parse_pps(const uint8_t *nal, size_t len, int *l0)
{
    struct pps_info ps;
    if (parse_pps_full(nal, len, &ps) != 0) return -1;
    *l0 = ps.l0;
    return 0;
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

/* --------------------------------------------------------- PPS fixtures --- */
/* A bit writer that belongs to the TEST, not to the driver.  Fixtures are
 * generated from the syntax field by field instead of copied as a byte string:
 * a copied string keeps passing after the field layout changes, and it also
 * hides typos that the byte-identical check would otherwise catch. */
struct fw { uint8_t *p; size_t cap, bits; int over; };

static void fw_init(struct fw *w, uint8_t *p, size_t cap)
{
    memset(p, 0, cap);
    w->p = p; w->cap = cap; w->bits = 0; w->over = 0;
}
static void fw_bit(struct fw *w, unsigned v)
{
    size_t byte = w->bits >> 3;
    if (byte >= w->cap) { w->over = 1; w->bits++; return; }
    w->p[byte] |= (uint8_t)((v & 1u) << (7 - (w->bits & 7)));
    w->bits++;
}
static void fw_bits(struct fw *w, unsigned v, int n)
{
    for (int i = n - 1; i >= 0; i--)
        fw_bit(w, (v >> i) & 1u);
}
static void fw_ue(struct fw *w, unsigned v)
{
    unsigned x = v + 1u;              /* ue(v) codeNum plus the stop bit */
    int len = 0;
    for (unsigned t = x; t; t >>= 1)
        len++;
    for (int i = 1; i < len; i++)
        fw_bit(w, 0);
    fw_bits(w, x, len);
}
static void fw_se(struct fw *w, int v)
{
    fw_ue(w, v <= 0 ? (unsigned)(-2 * v) : (unsigned)(2 * v - 1));
}

/*
 * Build one PPS NAL from scratch: NAL header + RBSP, with the emulation-
 * prevention bytes the stream itself would carry.  No start code -- the shape
 * next_nal() and parse_pps() hand around is a bare NAL, so a fixture compares
 * byte-for-byte with the stream and parses without a wrapper.
 *
 * Field order is H.264 7.3.2.2.  The caller varies the two ids and l0; every
 * other value is fixed to what this stream's PPS carries, so a fixture can be
 * compared with the stream byte for byte.
 * Returns the byte count, or 0 for an out-of-range argument or a short buffer.
 */
static size_t make_pps(uint8_t *out, size_t cap, unsigned pps_id,
                       unsigned sps_id, int l0)
{
    if (!out || pps_id > 255 || sps_id > 31 || l0 < 0 || l0 > 31)
        return 0;

    uint8_t rbsp[32];
    struct fw w;
    fw_init(&w, rbsp, sizeof rbsp);
    fw_ue(&w, pps_id);                /* pic_parameter_set_id          */
    fw_ue(&w, sps_id);                /* seq_parameter_set_id          */
    fw_bit(&w, 0);                    /* entropy_coding_mode_flag      */
    fw_bit(&w, 0);                    /* bottom_field_pic_order_present*/
    fw_ue(&w, 0);                     /* num_slice_groups_minus1       */
    fw_ue(&w, (unsigned)l0);          /* num_ref_idx_l0_default_minus1 */
    fw_ue(&w, 0);                     /* num_ref_idx_l1_default_minus1 */
    fw_bit(&w, 0);                    /* weighted_pred_flag            */
    fw_bits(&w, 0, 2);                /* weighted_bipred_idc           */
    fw_se(&w, -3);                    /* pic_init_qp_minus26           */
    fw_se(&w, 0);                     /* pic_init_qs_minus26           */
    fw_se(&w, -2);                    /* chroma_qp_index_offset        */
    fw_bit(&w, 1);                    /* deblocking_filter_control     */
    fw_bit(&w, 0);                    /* constrained_intra_pred_flag   */
    fw_bit(&w, 0);                    /* redundant_pic_cnt_present     */
    fw_bit(&w, 1);                    /* rbsp_stop_one_bit             */
    while (w.bits & 7)                /* trailing zero bits            */
        fw_bit(&w, 0);
    if (w.over) return 0;

    size_t rn = (w.bits + 7) / 8, o = 0;
    uint8_t tmp[64];
    int zeros = 0;
    tmp[o++] = (uint8_t)((3u << 5) | 8u);   /* nal_ref_idc=3, type=PPS */
    for (size_t i = 0; i < rn; i++) {
        if (zeros >= 2 && rbsp[i] <= 3) {   /* 7.4.1 emulation prevention */
            if (o >= sizeof tmp) return 0;
            tmp[o++] = 3;
            zeros = 0;
        }
        if (o >= sizeof tmp) return 0;
        tmp[o++] = rbsp[i];
        zeros = rbsp[i] == 0 ? zeros + 1 : 0;
    }
    if (o > cap) return 0;
    memcpy(out, tmp, o);
    return o;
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

    /* The stream is the ground truth for every fixture below: it is parsed
     * once here, and the ids it really carries are reported rather than
     * assumed. */
    struct pps_info stream_ps = { 0, 0, -1, -1 };
    int okp = parse_pps_full(pps, pps_n, &stream_ps) == 0;
    int l0_stream = okp ? stream_ps.l0 : -1;
    {
        char d[128];
        if (okp)
            snprintf(d, sizeof d, "len=%zu pps_id=%u sps_id=%u l0=%d",
                     pps_n, stream_ps.pps_id, stream_ps.sps_id, stream_ps.l0);
        else
            snprintf(d, sizeof d, "len=%zu parse failed", pps_n);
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

    /* ------------------------------------------------------- PPS ids ---- *
     * Every fixture is generated and then PARSED BACK before it is asserted
     * on.  The argument handed to make_pps is not evidence: a builder that
     * ignored pps_id and always wrote 0 would satisfy an assertion made
     * against its own argument.  The read-back value is the test. */
    {
        static const struct { const char *name; unsigned id; } k_ids[] = {
            { "PPS-ID-0",   0   },
            { "PPS-ID-1",   1   },
            { "PPS-ID-255", 255 },
        };
        for (size_t i = 0; i < sizeof k_ids / sizeof *k_ids; i++) {
            struct pps_info ps = { 0, 0, -1, -1 };
            uint8_t fx[64]; char d[128];
            size_t fn = make_pps(fx, sizeof fx, k_ids[i].id, 0, l0_stream);
            int parsed = fn && parse_pps_full(fx, fn, &ps) == 0;
            snprintf(d, sizeof d, "%s pps_id=%u (asked %u), %zu bytes",
                     parsed ? "reparsed" : "PARSE FAILED",
                     parsed ? ps.pps_id : 0u, k_ids[i].id, fn);
            check(k_ids[i].name, parsed && ps.pps_id == k_ids[i].id, d);
        }
    }

    {
        /* Both ids at once, across the range, with l0 varied as well so a
         * bit-position error cannot hide behind one fixed field length. */
        static const unsigned combos[][2] = {
            { 0, 0 },   { 1, 0 },   { 0, 1 },   { 3, 5 },   { 7, 3 },
            { 16, 15 }, { 42, 31 }, { 127, 1 }, { 128, 16 }, { 255, 31 },
        };
        int bad = 0, tot = 0;
        unsigned bad_pps = 0, bad_sps = 0;
        for (size_t i = 0; i < sizeof combos / sizeof *combos; i++) {
            struct pps_info ps = { 0, 0, -1, -1 };
            uint8_t fx[64];
            int l0 = (int)((i * 5u + 2u) % 32u);
            size_t fn = make_pps(fx, sizeof fx, combos[i][0], combos[i][1], l0);
            tot++;
            if (!fn || parse_pps_full(fx, fn, &ps) != 0 ||
                ps.pps_id != combos[i][0] || ps.sps_id != combos[i][1]) {
                if (!bad) { bad_pps = combos[i][0]; bad_sps = combos[i][1]; }
                bad++;
            }
        }
        {
            char d[160];
            if (bad)
                snprintf(d, sizeof d,
                         "%d/%d combos wrong, first asked pps=%u sps=%u",
                         bad, tot, bad_pps, bad_sps);
            else
                snprintf(d, sizeof d,
                         "%d/%d combos reparse to the requested ids", tot, tot);
            check("PPS-ID-ROUNDTRIP", bad == 0 && tot > 0, d);
        }
    }

    {
        /* The fixture writer against the stream: fed the ids and l0 read out
         * of the stream's own PPS, it must reproduce that PPS byte for byte.
         * If it does not, the fixtures encode something the stream does not,
         * and every id test above is built on the wrong syntax. */
        struct pps_info ps = { 0, 0, -1, -1 };
        uint8_t fx[64]; char d[192];
        size_t fn = okp ? make_pps(fx, sizeof fx, stream_ps.pps_id,
                                   stream_ps.sps_id, stream_ps.l0) : 0;
        int parsed = fn && parse_pps_full(fx, fn, &ps) == 0;
        int same = parsed && fn == pps_n && !memcmp(fx, pps, fn);
        if (!parsed) {
            snprintf(d, sizeof d, "fixture did not parse (built %zu bytes)", fn);
        } else if (same) {
            snprintf(d, sizeof d, "reproduces the stream PPS (%zu bytes)", fn);
        } else {
            size_t k = 0;
            while (k < fn && k < pps_n && fx[k] == pps[k]) k++;
            snprintf(d, sizeof d,
                     "len fixture=%zu stream=%zu, first diff @%zu "
                     "got=%02x want=%02x",
                     fn, pps_n, k, k < fn ? fx[k] : 0, k < pps_n ? pps[k] : 0);
        }
        check("PPS-FIXTURE-BYTES", same, d);
    }

    {
        /* Encoding sanity: different ids must not produce the same bytes.
         * Equal bytes would mean the id went to the wrong place - or nowhere -
         * and the id tests above would assert nothing. */
        static const unsigned pairs[][4] = {
            /* pps_a, sps_a, pps_b, sps_b */
            { 0, 0, 1, 0 },   { 0, 0, 0, 1 }, { 254, 0, 255, 0 },
            { 7, 3, 7, 4 },   { 255, 31, 0, 0 },
        };
        size_t npairs = sizeof pairs / sizeof *pairs;
        int built = 0, differ = 0;
        for (size_t i = 0; i < npairs; i++) {
            uint8_t a[64], b[64];
            int l0 = (int)((i * 5u + 1u) % 32u);
            size_t na = make_pps(a, sizeof a, pairs[i][0], pairs[i][1], l0);
            size_t nb = make_pps(b, sizeof b, pairs[i][2], pairs[i][3], l0);
            if (!na || !nb) continue;
            built++;
            if (na != nb || memcmp(a, b, na) != 0) differ++;
        }
        {
            char d[128];
            snprintf(d, sizeof d, "%d/%zu id pairs encode to different bytes",
                     differ, npairs);
            check("FIXTURE-IDS-DISTINCT",
                  built == (int)npairs && differ == built, d);
        }
    }

    {
        /* The fixture builder refuses what the syntax cannot express, so a
         * typo in a test cannot quietly wrap around into a legal id. */
        uint8_t fx[64];
        int ok = make_pps(fx, sizeof fx, 256, 0, 0) == 0 &&
                 make_pps(fx, sizeof fx, 0, 32, 0) == 0 &&
                 make_pps(fx, sizeof fx, 0, 0, 32) == 0 &&
                 make_pps(fx, sizeof fx, 0, 0, -1) == 0 &&
                 make_pps(fx, 2, 0, 0, 0) == 0 &&
                 make_pps(NULL, sizeof fx, 0, 0, 0) == 0;
        check("FIXTURE-REFUSES-BAD", ok, "");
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

    /* pps_id variants: non-zero pic_parameter_set_id must land in the PPS and
     * the PPS must still reference sps_id 0 (the SPS this builder emits). */
    {
        unsigned ids[] = { 1, 7, 255 };
        for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
            base(&p);
            uint8_t ob[512], g[64];
            memset(ob, 0, sizeof ob);
            size_t n = tva_h264_build_sps_pps_ex(&p, 2, 1, ids[i],
                        VAProfileH264High, ob, sizeof ob);
            size_t gn = n ? builder_pps(ob, n, g, sizeof g) : 0;
            struct pps_info pi = { 999, 999, -1, -1 };
            int ok = gn && parse_pps_full(g, gn, &pi) == 0 &&
                     pi.pps_id == ids[i] && pi.sps_id == 0 &&
                     pi.l0 == 2 && pi.l1 == 1;
            char d[96];
            snprintf(d, sizeof d, "pps_id=%u sps_id=%u l0=%d l1=%d",
                     pi.pps_id, pi.sps_id, pi.l0, pi.l1);
            check("PPS-ID-EX-ROUNDTRIP", ok, d);
        }
        /* Out-of-range pps_id (256 > 255) refuses atomically. */
        uint8_t guard[128];
        memset(guard, 0x5A, sizeof guard);
        size_t r = tva_h264_build_sps_pps_ex(&p, 2, 0, 256,
                    VAProfileH264High, guard, sizeof guard);
        int clean = (r == 0);
        for (size_t k = 0; k < sizeof guard; k++)
            if (guard[k] != 0x5A) clean = 0;
        check("PPS-ID-256-REFUSED-ATOMIC", clean, r ? "not refused" : "clean");
    }

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    return fails ? 1 : 0;
}
