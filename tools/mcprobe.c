/* mcprobe.c - does AMediaCodec actually DECODE on this machine?
 *
 * SPDX-License-Identifier: MIT
 *
 * Environment detection tool, not part of tva.  It exists to answer one
 * question with evidence instead of inference:
 *
 *     "the NDK links libmediandk"  ->  only proves the link worked
 *     "AMediaCodec_createDecoderByType != NULL" -> only proves the service answered
 *     "N frames came out with real geometry"    -> proves a decode happened
 *
 * Build and run (the LD_LIBRARY_PATH is needed because there is no
 * /linkerconfig/ld.config.txt in a proot, which leaves libandroidicu.so - a
 * dependency of libmedia.so - findable only inside the i18n APEX):
 *
 *     CC=$NDK/toolchains/llvm/prebuilt/<host>/bin/aarch64-linux-android36-clang
 *     $CC -O2 -Wall -Wextra -o mcprobe tools/mcprobe.c -lmediandk
 *     LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 \
 *         ./mcprobe testdata/h264_portrait.h264 810 1440
 *
 *   usage: mcprobe <stream.h264> <declared_w> <declared_h> [mime]
 *
 * The declared size is a PARAMETER on purpose.  MediaCodec caps adaptive
 * playback at the size you declare at configure() time, so declaring too small
 * a size makes it emit ZERO frames and report NO error.  Passing the declared
 * size in lets us reproduce that failure deliberately.
 *
 * Measured baseline (2026-09-30, vivo V2352A / Qualcomm SM8635 / Android 14,
 * run inside a TMOE Debian proot):
 *     create             AMEDIA_OK, and the real Qualcomm decodecs are visible
 *                        (c2.qti.avc.decoder, c2.android.avc.decoder,
 *                         OMX.qcom.video.decoder.avc, c2.qti.hevc.decoder)
 *     configure          AMEDIA_OK
 *     start              AMEDIA_OK
 *     first buffer call  SIGABRT - libui.so logs "gralloc-mapper is missing",
 *                        because that proot mounts /system and /apex but NOT
 *                        /vendor, so the mapper HAL is unreachable.
 * So the honest answer there is "zero frames, and not because of this code" -
 * which is exactly the distinction this probe exists to make.
 */
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned char *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    long sz;
    unsigned char *b;
    if (!f) { perror("fopen"); return NULL; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);
    b = malloc((size_t)sz);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

struct nalu {
    size_t off;     /* offset of the start code */
    size_t len;     /* total length including the start code */
    size_t sc;      /* start code length, 3 or 4 */
    int    type;    /* H.264 NAL unit type */
};

/* Split an Annex-B elementary stream.  The start-code length has to be
 * remembered per unit: reading the header byte at a fixed offset after the
 * unit start is what turns a 4-byte-start-code SPS into a bogus type 1. */
static size_t split_annexb(const unsigned char *b, size_t n, struct nalu **out)
{
    size_t cap = n / 3 + 8, cnt = 0, i = 0;
    struct nalu *v = malloc(cap * sizeof *v);
    if (!v) return 0;
    while (i + 3 <= n) {
        size_t sc = 0;
        if (i + 4 <= n && b[i] == 0 && b[i+1] == 0 && b[i+2] == 0 && b[i+3] == 1) sc = 4;
        else if (b[i] == 0 && b[i+1] == 0 && b[i+2] == 1) sc = 3;
        if (sc) {
            if (cnt) v[cnt-1].len = i - v[cnt-1].off;
            if (cnt == cap) break;
            v[cnt].off = i;
            v[cnt].sc  = sc;
            v[cnt].len = 0;
            v[cnt].type = (i + sc < n) ? (b[i+sc] & 0x1f) : -1;
            cnt++;
            i += sc;
        } else {
            i++;
        }
    }
    if (cnt) v[cnt-1].len = n - v[cnt-1].off;
    *out = v;
    return cnt;
}

static void dump_geometry(AMediaFormat *f)
{
    int32_t v = 0;
    int32_t l = 0, t = 0, r = 0, bo = 0;
    /* Literal key strings, not the AMEDIAFORMAT_KEY_* macros: those are
     * extern const char*, so they are not compile-time constant initialisers. */
    static const char *names[] = {
        "width", "height", "stride", "slice-height", "color-format", NULL
    };
    for (int i = 0; names[i]; i++) {
        if (AMediaFormat_getInt32(f, names[i], &v))
            printf("    %-28s %d\n", names[i], v);
        else
            printf("    %-28s <absent>\n", names[i]);
    }
    if (AMediaFormat_getRect(f, AMEDIAFORMAT_KEY_DISPLAY_CROP, &l, &t, &r, &bo))
        printf("    %-28s %d,%d,%d,%d\n", AMEDIAFORMAT_KEY_DISPLAY_CROP, l, t, r, bo);
    else
        printf("    %-28s <absent>\n", AMEDIAFORMAT_KEY_DISPLAY_CROP);
}

int main(int argc, char **argv)
{
    const char *path, *mime;
    int dw, dh;
    size_t n = 0, cnt, n_in = 0, n_out = 0, n_eos = 0;
    unsigned char *buf;
    struct nalu *v;
    AMediaCodec *c;
    AMediaFormat *fmt;
    media_status_t st;
    size_t csd0_off = 0, csd0_len = 0, csd1_off = 0, csd1_len = 0;

    if (argc < 4) {
        fprintf(stderr, "usage: %s <stream.h264> <declared_w> <declared_h> [mime]\n", argv[0]);
        return 2;
    }
    path = argv[1];
    dw = atoi(argv[2]);
    dh = atoi(argv[3]);
    mime = (argc > 4) ? argv[4] : "video/avc";
    setvbuf(stdout, NULL, _IONBF, 0);   /* abort() must not eat our stage prints */

    buf = slurp(path, &n);
    if (!buf) return 2;
    cnt = split_annexb(buf, n, &v);
    printf("stream      %s (%zu bytes, %zu NAL units)\n", path, n, cnt);
    printf("declared    %dx%d   mime %s\n", dw, dh, mime);

    for (size_t i = 0; i < cnt; i++) {
        if (v[i].type == 7 && !csd0_len) { csd0_off = v[i].off; csd0_len = v[i].len; }
        if (v[i].type == 8 && !csd1_len) { csd1_off = v[i].off; csd1_len = v[i].len; }
        if (v[i].type == 1 || v[i].type == 5) n_in++;
    }
    printf("found       SPS %zu B, PPS %zu B, %zu VCL units\n", csd0_len, csd1_len, n_in);

    {
        const char *want = getenv("MCPROBE_CODEC");
        c = want ? AMediaCodec_createCodecByName(want)
                 : AMediaCodec_createDecoderByType(mime);
        printf("codec       %s %s -> %p\n", want ? "by name" : "by type",
               want ? want : mime, (void *)c);
    }
    if (!c) { printf("RESULT      FAIL codec creation returned NULL\n"); return 3; }

    fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, dw);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, dh);
    /* Declaring a generous max is what the real backend does; keep the same
     * shape so the 0-frame trap is reproduced faithfully. */
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH,  dw > 1920 ? dw : 1920);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT, dh > 1088 ? dh : 1088);
    if (csd0_len) AMediaFormat_setBuffer(fmt, "csd-0", buf + csd0_off, csd0_len);
    if (csd1_len) AMediaFormat_setBuffer(fmt, "csd-1", buf + csd1_off, csd1_len);

    printf("calling     AMediaCodec_configure(%dx%d)\n", dw, dh);
    st = AMediaCodec_configure(c, fmt, NULL, NULL, 0);
    printf("configure   status %d\n", (int)st);
    if (st != AMEDIA_OK) { printf("RESULT      FAIL configure\n"); AMediaCodec_delete(c); return 3; }
    printf("calling     AMediaCodec_start()\n");
    st = AMediaCodec_start(c);
    printf("start       status %d\n", (int)st);
    if (st != AMEDIA_OK) { AMediaCodec_stop(c); AMediaCodec_delete(c); printf("RESULT      FAIL start\n"); return 3; }

    /* ---- feed every VCL unit, one buffer each ---------------------------- */
    for (size_t i = 0; i < cnt; i++) {
        ssize_t ib;
        uint8_t *dst;
        size_t cap = 0;
        if (v[i].type != 1 && v[i].type != 5) continue;
        ib = AMediaCodec_dequeueInputBuffer(c, 10000);
        if (ib < 0) {
            /* Input exhausted is BACKPRESSURE, not an error: drain, then retry
             * once.  Retrying without draining deadlocks on Qualcomm. */
            AMediaCodecBufferInfo bi;
            ssize_t ob = AMediaCodec_dequeueOutputBuffer(c, &bi, 20000);
            if (ob >= 0) { n_out++; AMediaCodec_releaseOutputBuffer(c, (size_t)ob, false); }
            ib = AMediaCodec_dequeueInputBuffer(c, 20000);
            if (ib < 0) { printf("feed        dropped unit %zu (no input buffer)\n", i); continue; }
        }
        dst = AMediaCodec_getInputBuffer(c, (size_t)ib, &cap);
        if (!dst || cap < v[i].len) { printf("feed        unit %zu too big (%zu > %zu)\n", i, v[i].len, cap); continue; }
        memcpy(dst, buf + v[i].off, v[i].len);
        AMediaCodec_queueInputBuffer(c, (size_t)ib, 0, v[i].len, (uint64_t)i * 33333, 0);
    }

    /* EOS */
    {
        ssize_t ib = AMediaCodec_dequeueInputBuffer(c, 40000);
        if (ib >= 0)
            AMediaCodec_queueInputBuffer(c, (size_t)ib, 0, 0, 0,
                                         AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    }

    /* ---- drain ----------------------------------------------------------- */
    for (int guard = 0; guard < 4000; guard++) {
        AMediaCodecBufferInfo bi;
        ssize_t ob = AMediaCodec_dequeueOutputBuffer(c, &bi, 5000);
        if (ob == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *of = AMediaCodec_getOutputFormat(c);
            printf("output format changed:\n");
            if (of) { dump_geometry(of); AMediaFormat_delete(of); }
        } else if (ob == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            /* deprecated, ignore */
        } else if (ob == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            if (n_eos) break;
        } else if (ob >= 0) {
            n_out++;
            if (bi.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) n_eos = 1;
            AMediaCodec_releaseOutputBuffer(c, (size_t)ob, false);
            if (n_eos) break;
        } else {
            break;
        }
    }

    printf("frames      %zu produced (%zu submitted, eos=%zu)\n", n_out, n_in, n_eos);
    AMediaCodec_stop(c);
    AMediaCodec_delete(c);
    AMediaFormat_delete(fmt);

    /* The whole point: a 0-frame result must never read as success. */
    if (n_out == 0) { printf("RESULT      ZERO FRAMES (silent failure)\n"); return 1; }
    printf("RESULT      PASS %zu frames\n", n_out);
    return 0;
}
