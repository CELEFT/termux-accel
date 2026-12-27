/*
 * tva_av1_stream.c - read an AV1 IVF file and work out which coded frame each
 *                     temporal unit displays
 *
 * SPDX-License-Identifier: MIT
 *
 * See tva_av1_stream.h for why the driver needs this and what it does with
 * the answer.  This file only parses: the IVF framing, enough of the sequence
 * header to know where the frame-header fields live, the first few fields of
 * each uncompressed frame header (up to refresh_frame_flags, or the 3-bit map
 * index for show_existing_frame), and the reference-slot bookkeeping that
 * turns refresh_frame_flags into "which coded frame does this TU display".
 *
 * The picture data is never looked at; the TU payload is forwarded unmodified.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tva_av1_stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- bit reader */
struct br {
    const uint8_t *p;
    size_t         nbits;
    size_t         pos;
    int            err;
};

static unsigned br_bits(struct br *b, unsigned n)
{
    unsigned v = 0;
    if (n > 32 || b->pos + (size_t)n > b->nbits) {
        b->err = 1;
        return 0;
    }
    while (n--) {
        v = (v << 1) |
            ((unsigned)(b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1u);
        b->pos++;
    }
    return v;
}

/* uvlc() - AV1 spec 4.10.3.  We only ever skip the value, never use it. */
static int br_uvlc(struct br *b, uint32_t *out)
{
    unsigned lz = 0;
    for (;;) {
        unsigned bit;
        if (b->err) return -1;
        bit = br_bits(b, 1);
        if (b->err) return -1;
        if (bit) break;
        if (++lz >= 32) return -1;
    }
    {
        uint32_t v = (1u << lz) - 1u;
        v += br_bits(b, lz);
        if (b->err) return -1;
        *out = v;
    }
    return 0;
}

/* ----------------------------------------------- sequence header (enough) */
struct av1_seq {
    int      have;
    unsigned profile;
    unsigned order_hint_bits;  /* 0 when enable_order_hint is 0 */
    unsigned frame_id_len;     /* 0 when frame_id_numbers_present_flag is 0 */
    unsigned force_sct;        /* 0, 1 or 2 (SELECT) */
    unsigned force_imv;        /* 0, 1 or 2 (SELECT) */
};

/*
 * Parse only the front of sequence_header_obu() (AV1 spec 5.5.1): through
 * order_hint_bits_minus_1.  Everything after that affects pictures, not the
 * position of refresh_frame_flags, and is deliberately not parsed.
 */
static int parse_seq(struct br *b, struct av1_seq *sq, const char **why)
{
    struct av1_seq n;
    unsigned timing, dec_model = 0, iddp, opcnt, i;

    memset(&n, 0, sizeof n);

    n.profile = br_bits(b, 3);
    (void)br_bits(b, 1);                       /* still_picture */
    if (br_bits(b, 1)) {                       /* reduced_still_picture_header */
        if (b->err) { *why = "seq_header_short"; return -1; }
        *why = "seq_reduced";
        return -1;
    }
    if (b->err) { *why = "seq_header_short"; return -1; }
    if (n.profile > 2) { *why = "seq_bad_profile"; return -1; }

    timing = br_bits(b, 1);
    if (b->err) { *why = "seq_header_short"; return -1; }
    if (timing) {
        uint32_t ticks;
        (void)br_bits(b, 32);                  /* num_units_in_display_tick */
        (void)br_bits(b, 32);                  /* time_scale */
        if (br_bits(b, 1)) {                   /* equal_picture_interval */
            if (br_uvlc(b, &ticks) < 0) {
                *why = "seq_header_short";
                return -1;
            }
        }
        dec_model = br_bits(b, 1);
        if (b->err) { *why = "seq_header_short"; return -1; }
        if (dec_model) {
            /* decoder_model_info() changes the frame header (frame
             * presentation time / buffer removal time).  Not implemented. */
            *why = "seq_decoder_model";
            return -1;
        }
    }

    iddp = br_bits(b, 1);                      /* initial_display_delay_present */
    opcnt = br_bits(b, 5);                     /* operating_points_cnt_minus_1 */
    if (b->err) { *why = "seq_header_short"; return -1; }
    for (i = 0; i <= opcnt; i++) {
        unsigned level;
        (void)br_bits(b, 12);                  /* operating_point_idc */
        level = br_bits(b, 5);                 /* seq_level_idx */
        if (level > 7)
            (void)br_bits(b, 1);               /* seq_tier */
        if (iddp) {
            if (br_bits(b, 1))                 /* initial_display_delay_present_for_this_op */
                (void)br_bits(b, 4);           /* initial_display_delay_minus_1 */
        }
        if (b->err) { *why = "seq_header_short"; return -1; }
    }

    {
        unsigned wb = br_bits(b, 4);           /* frame_width_bits_minus_1 */
        unsigned hb = br_bits(b, 4);           /* frame_height_bits_minus_1 */
        (void)br_bits(b, wb + 1);              /* max_frame_width_minus_1 */
        (void)br_bits(b, hb + 1);              /* max_frame_height_minus_1 */
    }
    if (br_bits(b, 1)) {                       /* frame_id_numbers_present_flag */
        unsigned delta = br_bits(b, 4);        /* delta_frame_id_length_minus_2 */
        unsigned add   = br_bits(b, 3);        /* additional_frame_id_length_minus_1 */
        n.frame_id_len = add + delta + 3;
    }
    (void)br_bits(b, 1);                       /* use_128x128_superblock */
    (void)br_bits(b, 1);                       /* enable_filter_intra */
    (void)br_bits(b, 1);                       /* enable_intra_edge_filter */

    (void)br_bits(b, 1);                       /* enable_interintra_compound */
    (void)br_bits(b, 1);                       /* enable_masked_compound */
    (void)br_bits(b, 1);                       /* enable_warped_motion */
    (void)br_bits(b, 1);                       /* enable_dual_filter */
    {
        unsigned order_hint = br_bits(b, 1);   /* enable_order_hint */
        if (order_hint) {
            (void)br_bits(b, 1);               /* enable_jnt_comp */
            (void)br_bits(b, 1);               /* enable_ref_frame_mvs */
        }
        if (br_bits(b, 1))                     /* seq_choose_screen_content_tools */
            n.force_sct = 2;
        else
            n.force_sct = br_bits(b, 1);
        if (n.force_sct > 0) {
            if (br_bits(b, 1))                 /* seq_choose_integer_mv */
                n.force_imv = 2;
            else
                n.force_imv = br_bits(b, 1);
        } else {
            n.force_imv = 2;
        }
        if (order_hint)
            n.order_hint_bits = br_bits(b, 3) + 1; /* order_hint_bits_minus_1 */
    }
    if (b->err) { *why = "seq_header_short"; return -1; }

    n.have = 1;
    *sq = n;
    return 0;
}

/* ------------------------------------- uncompressed frame header (enough) */
struct av1_fh {
    int      show_existing;
    unsigned show_idx;      /* frame_to_show_map_idx */
    unsigned frame_type;    /* 0 KEY, 1 INTER, 2 INTRA_ONLY, 3 SWITCH */
    unsigned show_frame;
    unsigned order_hint;
    unsigned refresh;       /* refresh_frame_flags, 0..255 */
};

/*
 * Stops right after refresh_frame_flags (coded frame) or frame_to_show_map_idx
 * (show_existing).  Fields before those are read/skipped in spec order.
 */
static int parse_fh(struct br *b, const struct av1_seq *sq, struct av1_fh *o,
                    const char **why)
{
    unsigned ft, show, er, allow_sct, refresh, oh = 0, fso;
    int intra;

    memset(o, 0, sizeof *o);
    if (!sq->have) { *why = "frame_before_sequence"; return -1; }

    if (br_bits(b, 1)) {                       /* show_existing_frame */
        o->show_existing = 1;
        o->show_idx = br_bits(b, 3);
        if (b->err) { *why = "frame_header_short"; return -1; }
        return 0;
    }
    if (b->err) { *why = "frame_header_short"; return -1; }

    ft = br_bits(b, 2);
    show = br_bits(b, 1);
    if (b->err) { *why = "frame_header_short"; return -1; }
    if (!show)
        (void)br_bits(b, 1);                   /* showable_frame */

    if (ft == 3 || (ft == 0 && show))
        er = 1;
    else
        er = br_bits(b, 1);

    (void)br_bits(b, 1);                       /* disable_cdf_update */

    if (sq->force_sct == 2)
        allow_sct = br_bits(b, 1);
    else
        allow_sct = sq->force_sct;
    if (allow_sct && sq->force_imv == 2)
        (void)br_bits(b, 1);                   /* force_integer_mv */

    if (sq->frame_id_len)
        (void)br_bits(b, sq->frame_id_len);    /* current_frame_id */

    if (ft == 3)
        fso = 1;                               /* inferred frame_size_override */
    else
        fso = br_bits(b, 1);
    (void)fso;

    if (sq->order_hint_bits)
        oh = br_bits(b, sq->order_hint_bits);

    intra = (ft == 0 || ft == 2);
    if (!(intra || er))
        (void)br_bits(b, 3);                   /* primary_ref_frame */

    if (ft == 3 || (ft == 0 && show))
        refresh = 0xff;
    else
        refresh = br_bits(b, 8);

    if (b->err) { *why = "frame_header_short"; return -1; }
    o->frame_type = ft;
    o->show_frame = show;
    o->order_hint = oh;
    o->refresh = refresh;
    return 0;
}

/* ----------------------------------------------------------- TU parser */
struct parse_ctx {
    struct tva_av1_stream *s;
    struct av1_seq         seq;
    int                    slot_frame[8];   /* coded frame index held, -1 empty */
    uint8_t                slot_type[8];    /* its frame_type */
    unsigned               tu_cap;
    unsigned               coded_cap;
};

static int grow_tu(struct parse_ctx *pc, const char **why)
{
    struct tva_av1_stream *s = pc->s;
    if (s->n_tu < pc->tu_cap)
        return 0;
    unsigned nc = pc->tu_cap ? pc->tu_cap * 2 : 64;
    struct tva_av1_tu *nt = realloc(s->tu, (size_t)nc * sizeof(*nt));
    if (!nt) { *why = "alloc_failed"; return -1; }
    s->tu = nt;
    pc->tu_cap = nc;
    return 0;
}

static int grow_coded(struct parse_ctx *pc, const char **why)
{
    struct tva_av1_stream *s = pc->s;
    if (s->n_coded < pc->coded_cap)
        return 0;
    unsigned nc = pc->coded_cap ? pc->coded_cap * 2 : 64;
    struct tva_av1_coded *nt = realloc(s->coded, (size_t)nc * sizeof(*nt));
    if (!nt) { *why = "alloc_failed"; return -1; }
    s->coded = nt;
    pc->coded_cap = nc;
    return 0;
}

/* A coded frame or a show_existing frame: update the reference slots and
 * record which coded frame (if any) this TU displays. */
static int handle_coded(struct parse_ctx *pc, struct tva_av1_tu *tu,
                        const struct av1_fh *fh, const char **why)
{
    struct tva_av1_stream *s = pc->s;
    unsigned ci, i;

    if (grow_coded(pc, why) < 0)
        return -1;
    ci = s->n_coded;
    s->coded[ci].tu = (unsigned)(tu - s->tu);
    s->coded[ci].frame_type = (uint8_t)fh->frame_type;
    s->coded[ci].show_frame = (uint8_t)fh->show_frame;
    s->coded[ci].order_hint = (uint8_t)fh->order_hint;
    s->n_coded = ci + 1;

    if (tu->first_coded < 0)
        tu->first_coded = (int)ci;
    tu->last_coded = (int)ci;
    for (i = 0; i < 8; i++)
        if (fh->refresh & (1u << i)) {
            pc->slot_frame[i] = (int)ci;
            pc->slot_type[i] = (uint8_t)fh->frame_type;
        }
    if (fh->show_frame) {
        if (tu->display_frame >= 0) {
            *why = "multiple_displayed_frames_in_tu";
            return -1;
        }
        tu->display_frame = (int)ci;
    }
    return 0;
}

static int handle_show_existing(struct parse_ctx *pc, struct tva_av1_tu *tu,
                                unsigned idx, const char **why)
{
    int target;
    uint8_t type;
    unsigned i;

    if (idx >= 8) { *why = "show_existing_bad_slot"; return -1; }
    target = pc->slot_frame[idx];
    if (target < 0) { *why = "show_existing_unknown_slot"; return -1; }
    type = pc->slot_type[idx];
    /* AV1 spec 7.20: a show_existing of a KEY frame sets refresh_frame_flags
     * to all_frames and refreshes every slot with that key frame. */
    if (type == 0)
        for (i = 0; i < 8; i++) {
            pc->slot_frame[i] = target;
            pc->slot_type[i] = 0;
        }
    if (tu->display_frame >= 0) {
        *why = "multiple_displayed_frames_in_tu";
        return -1;
    }
    tu->display_frame = target;
    return 0;
}

static int parse_tu(struct parse_ctx *pc, const uint8_t *p, size_t n,
                    unsigned tu_idx, const char **why)
{
    struct tva_av1_stream *s = pc->s;
    struct tva_av1_tu *tu;
    const uint8_t *q = p, *end = p + n;

    if (grow_tu(pc, why) < 0)
        return -1;
    tu = &s->tu[tu_idx];
    tu->data = p;
    tu->len = n;
    tu->first_coded = -1;
    tu->last_coded = -1;
    tu->display_frame = -1;

    while (q < end) {
        uint8_t hdr = *q++;
        unsigned type, ext, has_size;
        size_t sz;
        const uint8_t *payload, *next;

        if (hdr & 0x80) { *why = "obu_forbidden_bit"; return -1; }
        type = (hdr >> 3) & 0xf;
        ext = (hdr >> 2) & 1;
        has_size = (hdr >> 1) & 1;
        if (ext) {
            if (q >= end) { *why = "obu_truncated"; return -1; }
            q++;                               /* extension header: temporal/spatial id */
        }
        if (has_size) {
            size_t v = 0;
            unsigned shift = 0, k;
            for (k = 0; k < 8; k++) {
                uint8_t b;
                if (q >= end) { *why = "obu_truncated"; return -1; }
                b = *q++;
                v |= (size_t)(b & 0x7f) << shift;
                if (!(b & 0x80))
                    break;
                shift += 7;
            }
            if (k == 8) { *why = "obu_bad_size"; return -1; }
            sz = v;
        } else {
            sz = (size_t)(end - q);
        }
        if (sz > (size_t)(end - q)) { *why = "obu_truncated"; return -1; }
        payload = q;
        next = q + sz;

        switch (type) {
        case 1: {                              /* OBU_SEQUENCE_HEADER */
            struct br br;
            br.p = payload; br.nbits = sz * 8; br.pos = 0; br.err = 0;
            if (parse_seq(&br, &pc->seq, why) < 0)
                return -1;
            break;
        }
        case 2:                                /* OBU_TEMPORAL_DELIMITER */
        case 4:                                /* OBU_TILE_GROUP */
        case 5:                                /* OBU_METADATA */
        case 7:                                /* OBU_REDUNDANT_FRAME_HEADER */
        case 8:                                /* OBU_TILE_LIST */
        case 15:                               /* OBU_PADDING */
            break;
        case 3:                                /* OBU_FRAME_HEADER */
        case 6: {                              /* OBU_FRAME */
            struct br br;
            struct av1_fh fh;
            br.p = payload; br.nbits = sz * 8; br.pos = 0; br.err = 0;
            if (parse_fh(&br, &pc->seq, &fh, why) < 0)
                return -1;
            if (fh.show_existing) {
                if (handle_show_existing(pc, tu, fh.show_idx, why) < 0)
                    return -1;
            } else {
                if (handle_coded(pc, tu, &fh, why) < 0)
                    return -1;
            }
            break;
        }
        default:
            *why = "obu_unknown_type";
            return -1;
        }
        q = next;
    }

    if (tu->display_frame < 0) {
        *why = "tu_without_displayed_frame";
        return -1;
    }
    s->n_tu = tu_idx + 1;
    return 0;
}

/* ------------------------------------------------------------- file read */
static unsigned rd16(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int tva_av1_stream_load(const char *path, struct tva_av1_stream **out,
                        const char **why)
{
    FILE *f = NULL;
    uint8_t *file = NULL;
    long lsz;
    size_t len, pos, hdr_len;
    struct tva_av1_stream *s = NULL;
    struct parse_ctx pc;
    unsigned i;
    int rc = -1;

    if (out) *out = NULL;
    if (why) *why = "bad_args";
    if (!path || !out || !why) return -1;

    f = fopen(path, "rb");
    if (!f) { *why = "ivf_open_failed"; return -1; }
    if (fseek(f, 0, SEEK_END) != 0) { *why = "ivf_read_failed"; goto done; }
    lsz = ftell(f);
    if (lsz < 0) { *why = "ivf_read_failed"; goto done; }
    if (fseek(f, 0, SEEK_SET) != 0) { *why = "ivf_read_failed"; goto done; }
    len = (size_t)lsz;
    file = malloc(len ? len : 1);
    if (!file) { *why = "alloc_failed"; goto done; }
    if (len && fread(file, 1, len, f) != len) {
        *why = "ivf_read_failed";
        goto done;
    }
    fclose(f);
    f = NULL;

    if (len < 32) { *why = "ivf_bad_header"; goto done; }
    if (memcmp(file, "DKIF", 4) != 0) { *why = "ivf_bad_magic"; goto done; }
    hdr_len = rd16(file + 6);
    if (hdr_len < 32 || hdr_len > len) { *why = "ivf_bad_header"; goto done; }
    if (memcmp(file + 8, "AV01", 4) != 0) { *why = "ivf_bad_fourcc"; goto done; }

    s = calloc(1, sizeof(*s));
    if (!s) { *why = "alloc_failed"; goto done; }
    /* The TU pointers must point into the buffer the stream OWNS.  Keeping
     * the temporary read buffer and freeing it here leaves every TU dangling;
     * the allocator only exposes that once it reuses the block, which is how
     * the last frame of a 4K run went missing while the first 59 decoded. */
    s->file = file;
    file = NULL;
    s->file_len = len;
    s->width = rd16(s->file + 12);
    s->height = rd16(s->file + 14);
    if (!s->width || !s->height) { *why = "ivf_bad_header"; goto done; }

    memset(&pc, 0, sizeof pc);
    pc.s = s;
    for (i = 0; i < 8; i++) pc.slot_frame[i] = -1;

    pos = hdr_len;
    while (pos < len) {
        uint32_t fsz;
        if (pos + 12 > len) { *why = "ivf_frame_truncated"; goto done; }
        fsz = rd32(s->file + pos);
        pos += 12;                              /* frame size + 8-byte timestamp */
        if (fsz == 0) { *why = "ivf_empty_frame"; goto done; }
        if ((size_t)fsz > len - pos) { *why = "ivf_frame_truncated"; goto done; }
        if (parse_tu(&pc, s->file + pos, (size_t)fsz, s->n_tu, why) < 0)
            goto done;
        pos += (size_t)fsz;
    }
    if (s->n_tu == 0) { *why = "ivf_no_frames"; goto done; }
    if (s->n_coded == 0) { *why = "no_coded_frames"; goto done; }
    s->profile = pc.seq.profile;

    *out = s;
    s = NULL;
    rc = 0;

done:
    if (f) fclose(f);
    free(file);
    tva_av1_stream_free(s);
    return rc;
}

void tva_av1_stream_free(struct tva_av1_stream *s)
{
    if (!s) return;
    free(s->file);
    free(s->tu);
    free(s->coded);
    free(s);
}
