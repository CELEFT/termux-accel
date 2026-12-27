/*
 * tva_vp8_frame.h - rebuild the VP8 uncompressed data chunk from VA-API
 *                   decode parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * ffmpeg's VA-API VP8 decoder parses the frame tag and (for a key frame) the
 * start code and dimensions itself, then forwards the frame without its
 * uncompressed data chunk: slice data begins at the first bit of the
 * compressed header - measured on testdata/vp8_640x480.ivf, the first key
 * frame's slice data starts "00 07 08 85 ..." - while MediaCodec needs the
 * frame to start with the 3-byte frame tag plus, for a key frame, the 7-byte
 * start code and dimensions.  A driver that hands MediaCodec the slice data
 * as-is decodes zero frames, while the smoke path (whole IVF frames) decodes
 * all of them.  The fix is to put the missing prefix back from the fields
 * VA-API does forward, the same way tva_av1_obu.c puts back the AV1 sequence
 * header.
 *
 * WHAT IS BEING REBUILT
 *
 * RFC 6386 9.1 calls this the "uncompressed data chunk".  Its length is
 * syntax, not an option:
 *
 *   inter frame (3 bytes)             key frame (10 bytes)
 *     frame tag (24 bits)               frame tag (24 bits)
 *                                       start code 9d 01 2a
 *                                       width   = scale[1:0] << 14 | width14
 *                                       height  = scale[1:0] << 14 | height14
 *
 * The frame tag is little endian in the byte stream:
 *
 *   bit 0      frame type: 0 = key frame, 1 = inter frame
 *   bits 1..3  version
 *   bit 4      show_frame
 *   bits 5..23 first_part_size: size of the control partition, EXCLUDING
 *              this uncompressed chunk
 *
 * WHERE EACH FIELD COMES FROM
 *
 *   VAPictureParameterBufferVP8.pic_fields.bits.key_frame
 *                              the frame-type bit (VA-API: 0 = key frame)
 *   VAPictureParameterBufferVP8.pic_fields.bits.version
 *                              version
 *   VAPictureParameterBufferVP8.frame_width / frame_height
 *                              the 14-bit width / height of a key frame
 *   tva_vp8_frame_extras.show_frame
 *                              show_frame; see below
 *   tva_vp8_frame_extras.horizontal_scale / vertical_scale
 *                              the 2-bit scale terms of a key frame
 *   VASliceParameterBufferVP8    first_part_size; see below
 *
 * WHAT VA-API DOES NOT CARRY
 *
 *   show_frame.  ffmpeg keeps it privately (s->invisible) and forwards no
 *   field for it.  Emitting 1 unconditionally would turn an invisible
 *   (alt-ref) frame into a displayed one and 0 would do the reverse, so the
 *   caller must state it in extras.  This builder never defaults it; pass no
 *   extras and it refuses to build anything.
 *
 *   horizontal_scale / vertical_scale.  ffmpeg's VA-API path accepts only
 *   streams without upscaling (it calls avpriv_request_sample() when these
 *   bits are set), so they are 0 for every frame that path can produce - but
 *   "always 0" is an assumption, not a VA-API fact.  extras carries them.
 *   They are coded only in a key frame; an inter frame has no field for them
 *   and the builder ignores the two members there (it still range-checks
 *   them).
 *
 * first_part_size IS NOT IN VA-API EITHER, but it is recoverable, and this
 * builder refuses unless two independent recoveries agree:
 *
 *   a) from the slice parameters, as ffmpeg's vaapi_vp8.c computes them:
 *        partition_size[0] = first_part_size - ceil(macroblock_offset / 8)
 *      hence
 *        first_part_size   = partition_size[0] + (macroblock_offset + 7)/8
 *
 *   b) from the slice buffer layout:
 *        slice_data_size = first_part_size
 *                        + 3 * (num_of_partitions - 2)      (size table)
 *                        + sum(partition_size[1..num_of_partitions-1])
 *      hence
 *        first_part_size = slice_data_size
 *                        - 3 * (num_of_partitions - 2)
 *                        - sum(partition_size[1..num_of_partitions-1])
 *
 * Measured against ffmpeg 9.1 through the driver on the sample: key frame 0
 * carries macroblock_offset 4113, partition_size[0] 1349, slice_data_size
 * 17552, num_of_partitions 2, partition_size[1] 15688.  Recovery (a) gives
 * 1349 + ceil(4113/8) = 1864 and recovery (b) gives 17552 - 0 - 15688 = 1864;
 * the frame tag holds 1864.  Inter frames 1..5 gave (macroblock_offset,
 * partition_size[0], slice_data_size, partition_size[1]) =
 * (128, 205, 300, 79), (713, 485, 1407, 832), (191, 344, 966, 598),
 * (99, 370, 1046, 663), (156, 373, 1067, 674), every one recovering the
 * first_part_size the frame tag carries.
 *
 * num_of_partitions counts the control partition plus the token partitions:
 * 1 + {1, 2, 4, 8}, i.e. only 2, 3, 5 or 9.  The token-partition size table
 * occupies 3 * (num_of_partitions - 2) bytes and is part of the slice data,
 * not of the prefix.
 *
 * The slice data itself (control partition + token size table + token
 * partitions) is NOT parsed or modified by this module; it is the caller's
 * buffer.  The complete frame is prefix + slice data, and the uncompressed
 * chunk is the only thing missing from it.
 */
#ifndef TVA_VP8_FRAME_H
#define TVA_VP8_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include <va/va.h>
#include <va/va_dec_vp8.h>

/* Largest uncompressed data chunk: 10 bytes for a key frame. */
#define TVA_VP8_PREFIX_MAX 10

/*
 * The frame-level facts VA-API has no field for (see the file comment).  This
 * is an attestation: every member must be the value the stream carries.  None
 * of them is defaulted by the builder.
 */
typedef struct tva_vp8_frame_extras {
    uint8_t show_frame;         /* frame tag bit 4: 1 = displayed, 0 = alt-ref */
    uint8_t horizontal_scale;   /* 0..3; key frames only, ignored for inter */
    uint8_t vertical_scale;     /* 0..3; key frames only, ignored for inter */
} tva_vp8_frame_extras;

/*
 * Build the uncompressed data chunk for the frame described by `pic`, `slc`
 * and `extras`.
 *
 * Returns 10 for a key frame, 3 for an inter frame, or 0 when the inputs are
 * not a representable, self-consistent VP8 frame.  On 0 nothing is written to
 * `out`: a caller that trusts the returned length can never submit a
 * half-built header.  `pic`, `slc` and `extras` must not be NULL.
 *
 * `slc` is the VASliceParameterBufferVP8 the application submitted for this
 * picture, not a header invented by the caller: first_part_size is recovered
 * from it as described in the file comment.  The slice data buffer itself is
 * not needed to build the prefix.
 *
 * Refused rather than approximated: a NULL input, out-of-range extras, a
 * version above 3 (RFC 6386 defines 0..3; the rest are reserved), a
 * key-frame width or height outside 1..0x3fff, a num_of_partitions outside
 * {2, 3, 5, 9}, a zero partition size, a slice_data_offset that is not 0 (the
 * prefix must directly precede the control partition), a slice_data_flag
 * other than VA_SLICE_DATA_FLAG_ALL (a partial buffer cannot make a whole
 * frame), and the two first_part_size recoveries disagreeing or giving a
 * value that does not fit the 19-bit field (or is 0).
 */
size_t tva_vp8_build_prefix(const VAPictureParameterBufferVP8 *pic,
                            const VASliceParameterBufferVP8 *slc,
                            const tva_vp8_frame_extras *extras,
                            uint8_t *out, size_t cap);

/*
 * Build the complete frame MediaCodec can be fed: the prefix followed by the
 * slice data bytes.
 *
 * Returns the total number of bytes written (prefix + slice_data_size), or 0
 * on any refusal, in which case `out` is untouched.  `slice_data_size` must
 * equal `slc->slice_data_size`: the caller's buffer and the parameter buffer
 * must describe the same bytes, or the recovered first_part_size would be
 * computed from a length that is not the buffer's.  `slice_data` must not be
 * NULL and `out` must not overlap it (overlap is refused: a prefix write
 * would clobber bytes that still have to be copied).  The capacity is checked
 * against the whole frame before anything is written.
 */
size_t tva_vp8_build_frame(const VAPictureParameterBufferVP8 *pic,
                           const VASliceParameterBufferVP8 *slc,
                           const tva_vp8_frame_extras *extras,
                           const uint8_t *slice_data, size_t slice_data_size,
                           uint8_t *out, size_t cap);

#endif /* TVA_VP8_FRAME_H */
