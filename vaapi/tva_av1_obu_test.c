/* Exact-byte AV1 sequence header OBU tests.
 *
 * The expected OBU is EXTRACTED FROM THE SAMPLE STREAM at run time and decoded
 * with an independent parser written from AV1 spec 5.5.1.  Nothing is
 * hard-coded: a constant would still pass if the builder and the constant
 * drifted together.  The stream is the ground truth, and the comparison is
 * byte for byte over the whole OBU (header, leb128 size and payload).
 *
 * The reference parser implements the full non-reduced sequence header
 * syntax, including timing info, decoder model info, multiple operating
 * points and every color_config() branch.  That lets it also validate the
 * branches the sample does not exercise: the round-trip cases build a header,
 * parse it back with this parser, check the fields the branch is about, and
 * then rebuild from the parsed fields to prove the bytes are stable.
 *
 * Only the 4K sample is fixed; every expected value below is either read from
 * it or derived from the test's own inputs.  An optional argv[1] selects a
 * different IVF file: the same byte-exact check then runs against that
 * stream's first-frame sequence header.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <va/va.h>

#include "tva_av1_obu.h"

static const char *k_paths[] = {
    "../samples/real_av1_4k_60f.ivf",
    "samples/real_av1_4k_60f.ivf",
};

static int fails;
static void check(const char *name, int ok, const char *detail)
{
    printf("  %-24s %s%s%s\n", name, ok ? "PASS" : "FAIL",
           (detail && *detail) ? "  " : "", detail ? detail : "");
    if (!ok)
        fails++;
}

/* ------------------------------------------------------------ bit reader */
struct br {
    const uint8_t *p;
    size_t         pos;      /* bit position */
    size_t         nbits;
    int            err;
};

static unsigned r_u(struct br *r, unsigned n)
{
    unsigned v = 0;
    while (n--) {
        if (r->pos >= r->nbits) {
            r->err = 1;
            return 0;
        }
        v = (v << 1) |
            ((r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1u);
        r->pos++;
    }
    return v;
}

/* uvlc(), only needed for num_ticks_per_picture_minus_1. */
static uint32_t r_uvlc(struct br *r)
{
    unsigned z = 0;
    while (!r->err) {
        unsigned b = r_u(r, 1);
        if (r->err)
            return 0;
        if (b)
            break;
        if (++z > 31) {
            r->err = 1;
            return 0;
        }
    }
    return ((uint32_t)1 << z) - 1 + r_u(r, z);
}

/* ---------------------------------------------- reference sequence header */
struct op_desc {
    unsigned idc;
    unsigned level;
    unsigned tier;
    unsigned has_model;
    unsigned has_delay;
    unsigned delay_minus_1;
};

struct ref {
    /* OBU framing */
    unsigned obu_forbidden;
    unsigned obu_type;
    unsigned obu_ext;
    unsigned obu_has_size;
    unsigned leb_bytes;
    size_t   payload_len;
    size_t   total_len;

    /* sequence_header_obu() */
    unsigned profile;
    unsigned still;
    unsigned reduced;

    unsigned timing_present;
    uint32_t num_units_in_display_tick;
    uint32_t time_scale;
    unsigned equal_picture_interval;
    uint32_t num_ticks_per_picture_minus_1;
    unsigned decoder_model_info_present;
    unsigned buffer_delay_length_minus_1;
    uint32_t num_units_in_decoding_tick;
    unsigned buffer_removal_time_length_minus_1;
    unsigned frame_presentation_time_length_minus_1;

    unsigned initial_delay_present;
    unsigned op_cnt_minus_1;
    struct op_desc op[32];

    unsigned w_bits_minus_1;
    unsigned h_bits_minus_1;
    unsigned max_w_minus_1;
    unsigned max_h_minus_1;

    unsigned frame_ids;
    unsigned delta_id_minus_2;
    unsigned add_id_minus_1;

    unsigned wide_sb;
    unsigned filter_intra;
    unsigned intra_edge;
    unsigned interintra;
    unsigned masked;
    unsigned warped;
    unsigned dual_filter;
    unsigned order_hint;
    unsigned jnt_comp;
    unsigned ref_mvs;
    unsigned choose_sct;
    unsigned force_sct;
    unsigned choose_imv;
    unsigned force_imv;
    unsigned order_hint_bits_minus_1;
    unsigned superres;
    unsigned cdef;
    unsigned restoration;

    /* color_config() */
    unsigned high_bitdepth;
    unsigned twelve_bit;
    unsigned bit_depth;
    unsigned mono;
    unsigned color_desc;
    unsigned cp;
    unsigned tc;
    unsigned mc;
    unsigned color_range;
    unsigned sub_x;
    unsigned sub_y;
    unsigned csp;
    unsigned separate_uv;

    unsigned film_grain;
};

/*
 * Parse one complete OBU_SEQUENCE_HEADER, supplied as exactly its own bytes.
 * Returns 0 when the OBU is well formed and its trailing bits are exactly one
 * stop bit followed by zeroes; -1 otherwise.  Reduced headers and headers
 * this builder could never emit are rejected, which keeps the round-trip
 * checks honest.
 */
static int parse_seq_obu(const uint8_t *b, size_t n, struct ref *r)
{
    memset(r, 0, sizeof *r);
    if (n < 3)
        return -1;

    unsigned h = b[0];
    r->obu_forbidden = h >> 7;
    r->obu_type = (h >> 3) & 0xfu;
    r->obu_ext = (h >> 2) & 1u;
    r->obu_has_size = (h >> 1) & 1u;
    unsigned reserved1 = h & 1u;
    if (r->obu_forbidden || r->obu_type != 1 || r->obu_ext ||
        !r->obu_has_size || reserved1)
        return -1;

    /* leb128() */
    size_t i = 1;
    uint32_t sz = 0;
    unsigned shift = 0, groups = 0;
    for (;;) {
        if (i >= n || groups == 4)
            return -1;
        uint8_t byte = b[i++];
        groups++;
        sz |= (uint32_t)(byte & 0x7fu) << shift;
        if (!(byte & 0x80u))
            break;
        shift += 7;
    }
    r->leb_bytes = groups;
    r->payload_len = sz;
    r->total_len = i + sz;
    if (r->payload_len == 0 || r->total_len != n)
        return -1;              /* not a single, exactly-sized OBU */

    struct br br = { b + i, 0, (size_t)sz * 8, 0 };

    r->profile = r_u(&br, 3);
    r->still = r_u(&br, 1);
    r->reduced = r_u(&br, 1);
    if (r->reduced)             /* no builder output is reduced */
        return -1;

    r->timing_present = r_u(&br, 1);
    if (r->timing_present) {
        r->num_units_in_display_tick = r_u(&br, 32);
        r->time_scale = r_u(&br, 32);
        r->equal_picture_interval = r_u(&br, 1);
        if (r->equal_picture_interval)
            r->num_ticks_per_picture_minus_1 = r_uvlc(&br);
        r->decoder_model_info_present = r_u(&br, 1);
        if (r->decoder_model_info_present) {
            r->buffer_delay_length_minus_1 = r_u(&br, 5);
            r->num_units_in_decoding_tick = r_u(&br, 32);
            r->buffer_removal_time_length_minus_1 = r_u(&br, 5);
            r->frame_presentation_time_length_minus_1 = r_u(&br, 5);
        }
    }
    r->initial_delay_present = r_u(&br, 1);
    r->op_cnt_minus_1 = r_u(&br, 5);
    for (unsigned k = 0; k <= r->op_cnt_minus_1 && k < 32; k++) {
        struct op_desc *op = &r->op[k];
        op->idc = r_u(&br, 12);
        op->level = r_u(&br, 5);
        op->tier = op->level > 7 ? r_u(&br, 1) : 0;
        if (r->decoder_model_info_present) {
            op->has_model = r_u(&br, 1);
            if (op->has_model) {
                unsigned nbits = r->buffer_delay_length_minus_1 + 1;
                (void)r_u(&br, nbits);      /* decoder_buffer_delay */
                (void)r_u(&br, nbits);      /* encoder_buffer_delay */
                (void)r_u(&br, 1);          /* low_delay_mode_flag */
            }
        }
        if (r->initial_delay_present) {
            op->has_delay = r_u(&br, 1);
            if (op->has_delay)
                op->delay_minus_1 = r_u(&br, 4);
        }
    }

    r->w_bits_minus_1 = r_u(&br, 4);
    r->h_bits_minus_1 = r_u(&br, 4);
    r->max_w_minus_1 = r_u(&br, r->w_bits_minus_1 + 1);
    r->max_h_minus_1 = r_u(&br, r->h_bits_minus_1 + 1);

    r->frame_ids = r_u(&br, 1);
    if (r->frame_ids) {
        r->delta_id_minus_2 = r_u(&br, 4);
        r->add_id_minus_1 = r_u(&br, 3);
    }

    r->wide_sb = r_u(&br, 1);
    r->filter_intra = r_u(&br, 1);
    r->intra_edge = r_u(&br, 1);

    r->interintra = r_u(&br, 1);
    r->masked = r_u(&br, 1);
    r->warped = r_u(&br, 1);
    r->dual_filter = r_u(&br, 1);
    r->order_hint = r_u(&br, 1);
    if (r->order_hint) {
        r->jnt_comp = r_u(&br, 1);
        r->ref_mvs = r_u(&br, 1);
    }
    r->choose_sct = r_u(&br, 1);
    r->force_sct = r->choose_sct ? 2 : r_u(&br, 1);
    if (r->force_sct > 0) {
        r->choose_imv = r_u(&br, 1);
        r->force_imv = r->choose_imv ? 2 : r_u(&br, 1);
    } else {
        r->force_imv = 2;
    }
    if (r->order_hint)
        r->order_hint_bits_minus_1 = r_u(&br, 3);

    r->superres = r_u(&br, 1);
    r->cdef = r_u(&br, 1);
    r->restoration = r_u(&br, 1);

    /* color_config() */
    r->high_bitdepth = r_u(&br, 1);
    if (r->profile == 2 && r->high_bitdepth) {
        r->twelve_bit = r_u(&br, 1);
        r->bit_depth = r->twelve_bit ? 12 : 10;
    } else {
        r->bit_depth = r->high_bitdepth ? 10 : 8;
    }
    r->mono = (r->profile == 1) ? 0 : r_u(&br, 1);
    r->color_desc = r_u(&br, 1);
    if (r->color_desc) {
        r->cp = r_u(&br, 8);
        r->tc = r_u(&br, 8);
        r->mc = r_u(&br, 8);
    } else {
        r->cp = r->tc = r->mc = 2;
    }

    if (r->mono) {
        r->color_range = r_u(&br, 1);
        r->sub_x = 1;
        r->sub_y = 1;
        r->csp = 0;
        r->separate_uv = 0;
    } else {
        int special = r->cp == 1 && r->tc == 13 && r->mc == 0;
        if (special) {
            r->color_range = 1;
            r->sub_x = 0;
            r->sub_y = 0;
        } else {
            r->color_range = r_u(&br, 1);
            if (r->profile == 0) {
                r->sub_x = 1;
                r->sub_y = 1;
            } else if (r->profile == 1) {
                r->sub_x = 0;
                r->sub_y = 0;
            } else if (r->bit_depth == 12) {
                r->sub_x = r_u(&br, 1);
                r->sub_y = r->sub_x ? r_u(&br, 1) : 0;
            } else {
                r->sub_x = 1;
                r->sub_y = 0;
            }
            if (r->sub_x && r->sub_y)
                r->csp = r_u(&br, 2);
        }
        r->separate_uv = r_u(&br, 1);
    }

    r->film_grain = r_u(&br, 1);

    if (br.err)
        return -1;

    /* trailing_bits(): exactly one stop bit then zeroes, and no whole
     * unmapped byte. */
    size_t remaining = br.nbits - br.pos;
    if (remaining < 1 || remaining > 8)
        return -1;
    if (r_u(&br, 1) != 1)
        return -1;
    while (br.pos < br.nbits)
        if (r_u(&br, 1) != 0)
            return -1;
    return br.err ? -1 : 0;
}

/* --------------------------------------- VA-API picture buffer from fields */
static void pic_from_ref(VADecPictureParameterBufferAV1 *p, const struct ref *r)
{
    memset(p, 0, sizeof *p);
    p->profile = (uint8_t)r->profile;
    p->order_hint_bits_minus_1 =
        (uint8_t)(r->order_hint ? r->order_hint_bits_minus_1 : 0);
    p->bit_depth_idx = r->bit_depth == 8 ? 0 : (r->bit_depth == 10 ? 1 : 2);
    p->matrix_coefficients = (uint8_t)r->mc;
    p->frame_width_minus1 = (uint16_t)r->max_w_minus_1;
    p->frame_height_minus1 = (uint16_t)r->max_h_minus_1;

    p->seq_info_fields.fields.still_picture = r->still;
    p->seq_info_fields.fields.use_128x128_superblock = r->wide_sb;
    p->seq_info_fields.fields.enable_filter_intra = r->filter_intra;
    p->seq_info_fields.fields.enable_intra_edge_filter = r->intra_edge;
    p->seq_info_fields.fields.enable_interintra_compound = r->interintra;
    p->seq_info_fields.fields.enable_masked_compound = r->masked;
    p->seq_info_fields.fields.enable_dual_filter = r->dual_filter;
    p->seq_info_fields.fields.enable_order_hint = r->order_hint;
    p->seq_info_fields.fields.enable_jnt_comp = r->jnt_comp;
    p->seq_info_fields.fields.enable_cdef = r->cdef;
    p->seq_info_fields.fields.mono_chrome = r->mono;
    p->seq_info_fields.fields.color_range = r->color_range;
    p->seq_info_fields.fields.subsampling_x = r->sub_x;
    p->seq_info_fields.fields.subsampling_y = r->sub_y;
    p->seq_info_fields.fields.film_grain_params_present = r->film_grain;
    /* chroma_sample_position is deprecated and only one bit wide in
     * va_dec_av1.h, so it is deliberately not used here; the builder takes
     * the 2-bit value from tva_av1_seq_extras. */
}

static void extras_from_ref(tva_av1_seq_extras *x, const struct ref *r)
{
    memset(x, 0, sizeof *x);
    x->seq_level_idx = (uint8_t)r->op[0].level;
    x->seq_tier = (uint8_t)r->op[0].tier;
    x->enable_superres = r->superres;
    x->enable_restoration = r->restoration;
    x->enable_warped_motion = r->warped;
    x->enable_ref_frame_mvs = r->ref_mvs;
    x->seq_force_screen_content_tools = (uint8_t)r->force_sct;
    x->seq_force_integer_mv = (uint8_t)r->force_imv;
    x->frame_id_numbers_present_flag = r->frame_ids;
    x->delta_frame_id_length_minus_2 = (uint8_t)r->delta_id_minus_2;
    x->additional_frame_id_length_minus_1 = (uint8_t)r->add_id_minus_1;
    x->color_description_present_flag = r->color_desc;
    x->color_primaries = (uint8_t)r->cp;
    x->transfer_characteristics = (uint8_t)r->tc;
    x->chroma_sample_position = (uint8_t)r->csp;
    x->separate_uv_delta_q = r->separate_uv;
}

/* ------------------------------------------------------- stream plumbing */
static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len = got;
    return buf;
}

/* First frame payload of an IVF file (32-byte file header, 12-byte frame
 * headers; the sample is AV01, which is a bare OBU stream). */
static int ivf_first_frame(const uint8_t *b, size_t n,
                           const uint8_t **frame, size_t *flen)
{
    if (n < 32 + 12)
        return -1;
    if (memcmp(b, "DKIF", 4) != 0 || memcmp(b + 8, "AV01", 4) != 0)
        return -1;
    unsigned hdr = (unsigned)b[6] | ((unsigned)b[7] << 8);
    if (hdr != 32)
        return -1;
    uint32_t sz = (uint32_t)b[32] | ((uint32_t)b[33] << 8) |
                  ((uint32_t)b[34] << 16) | ((uint32_t)b[35] << 24);
    if (sz == 0 || (size_t)hdr + 12 + sz > n)
        return -1;
    *frame = b + hdr + 12;
    *flen = sz;
    return 0;
}

/* Walk the OBU stream and return the first sequence header OBU, exactly as
 * framed (header + size field + payload). */
static int find_seq_obu(const uint8_t *b, size_t n,
                        const uint8_t **obu, size_t *olen)
{
    size_t i = 0;
    while (i < n) {
        size_t start = i;
        unsigned h = b[i++];
        if (h >> 7)
            return -1;
        unsigned type = (h >> 3) & 0xfu;
        unsigned ext = (h >> 2) & 1u;
        unsigned has = (h >> 1) & 1u;
        if (ext) {
            if (i >= n)
                return -1;
            i++;
        }
        uint32_t sz;
        if (has) {
            sz = 0;
            unsigned shift = 0, groups = 0;
            for (;;) {
                if (i >= n || groups == 4)
                    return -1;
                uint8_t byte = b[i++];
                groups++;
                sz |= (uint32_t)(byte & 0x7fu) << shift;
                if (!(byte & 0x80u))
                    break;
                shift += 7;
            }
        } else {
            sz = (uint32_t)(n - i);
        }
        if ((size_t)sz > n - i)
            return -1;
        if (type == 1) {
            *obu = b + start;
            *olen = i - start + sz;
            return 0;
        }
        i += sz;
    }
    return -1;
}

/* ------------------------------------------------------- builder plumbing */
static int build_parse(const VADecPictureParameterBufferAV1 *p,
                       const tva_av1_seq_extras *x,
                       uint8_t *out, size_t cap, size_t *n_out,
                       struct ref *r)
{
    size_t n = tva_av1_build_seq_header(p, x, out, cap);
    *n_out = 0;
    memset(r, 0, sizeof *r);
    if (!n || n > cap)
        return -1;
    if (parse_seq_obu(out, n, r) != 0)
        return -1;
    *n_out = n;
    return 0;
}

/* Parse -> picture buffer/extras -> build must reproduce the same bytes. */
static int rebuild_matches(const uint8_t *bytes, size_t n, const struct ref *r)
{
    VADecPictureParameterBufferAV1 p;
    tva_av1_seq_extras x;
    uint8_t out[TVA_AV1_SEQ_HEADER_MAX];
    struct ref again;
    size_t n2;
    pic_from_ref(&p, r);
    extras_from_ref(&x, r);
    if (build_parse(&p, &x, out, sizeof out, &n2, &again) != 0)
        return 0;
    return n2 == n && memcmp(out, bytes, n) == 0;
}

static size_t first_diff(const uint8_t *a, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return i;
    return n;
}

/* -------------------------------------------------------------- fixtures */
static void pic_init(VADecPictureParameterBufferAV1 *p)
{
    memset(p, 0, sizeof *p);
    p->profile = 0;                 /* Main, 8 bit, 4:2:0 */
    p->bit_depth_idx = 0;
    p->matrix_coefficients = 6;
    p->frame_width_minus1 = 1919;   /* 1920x1080 */
    p->frame_height_minus1 = 1079;
    p->order_hint_bits_minus_1 = 7;
    p->seq_info_fields.fields.enable_filter_intra = 1;
    p->seq_info_fields.fields.enable_intra_edge_filter = 1;
    p->seq_info_fields.fields.enable_order_hint = 1;
    p->seq_info_fields.fields.enable_cdef = 1;
    p->seq_info_fields.fields.subsampling_x = 1;
    p->seq_info_fields.fields.subsampling_y = 1;
}

static void extras_init(tva_av1_seq_extras *x)
{
    memset(x, 0, sizeof *x);
    x->seq_level_idx = 12;          /* level 5.2, tier 0 */
    x->seq_tier = 0;
    x->seq_force_screen_content_tools = 2;  /* SELECT_*: frame header decides */
    x->seq_force_integer_mv = 2;
    x->color_description_present_flag = 1;
    x->color_primaries = 5;
    x->transfer_characteristics = 1;
    x->chroma_sample_position = 0;
}

/* --------------------------------------------------------------- main --- */
int main(int argc, char **argv)
{
    uint8_t *file = NULL;
    size_t file_len = 0;
    if (argc > 1)
        file = read_file(argv[1], &file_len);
    for (size_t k = 0; !file && k < sizeof k_paths / sizeof *k_paths; k++)
        file = read_file(k_paths[k], &file_len);
    if (!file) {
        printf("  cannot open samples/real_av1_4k_60f.ivf\n"
               "  RESULT: FAIL\n");
        return 1;
    }

    const uint8_t *frame = NULL;
    size_t frame_len = 0;
    int ivf_ok = ivf_first_frame(file, file_len, &frame, &frame_len) == 0;
    check("SAMPLE-IS-IVF-AV01", ivf_ok, ivf_ok ? "" : "bad IVF header");
    if (!ivf_ok) {
        printf("\n  RESULT: FAIL\n");
        return 1;
    }

    const uint8_t *seq_obu = NULL;
    size_t seq_len = 0;
    int found = find_seq_obu(frame, frame_len, &seq_obu, &seq_len) == 0;
    check("SAMPLE-HAS-SEQ-OBU", found, found ? "" : "no OBU_SEQUENCE_HEADER");
    if (!found) {
        printf("\n  RESULT: FAIL\n");
        return 1;
    }

    struct ref stream;
    int parsed = parse_seq_obu(seq_obu, seq_len, &stream) == 0;
    {
        char d[160];
        if (parsed)
            snprintf(d, sizeof d,
                     "%zu-byte OBU, %zu-byte payload, profile %u, %u-bit, "
                     "%ux%u, level %u",
                     seq_len, stream.payload_len, stream.profile,
                     stream.bit_depth, stream.max_w_minus_1 + 1,
                     stream.max_h_minus_1 + 1, stream.op[0].level);
        else
            snprintf(d, sizeof d, "%zu-byte OBU did not parse", seq_len);
        check("STREAM-SEQ-PARSES", parsed, d);
    }
    if (!parsed) {
        printf("\n  RESULT: FAIL\n");
        return 1;
    }

    /* The sample uses the fields this builder models, including the ones it
     * deliberately omits; state that instead of silently tolerating them. */
    {
        int plain = !stream.timing_present && !stream.initial_delay_present &&
                    !stream.decoder_model_info_present &&
                    stream.op_cnt_minus_1 == 0;
        check("STREAM-NO-OMITTED-FEATURES", plain,
              plain ? "no timing / delay / multi-op: byte compare is total"
                    : "stream signals features the builder omits");
    }

    /* ------------------------------------------------ the byte-exact test */
    VADecPictureParameterBufferAV1 pic;
    tva_av1_seq_extras extras;
    pic_from_ref(&pic, &stream);
    extras_from_ref(&extras, &stream);

    uint8_t built[TVA_AV1_SEQ_HEADER_MAX];
    struct ref built_ref;
    size_t built_len = 0;
    int built_ok = build_parse(&pic, &extras, built, sizeof built,
                               &built_len, &built_ref) == 0;
    check("BUILD-FROM-VA-BUFFER", built_ok, built_ok ? "" : "builder refused");
    if (built_ok) {
        int same = built_len == seq_len &&
                   memcmp(built, seq_obu, seq_len) == 0;
        char d[192];
        if (same) {
            snprintf(d, sizeof d, "%zu bytes identical", built_len);
        } else {
            size_t at = first_diff(built, seq_obu,
                                   built_len < seq_len ? built_len : seq_len);
            snprintf(d, sizeof d,
                     "built=%zu stream=%zu first diff at %zu (built %02x, "
                     "stream %02x)", built_len, seq_len, at,
                     at < built_len ? built[at] : 0,
                     at < seq_len ? seq_obu[at] : 0);
        }
        check("BYTE-EXACT-VS-STREAM", same, d);
        check("OBU-HEADER-IS-SEQ", built_len >= 2 && built[0] == 0x0a &&
              built[1] == built_len - 2, "type=1, has_size=1, len matches");
        check("REBUILD-STABLE", rebuild_matches(built, built_len, &built_ref),
              "parse -> rebuild is identical");
    } else {
        check("BYTE-EXACT-VS-STREAM", 0, "no output to compare");
    }

    /* --------------------------------------------- entry contract / caps */
    uint8_t out[TVA_AV1_SEQ_HEADER_MAX];
    pic_init(&pic);
    extras_init(&extras);
    check("NULL-PIC",
          tva_av1_build_seq_header(NULL, &extras, out, sizeof out) == 0, "");
    check("NULL-EXTRAS",
          tva_av1_build_seq_header(&pic, NULL, out, sizeof out) == 0, "");
    check("NULL-OUT",
          tva_av1_build_seq_header(&pic, &extras, NULL, sizeof out) == 0, "");
    check("CAP-ZERO",
          tva_av1_build_seq_header(&pic, &extras, out, 0) == 0, "");

    size_t need = tva_av1_build_seq_header(&pic, &extras, out, sizeof out);
    {
        char d[64];
        snprintf(d, sizeof d, "needed=%zu max=%d", need, TVA_AV1_SEQ_HEADER_MAX);
        check("SIZE-WITHIN-BOUND", need > 0 && need <= TVA_AV1_SEQ_HEADER_MAX, d);
    }

    {
        uint8_t exact[TVA_AV1_SEQ_HEADER_MAX];
        int ok = need > 0 &&
                 tva_av1_build_seq_header(&pic, &extras, exact, need) == need &&
                 memcmp(exact, out, need) == 0;
        check("CAP-EXACT", ok, "exact capacity succeeds");

        uint8_t guard[TVA_AV1_SEQ_HEADER_MAX];
        memset(guard, 0xA5, sizeof guard);
        size_t r = need > 0
                 ? tva_av1_build_seq_header(&pic, &extras, guard, need - 1)
                 : 1;
        int clean = (r == 0);
        for (size_t k = 0; k < sizeof guard; k++)
            if (guard[k] != 0xA5)
                clean = 0;
        check("CAP-ONE-SHORT", clean, "refused, buffer untouched");
    }

    {
        /* A rejected build must not leave a partial header behind. */
        uint8_t guard[128];
        memset(guard, 0xA5, sizeof guard);
        tva_av1_seq_extras bad = extras;
        bad.seq_level_idx = 32;
        size_t r = tva_av1_build_seq_header(&pic, &bad, guard, sizeof guard);
        int clean = (r == 0);
        for (size_t k = 0; k < sizeof guard; k++)
            if (guard[k] != 0xA5)
                clean = 0;
        check("FAIL-ATOMIC-SENTINEL", clean, "buffer untouched");
    }

    /* -------------------------------------------------- refused inputs --- */
    {
        VADecPictureParameterBufferAV1 p;
        tva_av1_seq_extras x;

        /* All-zero parameter buffer: VA stores width/height minus one, so a
         * zero buffer claims a 1x1 frame.  That is the shape of a missing
         * initialisation, never a real decode. */
        memset(&p, 0, sizeof p);
        extras_init(&x);
        check("ZEROED-PIC",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        pic_init(&p); extras_init(&x);
        p.frame_width_minus1 = 0;
        check("DIM-W-ZERO",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");
        pic_init(&p);
        p.frame_height_minus1 = 0;
        check("DIM-H-ZERO",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        pic_init(&p);
        p.profile = 3;
        check("BAD-PROFILE",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");
        pic_init(&p);
        p.bit_depth_idx = 3;
        check("BAD-BIT-DEPTH",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        pic_init(&p);
        p.bit_depth_idx = 2;            /* 12 bit is profile 2 only */
        check("12BIT-NON-PROFILE2",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        pic_init(&p);
        p.profile = 1;                  /* profile 1 never codes mono */
        p.seq_info_fields.fields.mono_chrome = 1;
        p.seq_info_fields.fields.subsampling_x = 0;
        p.seq_info_fields.fields.subsampling_y = 0;
        check("PROFILE1-MONO",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        pic_init(&p);                   /* profile 0 implies 4:2:0 */
        p.seq_info_fields.fields.subsampling_x = 0;
        p.seq_info_fields.fields.subsampling_y = 0;
        check("PROFILE0-SUBSAMPLING",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        pic_init(&p);
        p.bit_depth_idx = 1;
        check("PROFILE0-10BIT",        /* valid: profile 0 allows 8/10 bit */
              tva_av1_build_seq_header(&p, &x, out, sizeof out) > 0, "");

        pic_init(&p); extras_init(&x);
        x.seq_level_idx = 32;
        check("BAD-LEVEL",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");
        extras_init(&x);
        x.seq_level_idx = 7;
        x.seq_tier = 1;                 /* tier only exists for level > 7 */
        check("TIER-ON-LOW-LEVEL",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.seq_info_fields.fields.still_picture = 1;
        check("STILL-PICTURE",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.seq_info_fields.fields.enable_order_hint = 0;
        x.enable_ref_frame_mvs = 1;
        check("REF-MVS-WITHOUT-OH",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.seq_info_fields.fields.enable_order_hint = 0;
        p.seq_info_fields.fields.enable_jnt_comp = 1;
        check("JNT-COMP-WITHOUT-OH",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.seq_info_fields.fields.mono_chrome = 1;
        x.separate_uv_delta_q = 1;
        check("MONO-SEPARATE-UV",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.matrix_coefficients = 0;      /* MC_IDENTITY requires 4:4:4 */
        check("MC-IDENTITY-SUBSAMPLED",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.profile = 1;
        p.seq_info_fields.fields.subsampling_x = 0;
        p.seq_info_fields.fields.subsampling_y = 0;
        p.matrix_coefficients = 0;
        x.color_primaries = 1;
        x.transfer_characteristics = 13;
        p.seq_info_fields.fields.color_range = 0;   /* forced to 1 by syntax */
        check("SPECIAL-RANGE-MISMATCH",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.profile = 0;                  /* identity case is 4:4:4 */
        p.seq_info_fields.fields.subsampling_x = 0;
        p.seq_info_fields.fields.subsampling_y = 0;
        p.seq_info_fields.fields.color_range = 1;
        p.matrix_coefficients = 0;
        x.color_primaries = 1;
        x.transfer_characteristics = 13;
        check("SPECIAL-WRONG-PROFILE",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        x.seq_force_screen_content_tools = 0;
        x.seq_force_integer_mv = 0;     /* syntax assigns SELECT here */
        check("FORCE-IMV-WITHOUT-SCT",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        x.seq_force_screen_content_tools = 3;
        check("BAD-FORCE-SCT",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        x.frame_id_numbers_present_flag = 1;
        x.delta_frame_id_length_minus_2 = 16;   /* 4-bit field */
        check("FRAME-ID-DELTA-RANGE",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");
        extras_init(&x);
        x.frame_id_numbers_present_flag = 1;
        x.additional_frame_id_length_minus_1 = 8;   /* 3-bit field */
        check("FRAME-ID-ADD-RANGE",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        x.chroma_sample_position = 4;   /* 2-bit field */
        check("CHROMA-POS-RANGE",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        x.color_description_present_flag = 2;
        check("COLOR-DESC-FLAG-RANGE",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.seq_info_fields.fields.reserved = 1;
        check("RESERVED-BITS-SET",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");

        extras_init(&x);
        pic_init(&p);
        p.profile = 2;
        p.bit_depth_idx = 1;            /* profile 2 at 8/10 bit is 4:2:2 */
        p.seq_info_fields.fields.subsampling_x = 0;
        p.seq_info_fields.fields.subsampling_y = 0;
        check("P2-10BIT-NOT-422",
              tva_av1_build_seq_header(&p, &x, out, sizeof out) == 0, "");
    }

    /* ------------------------------------ round-trip branches not in sample */
    {
        VADecPictureParameterBufferAV1 p;
        tva_av1_seq_extras x;
        uint8_t b[TVA_AV1_SEQ_HEADER_MAX];
        struct ref r;
        size_t n;
        char d[128];

        /* Monochrome: color_config() returns before separate_uv_delta_q, and
         * the syntax fixes 4:0:0 (subsampling 1/1, csp unknown). */
        pic_init(&p);
        extras_init(&x);
        p.seq_info_fields.fields.mono_chrome = 1;
        int ok = build_parse(&p, &x, b, sizeof b, &n, &r) == 0;
        ok = ok && r.mono == 1 && r.bit_depth == 8 &&
             r.sub_x == 1 && r.sub_y == 1 && r.separate_uv == 0 &&
             r.csp == 0;
        snprintf(d, sizeof d, "%zu bytes, mono=%u sub=%u%u", n, r.mono,
                 r.sub_x, r.sub_y);
        check("RT-MONO", ok, ok ? d : "build/parse mismatch");
        check("RT-MONO-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* Profile 2, 10 bit: 4:2:2 is implied, no chroma_sample_position. */
        pic_init(&p);
        extras_init(&x);
        p.profile = 2;
        p.bit_depth_idx = 1;
        p.seq_info_fields.fields.subsampling_x = 1;
        p.seq_info_fields.fields.subsampling_y = 0;
        p.matrix_coefficients = 9;
        x.color_primaries = 9;
        x.transfer_characteristics = 16;
        x.separate_uv_delta_q = 1;
        x.chroma_sample_position = 3;   /* not coded: not 4:2:0 */
        ok = build_parse(&p, &x, b, sizeof b, &n, &r) == 0;
        ok = ok && r.bit_depth == 10 && r.twelve_bit == 0 &&
             r.sub_x == 1 && r.sub_y == 0 && r.csp == 0 &&
             r.separate_uv == 1 && r.mc == 9;
        snprintf(d, sizeof d, "%zu bytes, depth=%u sub=%u%u sep=%u", n,
                 r.bit_depth, r.sub_x, r.sub_y, r.separate_uv);
        check("RT-P2-10BIT-422", ok, ok ? d : "build/parse mismatch");
        check("RT-P2-10BIT-422-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* Profile 2, 12 bit, 4:4:4: twelve_bit coded, subsampling 0/0. */
        pic_init(&p);
        extras_init(&x);
        p.profile = 2;
        p.bit_depth_idx = 2;
        p.seq_info_fields.fields.subsampling_x = 0;
        p.seq_info_fields.fields.subsampling_y = 0;
        ok = build_parse(&p, &x, b, sizeof b, &n, &r) == 0;
        ok = ok && r.bit_depth == 12 && r.twelve_bit == 1 &&
             r.sub_x == 0 && r.sub_y == 0;
        snprintf(d, sizeof d, "%zu bytes, depth=%u sub=%u%u", n, r.bit_depth,
                 r.sub_x, r.sub_y);
        check("RT-P2-12BIT-444", ok, ok ? d : "build/parse mismatch");
        check("RT-P2-12BIT-444-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* 4:2:0 with CSP_COLOCATED: proves the 2-bit value survives.  VA-API
         * cannot carry it (deprecated 1-bit field), which is why it is an
         * extra. */
        pic_init(&p);
        extras_init(&x);
        p.profile = 2;
        p.bit_depth_idx = 2;
        p.seq_info_fields.fields.subsampling_x = 1;
        p.seq_info_fields.fields.subsampling_y = 1;
        x.chroma_sample_position = 2;
        ok = build_parse(&p, &x, b, sizeof b, &n, &r) == 0;
        ok = ok && r.sub_x == 1 && r.sub_y == 1 && r.csp == 2;
        snprintf(d, sizeof d, "%zu bytes, csp=%u", n, r.csp);
        check("RT-P2-12BIT-420-CSP2", ok, ok ? d : "build/parse mismatch");
        check("RT-P2-12BIT-420-CSP2-STABLE", ok && rebuild_matches(b, n, &r),
              "");

        /* The special colour case: no color_range/subsampling bits at all. */
        pic_init(&p);
        extras_init(&x);
        p.profile = 1;
        p.seq_info_fields.fields.subsampling_x = 0;
        p.seq_info_fields.fields.subsampling_y = 0;
        p.seq_info_fields.fields.color_range = 1;
        p.matrix_coefficients = 0;
        x.color_primaries = 1;
        x.transfer_characteristics = 13;
        x.separate_uv_delta_q = 1;
        ok = build_parse(&p, &x, b, sizeof b, &n, &r) == 0;
        ok = ok && r.color_desc == 1 && r.cp == 1 && r.tc == 13 &&
             r.mc == 0 && r.color_range == 1 &&
             r.sub_x == 0 && r.sub_y == 0 && r.separate_uv == 1;
        snprintf(d, sizeof d, "%zu bytes, cp/tc/mc=%u/%u/%u", n, r.cp, r.tc,
                 r.mc);
        check("RT-SPECIAL-COLOR-444", ok, ok ? d : "build/parse mismatch");
        check("RT-SPECIAL-COLOR-444-STABLE", ok && rebuild_matches(b, n, &r), "");

        /* Order hint off, frame ids present, forced screen-content tools and
         * forced integer MV: exercises every conditional in that block. */
        pic_init(&p);
        extras_init(&x);
        p.seq_info_fields.fields.enable_order_hint = 0;
        p.seq_info_fields.fields.enable_jnt_comp = 0;
        p.order_hint_bits_minus_1 = 0;
        x.enable_ref_frame_mvs = 0;
        x.frame_id_numbers_present_flag = 1;
        x.delta_frame_id_length_minus_2 = 3;
        x.additional_frame_id_length_minus_1 = 2;
        x.seq_force_screen_content_tools = 1;
        x.seq_force_integer_mv = 0;
        ok = build_parse(&p, &x, b, sizeof b, &n, &r) == 0;
        ok = ok && r.order_hint == 0 && r.frame_ids == 1 &&
             r.delta_id_minus_2 == 3 && r.add_id_minus_1 == 2 &&
             r.choose_sct == 0 && r.force_sct == 1 &&
             r.choose_imv == 0 && r.force_imv == 0;
        snprintf(d, sizeof d,
                 "%zu bytes, ids=%u delta=%u add=%u force=%u/%u", n,
                 r.frame_ids, r.delta_id_minus_2, r.add_id_minus_1,
                 r.force_sct, r.force_imv);
        check("RT-ORDERHINT-OFF-IDS", ok, ok ? d : "build/parse mismatch");
        check("RT-ORDERHINT-OFF-IDS-STABLE", ok && rebuild_matches(b, n, &r),
              "");
    }

    printf("\n  %s\n", fails ? "RESULT: FAIL" : "RESULT: PASS");
    free(file);
    return fails ? 1 : 0;
}
