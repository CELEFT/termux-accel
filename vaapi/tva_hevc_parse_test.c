/* Exact-byte tests for the HEVC parameter set parser.
 *
 * What is being tested is a round trip through the ground truth: the test
 * reads a real x265 stream, lets tva_hevc_parse_ps() read its VPS, SPS and
 * PPS, and then rebuilds the parameter sets from what the parser returned and
 * compares them - independently walked out of the same file - byte for byte.
 * A parser that dropped or mis-mapped a field would produce different bytes;
 * the comparison is over every NAL unit, including the two-byte header and
 * the emulation prevention bytes.
 *
 * The streams checked are the three in testdata/ (2560x1440 Main, 3840x2160
 * Main, 1280x720 Main with the parameter sets repeated three times).  Extra
 * files named on the command line are checked the same way; a locally
 * generated x265 Main 10 stream is what exercises the 10-bit path, since no
 * Main 10 sample is committed.
 *
 * Beyond the real streams:
 *
 *   - the failure contract: every way the parser can refuse names its reason
 *     (the reason is checked against the module's own list, so a typo or a
 *     missing *why cannot pass), the output is untouched on refusal, and NULL
 *     arguments are refused;
 *   - a mutation sweep: every single-bit flip in every parameter set NAL is
 *     fed back in.  Whenever the parser accepts a mutation, the parameter
 *     sets it rebuilt from the result must equal the mutated input byte for
 *     byte.  That is the module's contract exercised on 600-odd inputs that
 *     were never hand-written;
 *   - round trips through the synthesiser: triples built for cases the real
 *     streams do not cover (Main 10, no VUI, every optional VUI element, the
 *     deblocking block, non-zero ids, a proprietary profile space) must be
 *     accepted and parsed back to the same inputs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <va/va.h>

#include "tva_hevc_parse.h"
#include "tva_hevc_ps.h"

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-38s %s%s%s\n", name, ok ? "PASS" : "FAIL",
           (detail && *detail) ? "  " : "", detail ? detail : "");
    if (!ok)
        fails++;
}

/* --------------------------------------------------- independent NAL walk */
/*
 * Annex-B walker, written here and not shared with the module: the stream's
 * parameter sets are located twice, once by tva_hevc_parse_ps() and once by
 * this, so that a bug in the module's scanning cannot hide behind itself.
 * Trailing zero bytes are Annex-B padding and are stripped; a parameter set
 * always ends with its rbsp stop bit, which is never zero.
 */
static int next_nal(const uint8_t *b, size_t n, size_t *pos,
                    const uint8_t **nal, size_t *len)
{
    size_t i = *pos;

    while (i + 3 <= n) {
        size_t sc = 0, h, e;

        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
            sc = 3;
        else if (i + 4 <= n && b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 0 &&
                 b[i + 3] == 1)
            sc = 4;
        if (!sc) {
            i++;
            continue;
        }
        h = i + sc;
        if (h + 2 > n)
            return 0;
        e = h;
        while (e + 3 <= n) {
            if (b[e] == 0 && b[e + 1] == 0 &&
                (b[e + 2] == 1 ||
                 (e + 4 <= n && b[e + 2] == 0 && b[e + 3] == 1)))
                break;
            e++;
        }
        if (e + 3 > n)
            e = n;
        while (e > h + 2 && b[e - 1] == 0)
            e--;
        *nal = b + h;
        *len = e - h;
        *pos = e;
        return *len >= 2;
    }
    return 0;
}

static int find_nal(const uint8_t *b, size_t n, unsigned type,
                    const uint8_t **nal, size_t *len)
{
    size_t pos = 0;

    while (next_nal(b, n, &pos, nal, len))
        if (((*nal)[0] >> 1 & 0x3fu) == type)
            return 1;
    return 0;
}

static size_t first_diff(const uint8_t *a, const uint8_t *b, size_t na,
                         size_t nb)
{
    size_t n = na < nb ? na : nb;

    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return i;
    return n;
}

static void diff_detail(char *d, size_t cap, const uint8_t *built, size_t nb,
                        const uint8_t *stream, size_t ns)
{
    size_t at = first_diff(built, stream, nb, ns);

    if (nb == ns && at == nb)
        snprintf(d, cap, "%zu bytes identical", nb);
    else
        snprintf(d, cap, "built %zu, stream %zu, first diff at %zu "
                 "(built %02x, stream %02x)", nb, ns, at,
                 at < nb ? built[at] : 0, at < ns ? stream[at] : 0);
}

/* ------------------------------------------------------- stream plumbing */
static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    size_t got;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len = got;
    return buf;
}

/* ---------------------------------------------- the reasons the module has */
/* Every string tva_hevc_parse_ps() can put in *why.  A refusal whose reason
 * is not in this list is a failure: the caller logs these, so a typo or a
 * path that forgets to set one is a real defect. */
static const char *const k_reasons[] = {
    "hevc_ps_bad_arg", "hevc_ps_empty",
    "hevc_ps_file_open", "hevc_ps_file_read",
    "hevc_ps_missing_vps", "hevc_ps_missing_sps", "hevc_ps_missing_pps",
    "hevc_ps_conflicting_vps", "hevc_ps_conflicting_sps",
    "hevc_ps_conflicting_pps",
    "hevc_ps_nal_header", "hevc_ps_epb", "hevc_ps_too_large",
    "hevc_ps_syntax", "hevc_ps_trailing_bits",
    "hevc_ps_sub_layers", "hevc_ps_vps_layers", "hevc_ps_vps_base_layer",
    "hevc_ps_nesting", "hevc_ps_ordering_flag", "hevc_ps_vps_timing",
    "hevc_ps_ptl_rext", "hevc_ps_ptl_constraints", "hevc_ps_ptl_mismatch",
    "hevc_ps_profile", "hevc_ps_level", "hevc_ps_ptl_compat",
    "hevc_ps_sps_vps_id", "hevc_ps_pps_sps_id",
    "hevc_ps_chroma", "hevc_ps_conformance_window", "hevc_ps_bit_depth",
    "hevc_ps_scaling_list", "hevc_ps_pcm", "hevc_ps_sps_rps",
    "hevc_ps_long_term", "hevc_ps_extension",
    "hevc_ps_vui_hrd", "hevc_ps_vui_range",
    "hevc_ps_pps_tiles", "hevc_ps_pps_scaling_list",
    "hevc_ps_pps_deblocking_form",
    "hevc_ps_not_buildable", "hevc_ps_rebuild_mismatch",
};

static int reason_known(const char *w)
{
    for (size_t i = 0; i < sizeof k_reasons / sizeof *k_reasons; i++)
        if (strcmp(w, k_reasons[i]) == 0)
            return 1;
    return 0;
}

/* ------------------------------------------- canonical buffer of a source */
/*
 * The three NAL units of a parse result, framed the way tva_hevc_build_ps()
 * frames them: a four-byte start code before each.
 */
static size_t canonical(const tva_hevc_ps_source *s, uint8_t *out, size_t cap,
                        size_t off[3])
{
    size_t pos = 0;

    for (unsigned k = 0; k < 3; k++) {
        if (pos + 4 + s->nal_len[k] > cap)
            return 0;
        out[pos++] = 0; out[pos++] = 0; out[pos++] = 0; out[pos++] = 1;
        off[k] = pos;
        memcpy(out + pos, s->nal[k], s->nal_len[k]);
        pos += s->nal_len[k];
    }
    return pos;
}

/* ----------------------------------------------------------- per stream -- */
static void stream_checks(const char *name, const uint8_t *buf, size_t len)
{
    tva_hevc_ps_source src;
    const char *why = "sentinel";
    char cn[64], d[224];
    int ok;

    snprintf(cn, sizeof cn, "%s: PARSE-OK", name);
    ok = tva_hevc_parse_ps(buf, len, &src, &why) == 0;
    if (!ok) {
        check(cn, 0, why ? why : "(no reason)");
        return;
    }
    if (why != NULL) {
        check(cn, 0, "*why not cleared on success");
        return;
    }
    snprintf(d, sizeof d,
             "%ux%u %s level %u, ids %u/%u/%u, VUI %u/%u, NALs %zu/%zu/%zu B",
             src.pic.pic_width_in_luma_samples,
             src.pic.pic_height_in_luma_samples,
             src.profile == VAProfileHEVCMain ? "Main" : "Main 10",
             src.extras.ptl.general_level_idc,
             src.extras.vps_video_parameter_set_id,
             src.extras.sps_seq_parameter_set_id,
             src.extras.pps_pic_parameter_set_id,
             src.extras.vui.timing_info_present_flag,
             src.extras.vui.time_scale,
             src.nal_len[0], src.nal_len[1], src.nal_len[2]);
    check(cn, 1, d);

    /* The three NAL units the parser returned must be the ones an
     * independent walk of the file finds - same bytes, same lengths. */
    {
        static const unsigned types[3] = { 32, 33, 34 };
        static const char *const what[3] = { "VPS", "SPS", "PPS" };

        for (unsigned k = 0; k < 3; k++) {
            const uint8_t *nal = NULL;
            size_t nl = 0;
            int found = find_nal(buf, len, types[k], &nal, &nl);
            int same = found && nl == src.nal_len[k] &&
                       memcmp(nal, src.nal[k], nl) == 0;

            snprintf(cn, sizeof cn, "%s: %s-NAL-IS-THE-STREAM'S", name, what[k]);
            snprintf(d, sizeof d, "%s %zu bytes", what[k], src.nal_len[k]);
            check(cn, same, same ? d : "the walker and the module disagree");
        }
    }

    /* Build from the fields the parser returned and compare. */
    {
        uint8_t built[TVA_HEVC_PS_MAX];
        size_t n = tva_hevc_build_ps(&src.pic, &src.extras, src.profile,
                                     built, sizeof built);
        int built_ok = n > 0 && n <= sizeof built;

        snprintf(cn, sizeof cn, "%s: BUILT", name);
        snprintf(d, sizeof d, "%zu bytes", n);
        check(cn, built_ok, built_ok ? d : "builder refused the parsed fields");
        if (built_ok) {
            static const char *const what[3] = { "VPS", "SPS", "PPS" };
            static const unsigned want[3] = { 32, 33, 34 };
            size_t pos = 0;
            int all = 1;

            for (unsigned k = 0; k < 3; k++) {
                const uint8_t *nal = NULL;
                size_t nl = 0;
                int found = find_nal(buf, len, want[k], &nal, &nl);
                int same = found && nl == src.nal_len[k] &&
                           pos + 4 + nl <= n && built[pos] == 0 &&
                           built[pos + 1] == 0 && built[pos + 2] == 0 &&
                           built[pos + 3] == 1 &&
                           memcmp(built + pos + 4, nal, nl) == 0;

                if (found)
                    diff_detail(d, sizeof d, built + pos + 4, nl, nal, nl);
                snprintf(cn, sizeof cn, "%s: REBUILT-%s-IDENTICAL", name,
                         what[k]);
                check(cn, same, same ? d : "rebuilt NAL differs");
                all &= same;
                if (found)
                    pos += 4 + nl;
            }
            snprintf(cn, sizeof cn, "%s: ALL-THREE-IDENTICAL", name);
            snprintf(d, sizeof d, "%zu bytes, %u NAL units", n, 3u);
            check(cn, all && pos == n, all ? d : "see the three above");
        }
    }

    /* parse -> build -> parse must return the same inputs. */
    {
        uint8_t built[TVA_HEVC_PS_MAX];
        tva_hevc_ps_source back;
        const char *w2 = NULL;
        size_t n = tva_hevc_build_ps(&src.pic, &src.extras, src.profile,
                                     built, sizeof built);
        int ok2 = n > 0 && tva_hevc_parse_ps(built, n, &back, &w2) == 0;
        ok2 = ok2 && w2 == NULL && back.profile == src.profile &&
              memcmp(&back.extras, &src.extras, sizeof src.extras) == 0 &&
              memcmp(&back.pic, &src.pic, sizeof src.pic) == 0;

        snprintf(cn, sizeof cn, "%s: PARSE-IS-IDEMPOTENT", name);
        check(cn, ok2, ok2 ? "build -> parse returns the same inputs"
                           : (w2 ? w2 : "inputs differ"));
    }
}

/* ------------------------------------------------------- mutation sweep -- */
/*
 * Flip every single bit of every parameter set NAL and feed the result back.
 * The contract says a successful parse implies a byte-exact rebuild, so this
 * checks every accepted mutation against the bytes it came from; every
 * refused one must name a reason the module documents.
 */
static void mutation_sweep(const char *name, const tva_hevc_ps_source *src)
{
    uint8_t canon[TVA_HEVC_PS_MAX];
    size_t off[3];
    size_t canon_len = canonical(src, canon, sizeof canon, off);
    unsigned attempted = 0, refused = 0, accepted = 0;
    unsigned bad_reason = 0, bad_rebuild = 0;
    char cn[64], d[160];

    snprintf(cn, sizeof cn, "%s: MUTATION-SWEEP", name);
    if (canon_len == 0 || canon_len > sizeof canon) {
        check(cn, 0, "canonical buffer does not fit");
        return;
    }
    for (unsigned k = 0; k < 3; k++) {
        for (size_t bit = 0; bit < src->nal_len[k] * 8; bit++) {
            uint8_t mut[TVA_HEVC_PS_MAX];
            tva_hevc_ps_source r;
            const char *why = NULL;

            memcpy(mut, canon, canon_len);
            mut[off[k] + (bit >> 3)] ^= (uint8_t)(0x80u >> (bit & 7));
            attempted++;
            if (tva_hevc_parse_ps(mut, canon_len, &r, &why) == 0) {
                uint8_t again[TVA_HEVC_PS_MAX];
                size_t n2 = tva_hevc_build_ps(&r.pic, &r.extras, r.profile,
                                              again, sizeof again);
                if (n2 != canon_len || memcmp(again, mut, canon_len) != 0)
                    bad_rebuild++;
                else
                    accepted++;
            } else if (!why || !reason_known(why)) {
                bad_reason++;
            } else {
                refused++;
            }
        }
    }
    snprintf(d, sizeof d,
             "%u flips: %u refused with a named reason, %u accepted and "
             "rebuilt byte-exact", attempted, refused, accepted);
    check(cn, bad_reason == 0 && bad_rebuild == 0, d);
}

/* ------------------------------------------------------ contract checks -- */
static void contract_checks(const tva_hevc_ps_source *src)
{
    uint8_t canon[TVA_HEVC_PS_MAX];
    size_t off[3];
    size_t canon_len = canonical(src, canon, sizeof canon, off);
    tva_hevc_ps_source out, sentinel;
    const char *why;
    int r;

    /* --- argument contract --- */
    why = NULL;
    r = tva_hevc_parse_ps(canon, canon_len, NULL, &why);
    check("NULL-OUT", r == -1 && why && strcmp(why, "hevc_ps_bad_arg") == 0, "");
    why = NULL;
    r = tva_hevc_parse_ps(NULL, canon_len, &out, &why);
    check("NULL-BUF", r == -1 && why && strcmp(why, "hevc_ps_bad_arg") == 0, "");
    why = NULL;
    r = tva_hevc_parse_ps(canon, 0, &out, &why);
    check("EMPTY", r == -1 && why && strcmp(why, "hevc_ps_empty") == 0, "");
    r = tva_hevc_parse_ps(canon, 0, &out, NULL);
    check("WHY-MAY-BE-NULL", r == -1, "no reason pointer is accepted");

    /* --- nothing in, nothing guessed --- */
    {
        static const uint8_t junk[3] = { 0x01, 0x02, 0x03 };
        why = NULL;
        r = tva_hevc_parse_ps(junk, sizeof junk, &out, &why);
        check("NO-START-CODE", r == -1 && why &&
              strcmp(why, "hevc_ps_missing_vps") == 0, why ? why : "");
    }

    /* --- a parameter set that is not there --- */
    {
        uint8_t two[TVA_HEVC_PS_MAX];       /* VPS + SPS only */
        size_t n = 4 + src->nal_len[0] + 4 + src->nal_len[1];

        memcpy(two, canon, 4);
        memcpy(two + 4, src->nal[0], src->nal_len[0]);
        memcpy(two + 4 + src->nal_len[0], "\x00\x00\x00\x01", 4);
        memcpy(two + 8 + src->nal_len[0], src->nal[1], src->nal_len[1]);
        why = NULL;
        r = tva_hevc_parse_ps(two, n, &out, &why);
        check("MISSING-PPS", r == -1 && why &&
              strcmp(why, "hevc_ps_missing_pps") == 0, why ? why : "");

        n = 4 + src->nal_len[0] + 4 + src->nal_len[2];
        memcpy(two, canon, 4);
        memcpy(two + 4, src->nal[0], src->nal_len[0]);
        memcpy(two + 4 + src->nal_len[0], "\x00\x00\x00\x01", 4);
        memcpy(two + 8 + src->nal_len[0], src->nal[2], src->nal_len[2]);
        why = NULL;
        r = tva_hevc_parse_ps(two, n, &out, &why);
        check("MISSING-SPS", r == -1 && why &&
              strcmp(why, "hevc_ps_missing_sps") == 0, why ? why : "");
    }

    /* --- the SPS cut in the middle of its syntax, PPS still present --- */
    {
        uint8_t cut[TVA_HEVC_PS_MAX];
        size_t sps_half = src->nal_len[1] / 2;
        size_t n = 0;

        memcpy(cut + n, canon, 4 + src->nal_len[0] + 4);
        n += 4 + src->nal_len[0] + 4;
        memcpy(cut + n, src->nal[1], sps_half);
        n += sps_half;
        memcpy(cut + n, "\x00\x00\x00\x01", 4);
        n += 4;
        memcpy(cut + n, src->nal[2], src->nal_len[2]);
        n += src->nal_len[2];
        why = NULL;
        r = tva_hevc_parse_ps(cut, n, &out, &why);
        check("TRUNCATED-SPS", r == -1 && why &&
              (strcmp(why, "hevc_ps_syntax") == 0 ||
               strcmp(why, "hevc_ps_trailing_bits") == 0),
              why ? why : "(no reason)");
    }

    /* --- the buffer ends in the middle of the SPS --- */
    {
        uint8_t cut[TVA_HEVC_PS_MAX];
        size_t n = 4 + src->nal_len[0] + 4 + src->nal_len[1] / 2;

        memcpy(cut, canon, n);
        why = NULL;
        r = tva_hevc_parse_ps(cut, n, &out, &why);
        check("CUT-AT-EOF", r == -1 && why &&
              strcmp(why, "hevc_ps_missing_pps") == 0, why ? why : "");
    }

    /* --- the same parameter set twice: identical is fine, different is not --- */
    {
        uint8_t twice[TVA_HEVC_PS_MAX];
        size_t n = canon_len + 4 + src->nal_len[0];

        memcpy(twice, canon, canon_len);
        memcpy(twice + canon_len, "\x00\x00\x00\x01", 4);
        memcpy(twice + canon_len + 4, src->nal[0], src->nal_len[0]);
        why = NULL;
        r = tva_hevc_parse_ps(twice, n, &out, &why);
        check("DUPLICATE-VPS", r == 0 && why == NULL,
              "a repeated, identical VPS is ignored");

        twice[canon_len + 4 + src->nal_len[0] - 1] ^= 1u;
        why = NULL;
        r = tva_hevc_parse_ps(twice, n, &out, &why);
        check("CONFLICTING-VPS", r == -1 && why &&
              strcmp(why, "hevc_ps_conflicting_vps") == 0, why ? why : "");
    }

    /* --- NAL header --- */
    {
        uint8_t bad[TVA_HEVC_PS_MAX];

        memcpy(bad, canon, canon_len);
        bad[off[1]] |= 1u;                  /* nuh_layer_id bit 5 */
        why = NULL;
        r = tva_hevc_parse_ps(bad, canon_len, &out, &why);
        check("NAL-HEADER-LAYER", r == -1 && why &&
              strcmp(why, "hevc_ps_nal_header") == 0, why ? why : "");

        memcpy(bad, canon, canon_len);
        bad[off[1] + 1] = 0x02;             /* nuh_temporal_id_plus1 = 2 */
        why = NULL;
        r = tva_hevc_parse_ps(bad, canon_len, &out, &why);
        check("NAL-HEADER-TEMPORAL-ID", r == -1 && why &&
              strcmp(why, "hevc_ps_nal_header") == 0, why ? why : "");
    }

    /* --- emulation prevention: 00 00 03 must protect a byte 00..03 --- */
    {
        static const uint8_t bad_sps[] = { 0x42, 0x01, 0x00, 0x00, 0x03, 0x04 };
        uint8_t bad[TVA_HEVC_PS_MAX];
        size_t n = 0;

        memcpy(bad + n, canon, 4 + src->nal_len[0]);
        n += 4 + src->nal_len[0];
        memcpy(bad + n, "\x00\x00\x00\x01", 4);
        n += 4;
        memcpy(bad + n, bad_sps, sizeof bad_sps);
        n += sizeof bad_sps;
        memcpy(bad + n, "\x00\x00\x00\x01", 4);
        n += 4;
        memcpy(bad + n, src->nal[2], src->nal_len[2]);
        n += src->nal_len[2];
        why = NULL;
        r = tva_hevc_parse_ps(bad, n, &out, &why);
        check("BAD-EMULATION-ESCAPE", r == -1 && why &&
              strcmp(why, "hevc_ps_epb") == 0, why ? why : "");
    }

    /* --- a parameter set longer than the synthesiser can ever emit --- */
    {
        uint8_t big[TVA_HEVC_PS_MAX + 300];
        size_t n = 0;

        memcpy(big + n, canon, 4 + src->nal_len[0]);
        n += 4 + src->nal_len[0];
        memcpy(big + n, "\x00\x00\x00\x01", 4);
        n += 4;
        big[n++] = 0x42;                    /* type 33, layer 0, tid 1 */
        big[n++] = 0x01;
        for (unsigned i = 0; i < 300; i++)
            big[n++] = 0x55;
        memcpy(big + n, "\x00\x00\x00\x01", 4);
        n += 4;
        memcpy(big + n, src->nal[2], src->nal_len[2]);
        n += src->nal_len[2];
        why = NULL;
        r = tva_hevc_parse_ps(big, n, &out, &why);
        check("PARAMETER-SET-TOO-LARGE", r == -1 && why &&
              strcmp(why, "hevc_ps_too_large") == 0, why ? why : "");
    }

    /* --- NAL units that are not parameter sets are skipped --- */
    {
        static const uint8_t sei[] = { 0x4e, 0x01, 0x80 };   /* type 39 */
        uint8_t with_sei[TVA_HEVC_PS_MAX];
        size_t n = 0;

        memcpy(with_sei + n, canon, off[1] + src->nal_len[0] + src->nal_len[1]);
        n = off[1] + src->nal_len[1];
        memcpy(with_sei + n, "\x00\x00\x00\x01", 4);
        n += 4;
        memcpy(with_sei + n, sei, sizeof sei);
        n += sizeof sei;
        memcpy(with_sei + n, "\x00\x00\x00\x01", 4);
        n += 4;
        memcpy(with_sei + n, src->nal[2], src->nal_len[2]);
        n += src->nal_len[2];
        why = NULL;
        r = tva_hevc_parse_ps(with_sei, n, &out, &why);
        check("NON-PS-NAL-IS-SKIPPED", r == 0 && why == NULL,
              "an SEI between SPS and PPS changes nothing");
        if (r == 0) {
            uint8_t built[TVA_HEVC_PS_MAX];
            size_t bn = tva_hevc_build_ps(&out.pic, &out.extras, out.profile,
                                          built, sizeof built);
            check("NON-PS-NAL-REBUILD-IS-THE-THREE",
                  bn == canon_len && memcmp(built, canon, canon_len) == 0,
                  "the rebuilt stream is the three parameter sets");
        }
    }

    /* --- Annex-B leading_zero_8bits / trailing_zero_8bits around the NALs --- */
    {
        uint8_t pad[TVA_HEVC_PS_MAX + 2];
        uint8_t built[TVA_HEVC_PS_MAX];
        size_t bn;

        /* A zero byte before the first start code (the sample files start
         * that way) and a zero after the last NAL are both Annex-B padding. */
        pad[0] = 0;
        memcpy(pad + 1, canon, canon_len);
        pad[1 + canon_len] = 0;
        why = NULL;
        r = tva_hevc_parse_ps(pad, canon_len + 2, &out, &why);
        check("ANNEX-B-ZERO-PADDING", r == 0 && why == NULL,
              r ? (why ? why : "") : "padding is not payload");
        if (r == 0) {
            bn = tva_hevc_build_ps(&out.pic, &out.extras, out.profile,
                                   built, sizeof built);
            check("ANNEX-B-ZERO-PADDING-REBUILDS",
                  bn == canon_len && memcmp(built, canon, canon_len) == 0,
                  "the padding is not part of any parameter set");
        }
    }

    /* --- failure atomicity: the output is untouched when refused --- */
    {
        memset(&sentinel, 0x5A, sizeof sentinel);
        memcpy(&out, &sentinel, sizeof out);
        why = NULL;
        r = tva_hevc_parse_ps(NULL, 10, &out, &why);
        check("REFUSAL-LEAVES-OUTPUT-ALONE",
              r == -1 && memcmp(&out, &sentinel, sizeof out) == 0,
              "NULL input refused, output untouched");
    }

    /* --- the file entry point refuses a missing file by name --- */
    why = NULL;
    r = tva_hevc_parse_ps_file("/nonexistent/tva-hevc-parse-test.h265",
                               &out, &why);
    check("FILE-MISSING", r == -1 && why &&
          strcmp(why, "hevc_ps_file_open") == 0, why ? why : "");
}

/* ------------------------------------------------------- round trips ----- */
/*
 * Cases the real streams do not cover.  Each starts from the real stream's
 * parsed inputs, changes one thing, builds the triple with the synthesiser,
 * and requires the parser to take it back to exactly those inputs.
 */
static int rt_check(const char *label, const VAPictureParameterBufferHEVC *p,
                    const tva_hevc_ps_extras *x, VAProfile prof,
                    const char *why_build)
{
    uint8_t built[TVA_HEVC_PS_MAX];
    tva_hevc_ps_source back;
    const char *why = NULL;
    size_t n;
    char d[160];
    char cn[64];

    n = tva_hevc_build_ps(p, x, prof, built, sizeof built);
    if (n == 0) {
        snprintf(cn, sizeof cn, "RT-%s", label);
        check(cn, 0, why_build ? why_build : "builder refused");
        return 0;
    }
    snprintf(cn, sizeof cn, "RT-%s", label);
    if (tva_hevc_parse_ps(built, n, &back, &why) != 0) {
        check(cn, 0, why ? why : "parser refused its own synthesiser's output");
        return 0;
    }
    if (back.profile != prof ||
        memcmp(&back.extras, x, sizeof *x) != 0 ||
        memcmp(&back.pic, p, sizeof *p) != 0) {
        check(cn, 0, "parsed inputs differ from the ones it was built from");
        return 0;
    }
    snprintf(d, sizeof d, "%zu bytes, parsed back to the same inputs", n);
    check(cn, 1, d);
    return 1;
}

static void file_checks(const char *path, const tva_hevc_ps_source *buf_src)
{
    tva_hevc_ps_source fs, bs;
    const char *why = NULL;
    int r = tva_hevc_parse_ps_file(path, &fs, &why);

    check("FILE-PARSE-OK", r == 0 && why == NULL, r ? (why ? why : "") : path);
    if (r != 0)
        return;
    check("FILE-EQUALS-BUFFER-PARSE",
          fs.profile == buf_src->profile &&
          memcmp(&fs.extras, &buf_src->extras, sizeof fs.extras) == 0 &&
          memcmp(&fs.pic, &buf_src->pic, sizeof fs.pic) == 0 &&
          fs.nal_len[0] == buf_src->nal_len[0] &&
          fs.nal_len[1] == buf_src->nal_len[1] &&
          fs.nal_len[2] == buf_src->nal_len[2] &&
          memcmp(fs.nal, buf_src->nal, sizeof fs.nal) == 0,
          "the chunked file scan and the buffer scan agree");
    /* The file entry point refuses a directory as well as a missing file. */
    why = NULL;
    r = tva_hevc_parse_ps_file("../testdata", &bs, &why);
    check("FILE-NOT-A-STREAM", r == -1 && why != NULL, why ? why : "");
}

static void round_trip_checks(const tva_hevc_ps_source *src)
{
    VAPictureParameterBufferHEVC p;
    tva_hevc_ps_extras x;

    /* Main 10: profile_idc 2, 10-bit, 4:2:0.  No Main 10 sample is committed,
     * so this is how the 10-bit branch is covered; a locally generated x265
     * Main 10 stream is checked as an extra file on the command line. */
    p = src->pic;
    x = src->extras;
    p.bit_depth_luma_minus8 = 2;
    p.bit_depth_chroma_minus8 = 2;
    p.init_qp_minus26 = -30;        /* legal at 10 bit, not at 8 */
    x.ptl.general_profile_compatibility_flags = 1u << 2;
    rt_check("MAIN10", &p, &x, VAProfileHEVCMain10,
             "A Main 10 triple the parser has to accept");

    /* Every optional VUI element at once: EXTENDED_SAR, overscan, a colour
     * description, chroma location, a display window, POC-proportional
     * timing and bitstream restriction. */
    p = src->pic;
    x = src->extras;
    memset(&x.vui, 0, sizeof x.vui);
    x.vui.parameters_present_flag = 1;
    x.vui.aspect_ratio_info_present_flag = 1;
    x.vui.aspect_ratio_idc = 255;
    x.vui.sar_width = 4;
    x.vui.sar_height = 3;
    x.vui.overscan_info_present_flag = 1;
    x.vui.overscan_appropriate_flag = 1;
    x.vui.video_signal_type_present_flag = 1;
    x.vui.video_format = 5;
    x.vui.video_full_range_flag = 0;
    x.vui.colour_description_present_flag = 1;
    x.vui.colour_primaries = 1;
    x.vui.transfer_characteristics = 1;
    x.vui.matrix_coeffs = 5;
    x.vui.chroma_loc_info_present_flag = 1;
    x.vui.chroma_sample_loc_type_top_field = 2;
    x.vui.chroma_sample_loc_type_bottom_field = 3;
    x.vui.neutral_chroma_indication_flag = 1;
    x.vui.field_seq_flag = 1;
    x.vui.frame_field_info_present_flag = 1;
    x.vui.default_display_window_flag = 1;
    x.vui.def_disp_win_left_offset = 1;
    x.vui.def_disp_win_right_offset = 2;
    x.vui.def_disp_win_top_offset = 3;
    x.vui.def_disp_win_bottom_offset = 4;
    x.vui.timing_info_present_flag = 1;
    x.vui.num_units_in_tick = 1001;
    x.vui.time_scale = 30000;
    x.vui.poc_proportional_to_timing_flag = 1;
    x.vui.num_ticks_poc_diff_one_minus1 = 7;
    x.vui.bitstream_restriction_flag = 1;
    x.vui.tiles_fixed_structure_flag = 1;
    x.vui.motion_vectors_over_pic_boundaries_flag = 1;
    x.vui.restricted_ref_pic_lists_flag = 1;
    x.vui.min_spatial_segmentation_idc = 4095;
    x.vui.max_bytes_per_pic_denom = 16;
    x.vui.max_bits_per_min_cu_denom = 16;
    x.vui.log2_max_mv_length_horizontal = 16;
    x.vui.log2_max_mv_length_vertical = 16;
    rt_check("VUI-FULL", &p, &x, src->profile, "");

    /* No VUI at all: the SPS is still a complete SPS. */
    p = src->pic;
    x = src->extras;
    memset(&x.vui, 0, sizeof x.vui);
    rt_check("VUI-ABSENT", &p, &x, src->profile, "");

    /* The deblocking block present: only reachable when its values are not
     * all zero, which is also the only form the synthesiser writes. */
    p = src->pic;
    x = src->extras;
    p.slice_parsing_fields.bits.deblocking_filter_override_enabled_flag = 1;
    p.pps_beta_offset_div2 = -6;
    p.pps_tc_offset_div2 = 6;
    rt_check("DEBLOCK-ON", &p, &x, src->profile, "");

    /* Non-zero parameter set ids. */
    p = src->pic;
    x = src->extras;
    x.vps_video_parameter_set_id = 3;
    x.sps_seq_parameter_set_id = 2;
    x.pps_pic_parameter_set_id = 5;
    rt_check("NONZERO-IDS", &p, &x, src->profile, "");

    /* A proprietary profile space, the high tier and the highest level. */
    p = src->pic;
    x = src->extras;
    x.ptl.general_profile_space = 1;
    x.ptl.general_tier_flag = 1;
    x.ptl.general_level_idc = 186;
    rt_check("PTL-HIGH", &p, &x, src->profile, "");

    /* A 64x64 coding tree, where every log2-derived constraint is at its
     * limit rather than the sample's 8/64 mix. */
    p = src->pic;
    x = src->extras;
    p.log2_min_luma_coding_block_size_minus3 = 3;
    p.log2_diff_max_min_luma_coding_block_size = 0;
    p.log2_min_transform_block_size_minus2 = 3;
    p.log2_diff_max_min_transform_block_size = 0;
    p.max_transform_hierarchy_depth_inter = 1;
    p.max_transform_hierarchy_depth_intra = 1;
    p.diff_cu_qp_delta_depth = 0;
    p.log2_parallel_merge_level_minus2 = 4;
    rt_check("BLOCK-SIZES", &p, &x, src->profile, "");
}

/* --------------------------------------------------------------- main --- */
int main(int argc, char **argv)
{
    static const char *const dirs[] = { "../testdata/", "testdata/" };
    static const char *const names[] = {
        "hevc_2k.h265", "hevc_4k.h265", "h265_main.h265",
    };
    tva_hevc_ps_source first;
    uint8_t *first_buf = NULL;
    char first_path[256] = "";

    /* The streams in testdata/ ... */
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        uint8_t *buf = NULL;
        size_t len = 0;
        char path[256];
        tva_hevc_ps_source s;
        const char *w = NULL;

        for (size_t d = 0; !buf && d < sizeof dirs / sizeof *dirs; d++) {
            snprintf(path, sizeof path, "%s%s", dirs[d], names[i]);
            buf = read_file(path, &len);
        }
        if (!buf) {
            char cn[64];
            snprintf(cn, sizeof cn, "%s: SAMPLE", names[i]);
            check(cn, 0, "cannot open the stream");
            continue;
        }
        stream_checks(names[i], buf, len);
        if (tva_hevc_parse_ps(buf, len, &s, &w) == 0)
            mutation_sweep(names[i], &s);
        if (!first_buf && tva_hevc_parse_ps(buf, len, &first, &w) == 0) {
            first_buf = buf;
            snprintf(first_path, sizeof first_path, "%s", path);
            continue;
        }
        free(buf);
    }

    /* ... and any extra file named on the command line, such as a locally
     * generated Main 10 stream.  Those are not committed, so a missing one
     * is a failure only because the caller asked for it. */
    for (int a = 1; a < argc; a++) {
        uint8_t *buf;
        size_t len = 0;
        char cn[300];
        tva_hevc_ps_source s;
        const char *w = NULL;

        buf = read_file(argv[a], &len);
        snprintf(cn, sizeof cn, "%s: SAMPLE", argv[a]);
        if (!buf) {
            check(cn, 0, "cannot open the stream");
            continue;
        }
        stream_checks(argv[a], buf, len);
        if (tva_hevc_parse_ps(buf, len, &s, &w) == 0)
            mutation_sweep(argv[a], &s);
        free(buf);
    }

    if (!first_buf) {
        printf("\n  no stream parsed: contract checks skipped\n"
               "  RESULT: FAIL\n");
        return 1;
    }
    file_checks(first_path, &first);
    contract_checks(&first);
    round_trip_checks(&first);
    free(first_buf);

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    return fails ? 1 : 0;
}
