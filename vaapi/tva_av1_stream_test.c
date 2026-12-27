/*
 * tva_av1_stream_test.c - device-free checks for the AV1 IVF TU mapper
 *
 * SPDX-License-Identifier: MIT
 *
 * Runs against the committed streams.  The expected display mapping is the
 * one a reference parser (libaom-derived) gives for these files; the test also
 * independently walks the IVF records and checks that every TU points at the
 * exact payload in the stream's OWN copy of the file, which is the ownership
 * invariant a use-after-free in the loader broke.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tva_av1_stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;

static void check(const char *name, int ok, const char *detail)
{
    printf("  %-32s %s", name, ok ? "PASS" : "FAIL");
    if (detail && *detail)
        printf("  %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static unsigned ld16(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static uint32_t ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_file(const char *path, uint8_t **out, size_t *n)
{
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *b;
    *out = NULL;
    *n = 0;
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    sz = ftell(f);
    if (sz < 0) { fclose(f); return -1; }
    rewind(f);
    b = malloc((size_t)sz ? (size_t)sz : 1);
    if (!b) { fclose(f); return -1; }
    if (sz && fread(b, 1, (size_t)sz, f) != (size_t)sz) {
        free(b);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out = b;
    *n = (size_t)sz;
    return 0;
}

static void make_header(uint8_t h[32], const char magic[5], const char fourcc[5],
                        unsigned w, unsigned ht)
{
    memset(h, 0, 32);
    memcpy(h, magic, 4);
    h[6] = 32;                    /* header length */
    memcpy(h + 8, fourcc, 4);
    h[12] = (uint8_t)(w & 0xff);
    h[13] = (uint8_t)(w >> 8);
    h[14] = (uint8_t)(ht & 0xff);
    h[15] = (uint8_t)(ht >> 8);
}

/* Copy one IVF frame payload (0-based) out of `path`. */
static int extract_frame(const char *path, unsigned index, uint8_t **out,
                         size_t *n)
{
    uint8_t *raw = NULL;
    size_t rn = 0, hdr, pos;
    unsigned i = 0;
    *out = NULL;
    *n = 0;
    if (read_file(path, &raw, &rn) < 0)
        return -1;
    if (rn < 32) {
        free(raw);
        return -1;
    }
    hdr = ld16(raw + 6);
    pos = hdr;
    while (pos + 12 <= rn) {
        uint32_t fsz = ld32(raw + pos);
        pos += 12;
        if ((size_t)fsz > rn - pos)
            break;
        if (i == index) {
            uint8_t *b = malloc(fsz ? fsz : 1);
            if (!b) { free(raw); return -1; }
            memcpy(b, raw + pos, fsz);
            *out = b;
            *n = fsz;
            free(raw);
            return 0;
        }
        pos += fsz;
        i++;
    }
    free(raw);
    return -1;
}

static int write_tmp(const uint8_t *data, size_t len, char *path, size_t cap)
{
    int fd;
    const char *tmpl = "/tmp/tva_av1_stream_XXXXXX";
    snprintf(path, cap, "%s", tmpl);
    fd = mkstemp(path);
    if (fd < 0)
        return -1;
    if (len && write(fd, data, len) != (ssize_t)len) {
        close(fd);
        unlink(path);
        return -1;
    }
    close(fd);
    return 0;
}

static void verify_stream(const char *path, const char *label,
                          unsigned exp_tu, unsigned exp_coded,
                          unsigned exp_shown, unsigned exp_hidden,
                          unsigned exp_coded_tu, unsigned exp_se_tu,
                          const int *map, size_t mapn)
{
    struct tva_av1_stream *s = NULL;
    const char *why = NULL;
    char detail[256];
    uint8_t *raw = NULL;
    size_t rn = 0, hdr, pos;
    unsigned i, k, coded_tu = 0, se_tu = 0, shown = 0, hidden = 0;
    unsigned unseen = 0;
    int ok;

    printf("== %s\n", label);
    if (tva_av1_stream_load(path, &s, &why) < 0) {
        snprintf(detail, sizeof detail, "load failed: %s", why ? why : "?");
        check("LOAD", 0, detail);
        return;
    }
    snprintf(detail, sizeof detail, "tu=%u coded=%u", s->n_tu, s->n_coded);
    check("COUNTS",
          s->n_tu == exp_tu && s->n_coded == exp_coded &&
          s->width == (exp_tu == 60 ? 3840u : 2560u) &&
          s->height == (exp_tu == 60 ? 2160u : 1440u) &&
          s->profile == 0, detail);

    ok = (mapn <= s->n_tu);
    for (i = 0; ok && i < mapn; i++)
        if (s->tu[i].display_frame != map[i])
            ok = 0;
    snprintf(detail, sizeof detail, "first %zu displays%s", mapn,
             ok ? " match" : " DIFFER");
    check("DISPLAY-MAPPING", ok, detail);

    for (i = 0; i < s->n_tu; i++) {
        if (s->tu[i].first_coded >= 0) coded_tu++;
        else se_tu++;
    }
    for (k = 0; k < s->n_coded; k++) {
        if (s->coded[k].show_frame) shown++;
        else hidden++;
    }
    snprintf(detail, sizeof detail,
             "coded_tu=%u se_tu=%u shown=%u hidden=%u",
             coded_tu, se_tu, shown, hidden);
    check("TU-CODED-SPLIT",
          coded_tu == exp_coded_tu && se_tu == exp_se_tu &&
          shown == exp_shown && hidden == exp_hidden, detail);

    /* Every TU must display exactly one valid coded frame; these two streams
     * display every shown one once and no hidden one twice. */
    {
        uint8_t *seen = calloc(s->n_coded ? s->n_coded : 1, 1);
        int range_ok = 1;
        for (i = 0; i < s->n_tu; i++) {
            int d = s->tu[i].display_frame;
            if (d < 0 || (unsigned)d >= s->n_coded || seen[d]) {
                range_ok = 0;
                break;
            }
            seen[d] = 1;
        }
        for (k = 0; k < s->n_coded; k++)
            if (!seen[k])
                unseen++;
        free(seen);
        snprintf(detail, sizeof detail, "unseen=%u", unseen);
        /* One display per TU and no duplicates; these streams leave exactly
         * the coded frames no TU shows unseen. */
        check("DISPLAY-RANGE",
              range_ok && unseen == s->n_coded - s->n_tu, detail);

        /* A shown coded frame is displayed by its own TU. */
        ok = 1;
        for (k = 0; k < s->n_coded; k++) {
            if (s->coded[k].show_frame) {
                unsigned t = s->coded[k].tu;
                if (t >= s->n_tu || s->tu[t].display_frame != (int)k)
                    ok = 0;
            }
        }
        check("SHOWN-DISPLAYS-OWN-TU", ok, "");
    }

    /* Coded-frame ranges are contiguous and point back at their TU. */
    ok = 1;
    for (i = 0; i < s->n_tu; i++) {
        int f = s->tu[i].first_coded, l = s->tu[i].last_coded;
        if (f < 0) {
            if (l != -1) ok = 0;
            continue;
        }
        if (l < f || (unsigned)l >= s->n_coded) { ok = 0; break; }
        for (k = (unsigned)f; k <= (unsigned)l; k++)
            if (s->coded[k].tu != i) ok = 0;
        if (f > 0 && s->coded[f - 1].tu == i) ok = 0;
        if ((unsigned)l + 1 < s->n_coded && s->coded[l + 1].tu == i) ok = 0;
    }
    check("CODED-TU-CONSISTENT", ok, "");

    /* The TUs must point into the stream's own copy of the IVF, at the exact
     * payload every record carries. */
    if (read_file(path, &raw, &rn) == 0 && rn >= 32) {
        int bytes_ok = 1;
        hdr = ld16(raw + 6);
        pos = hdr;
        i = 0;
        while (pos + 12 <= rn && bytes_ok) {
            uint32_t fsz = ld32(raw + pos);
            pos += 12;
            if ((size_t)fsz > rn - pos) { bytes_ok = 0; break; }
            if (i >= s->n_tu) { bytes_ok = 0; break; }
            if (s->tu[i].len != fsz ||
                s->tu[i].data != s->file + pos ||
                memcmp(s->tu[i].data, raw + pos, fsz) != 0)
                bytes_ok = 0;
            pos += fsz;
            i++;
        }
        ok = bytes_ok && i == s->n_tu &&
             s->file != NULL && s->file_len == rn;
        snprintf(detail, sizeof detail, "tus=%u", i);
        check("TU-BYTES-MATCH-OWN-COPY", ok, detail);
        free(raw);
    } else {
        check("TU-BYTES-MATCH-OWN-COPY", 0, "cannot re-read input");
    }

    /* The first TU of these streams carries the sequence header; the parser
     * must have seen it. */
    snprintf(detail, sizeof detail, "profile=%u", s->profile);
    check("PROFILE", s->profile == 0, detail);
    tva_av1_stream_free(s);
}

static void expect_fail(const char *name, const uint8_t *data, size_t len,
                        const char *want_why)
{
    char path[128];
    struct tva_av1_stream *s = NULL;
    const char *why = NULL;
    char detail[160];
    int rc;
    if (write_tmp(data, len, path, sizeof path) < 0) {
        check(name, 0, "mkstemp failed");
        return;
    }
    rc = tva_av1_stream_load(path, &s, &why);
    unlink(path);
    snprintf(detail, sizeof detail, "rc=%d out=%p why=%s", rc, (void *)s,
             why ? why : "(null)");
    check(name, rc < 0 && s == NULL && why && strcmp(why, want_why) == 0,
          detail);
    tva_av1_stream_free(s);
}

int main(int argc, char **argv)
{
    const char *sample = argc > 1 ? argv[1]
                                  : "../samples/real_av1_4k_60f.ivf";
    const char *two_k = argc > 2 ? argv[2] : "../testdata/av1_2k.ivf";
    static const int map4k[] = { 0, 6, 5, 7, 4, 9, 8, 10, 3, 13, 12, 14 };
    static const int map2k[] = { 0, 5, 4, 6, 3, 8, 7, 9, 2, 12, 11, 13 };
    uint8_t hdr[32], small[64];
    uint8_t *frame = NULL;
    size_t frame_len = 0;
    struct tva_av1_stream *s = NULL;
    const char *why = NULL;

    printf("AV1 IVF temporal-unit mapper\n");

    verify_stream(sample, "real_av1_4k_60f.ivf", 60, 62, 34, 28, 34, 26,
                  map4k, sizeof map4k / sizeof map4k[0]);
    verify_stream(two_k, "av1_2k.ivf", 30, 30, 16, 14, 16, 14,
                  map2k, sizeof map2k / sizeof map2k[0]);

    printf("== refusals\n");
    {
        int rc = tva_av1_stream_load("/nonexistent/av1.ivf", &s, &why);
        check("MISSING-FILE",
              rc < 0 && s == NULL && why && strcmp(why, "ivf_open_failed") == 0,
              why ? why : "?");
    }

    make_header(hdr, "XXXF", "AV01", 64, 64);
    expect_fail("BAD-MAGIC", hdr, sizeof hdr, "ivf_bad_magic");

    make_header(hdr, "DKIF", "VP90", 64, 64);
    expect_fail("BAD-FOURCC", hdr, sizeof hdr, "ivf_bad_fourcc");

    make_header(hdr, "DKIF", "AV01", 64, 64);
    expect_fail("NO-FRAMES", hdr, sizeof hdr, "ivf_no_frames");

    /* Header + a record claiming 100 bytes with only 10 present. */
    memcpy(small, hdr, 32);
    memset(small + 32, 0, sizeof small - 32);
    small[32] = 100;              /* frame size, little endian */
    expect_fail("TRUNCATED-FRAME", small, sizeof small, "ivf_frame_truncated");

    /* A TU that has a frame header but no preceding sequence header. */
    if (extract_frame(two_k, 1, &frame, &frame_len) == 0) {
        uint8_t *ivf = malloc(32 + 12 + frame_len);
        if (ivf) {
            make_header(ivf, "DKIF", "AV01", 2560, 1440);
            memset(ivf + 32, 0, 12);
            ivf[32] = (uint8_t)(frame_len & 0xff);
            ivf[33] = (uint8_t)((frame_len >> 8) & 0xff);
            ivf[34] = (uint8_t)((frame_len >> 16) & 0xff);
            ivf[35] = (uint8_t)((frame_len >> 24) & 0xff);
            memcpy(ivf + 44, frame, frame_len);
            expect_fail("FRAME-BEFORE-SEQUENCE", ivf, 32 + 12 + frame_len,
                        "frame_before_sequence");
            free(ivf);
        } else {
            check("FRAME-BEFORE-SEQUENCE", 0, "alloc failed");
        }
        free(frame);
    } else {
        check("FRAME-BEFORE-SEQUENCE", 0, "cannot extract TU1");
    }

    /* An OBU with a reserved type (9) is refused, not skipped. */
    memset(small, 0, sizeof small);
    make_header(small, "DKIF", "AV01", 64, 64);
    small[32] = 1;                /* frame size = 1 */
    small[44] = 0x48;             /* OBU type 9, has_size = 0 */
    expect_fail("RESERVED-OBU-TYPE", small, 45, "obu_unknown_type");

    printf("\n  RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
