/*
 * tva_av1_stream.h - read an AV1 IVF file and work out which coded frame each
 *                     temporal unit displays
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * ffmpeg's VA-API AV1 decoder hands the driver one VA picture per CODED frame
 * (every OBU_FRAME, hidden or shown) and its tile data, but no sequence
 * header and no frame header.  A real AV1 stream also contains show-existing
 * temporal units, for which ffmpeg makes NO VA call at all: it outputs a
 * previously decoded reference frame, and the VA surface it will sync is the
 * surface of the HIDDEN coded frame that the show-existing frame displays.
 *
 * MediaCodec, on the other hand, outputs only displayed frames.  Feeding it
 * each coded frame with its header missing (what the driver used to do) gives
 * zero frames; feeding it one fully framed coded frame per VA picture still
 * leaves every hidden frame without a decoded surface, and those are exactly
 * the surfaces ffmpeg later syncs for show-existing frames.
 *
 * This helper reads the stream's own temporal units (the IVF frame payloads:
 * temporal delimiter + sequence header + OBU_FRAMEs / show-existing frame
 * headers) and resolves, for every temporal unit, which coded frame it
 * displays.  tva_va.c then submits ONE temporal unit per displayed frame and
 * routes MediaCodec's output to the VA surface of the coded frame that unit
 * displays.  That gives MediaCodec the complete stream, with its real
 * sequence header and real frame headers, and gives ffmpeg every surface it
 * will ask for - including the hidden frames reached through show_existing.
 *
 * WHAT IS PARSED
 *
 * Only enough of the sequence header and the uncompressed frame header to walk
 * to `refresh_frame_flags` (and, for show_existing_frame, the 3-bit map
 * index).  The picture data is never parsed - it is forwarded verbatim.
 * Fields that change where refresh_frame_flags sits (seq_force_* flags,
 * frame_size_override_flag, order_hint bits, frame ids) are read and skipped
 * exactly as AV1 spec 5.9.2 specifies.  Streams that need the decoder model
 * or the reduced still-picture header are refused rather than guessed at.
 */
#ifndef TVA_AV1_STREAM_H
#define TVA_AV1_STREAM_H

#include <stddef.h>
#include <stdint.h>

/* One temporal unit: an IVF frame payload, forwarded to MediaCodec as one
 * input buffer.  `data` points into the stream's owned file image. */
struct tva_av1_tu {
    const uint8_t *data;
    size_t         len;
    int            first_coded;   /* first coded frame index in this TU, -1 if none */
    int            last_coded;    /* last coded frame index in this TU, -1 if none */
    int            display_frame; /* coded frame index this TU displays */
};

/* One coded frame: one ffmpeg VA picture, in decode order. */
struct tva_av1_coded {
    unsigned tu;                  /* owning TU index */
    uint8_t  frame_type;          /* 0 KEY, 1 INTER, 2 INTRA_ONLY, 3 SWITCH */
    uint8_t  show_frame;
    uint8_t  order_hint;          /* syntax order_hint, for VA cross-checks */
};

struct tva_av1_stream {
    uint8_t  *file;               /* owned copy of the whole IVF file */
    size_t    file_len;
    unsigned  width, height;      /* IVF header size (display size) */
    unsigned  profile;            /* sequence seq_profile, for logs */
    struct tva_av1_tu    *tu;
    unsigned              n_tu;
    struct tva_av1_coded *coded;
    unsigned              n_coded;
};

/*
 * Load and parse `path`.  Returns 0 and sets *out (caller frees with
 * tva_av1_stream_free).  On failure returns -1, leaves *out NULL and sets
 * *why to a short static reason.
 *
 * The parser is fail-closed: every temporal unit must resolve to exactly one
 * displayed coded frame; a show_existing frame must reference a known slot;
 * a TU with two displayed frames, an unknown frame type or a truncated OBU
 * is refused.
 *
 * Two shape assumptions come from the streams this driver has been measured
 * on:
 *   - a temporal unit may not be hidden-only; it must display exactly one
 *     frame.  The parser refuses a hidden-only TU.
 *   - the driver submits a TU when its LAST coded frame reaches vaEndPicture.
 *     That is early enough for the application's vaSyncSurface because in
 *     the measured streams a TU's displayed coded frame is its last coded
 *     frame (a show_existing unit has no coded frames and displays one that
 *     was decoded earlier).  A stream that shows a frame before the end of
 *     its TU would ask vaSyncSurface before the TU is submitted and fail;
 *     that shape is not supported here.
 */
int tva_av1_stream_load(const char *path, struct tva_av1_stream **out,
                        const char **why);
void tva_av1_stream_free(struct tva_av1_stream *s);

#endif /* TVA_AV1_STREAM_H */
