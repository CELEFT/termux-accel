/* Exact-byte tests for the H.264 PPS builder.
 * The expected PPS comes from the stream in testdata/h264_baseline.h264; it is
 * never written into the builder, only compared against its output. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <va/va.h>

size_t tva_h264_build_sps_pps(const VAPictureParameterBufferH264 *, int, int,
                              VAProfile, uint8_t *, size_t);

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

/* Locate the PPS NAL (type 8) inside the builder output and copy it out. */
static size_t find_pps(const uint8_t *b, size_t n, uint8_t *out, size_t cap)
{
    for (size_t i = 0; i + 4 < n; i++)
        if (b[i] == 0 && b[i+1] == 0 && b[i+2] == 0 && b[i+3] == 1 &&
            i + 4 < n && (b[i+4] & 0x1f) == 8) {
            size_t len = 1;
            while (i + 4 + len < n)
                if (b[i+4+len] == 0 && b[i+5+len] == 0) break; else len++;
            if (len > cap) len = cap;
            memcpy(out, b + i + 4, len);
            return len;
        }
    return 0;
}

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-14s %s%s%s\n", name, ok ? "PASS" : "FAIL",
           detail && *detail ? "  " : "", detail ? detail : "");
    if (!ok) fails++;
}

int main(void)
{
    VAPictureParameterBufferH264 p;
    uint8_t out[512], pps[64];
    size_t n, plen;

    base(&p);
    n = tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, sizeof out);
    plen = n ? find_pps(out, n, pps, sizeof pps) : 0;
    {
        static const uint8_t want[] = {0x68,0xcb,0x83,0xcb,0x20};
        int ok = plen == sizeof want && !memcmp(pps, want, sizeof want);
        char d[160];
        if (ok) snprintf(d, sizeof d, "68cb83cb20");
        else {
            size_t k = 0;
            while (k < plen && k < sizeof want && pps[k] == want[k]) k++;
            snprintf(d, sizeof d, "first diff at %zu: got %02x want %02x",
                     k, k < plen ? pps[k] : 0, k < sizeof want ? want[k] : 0);
        }
        check("PPS-BASELINE", ok, d);
    }

    base(&p);
    n = tva_h264_build_sps_pps(&p, 0, 0, VAProfileH264ConstrainedBaseline, out, sizeof out);
    plen = n ? find_pps(out, n, pps, sizeof pps) : 0;
    check("PPS-L0-0", n > 0 && plen > 0 && pps[1] != 0xcb, "");

    base(&p);
    check("PPS-INVALID-L0-NEG",
          tva_h264_build_sps_pps(&p, -1, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    check("PPS-INVALID-L0-HIGH",
          tva_h264_build_sps_pps(&p, 32, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");
    check("PPS-INVALID-L1-NEG",
          tva_h264_build_sps_pps(&p, 2, -1, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");

    base(&p); p.pic_init_qp_minus26 = 26;
    check("PPS-INVALID-QP",
          tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");

    base(&p); p.chroma_qp_index_offset = 13;
    check("PPS-INVALID-CHROMA",
          tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, sizeof out) == 0, "");

    base(&p);
    check("PPS-BUFFER-SMALL",
          tva_h264_build_sps_pps(&p, 2, 0, VAProfileH264ConstrainedBaseline, out, 8) == 0, "");

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    return fails ? 1 : 0;
}
