/*
 * tva_vp8_frame.c - rebuild the VP8 uncompressed data chunk from VA-API
 *                   decode parameters
 *
 * SPDX-License-Identifier: MIT
 *
 * See tva_vp8_frame.h for why this exists, where every bit comes from, and
 * what VA-API cannot supply.  The layout written here is RFC 6386 9.1.
 */
#include <stdint.h>
#include <string.h>

#include <va/va.h>

#include "tva_vp8_frame.h"

/*
 * Recover first_part_size from the slice parameters and the slice buffer
 * length.  Two independent expressions must agree:
 *
 *   partition_size[0] + ceil(macroblock_offset / 8)
 *   slice_data_size - 3*(num_of_partitions-2) - sum(partition_size[1..])
 *
 * The first is the inverse of what ffmpeg's vaapi_vp8.c sets
 * (partition_size[0] = header_partition_size - (macroblock_offset+7)/8); the
 * second is pure buffer arithmetic.  If they differ, the slice parameter
 * buffer does not describe the slice data buffer and no prefix can be
 * trusted - refuse.
 */
static int vp8_first_part_size(const VASliceParameterBufferVP8 *slc,
                               uint32_t *out)
{
    /* ffmpeg sets both of these for every picture it submits.  A non-zero
     * offset means the caller's buffer has bytes in front of the control
     * partition; a partial flag means the buffer is not a whole slice.  The
     * prefix has to sit directly before the control partition, so neither is
     * representable here. */
    if (slc->slice_data_offset != 0)
        return 0;
    if (slc->slice_data_flag != VA_SLICE_DATA_FLAG_ALL)
        return 0;
    if (slc->slice_data_size == 0)
        return 0;

    /* Control partition + {1,2,4,8} token partitions. */
    const unsigned n = slc->num_of_partitions;
    if (n != 2 && n != 3 && n != 5 && n != 9)
        return 0;

    /* Every declared partition must carry data: partition_size[0] is what is
     * left of the control partition after the parsed header, the rest are the
     * token partitions, each of which the decoder initialises. */
    if (slc->partition_size[0] == 0)
        return 0;
    uint64_t coeff = 0;
    for (unsigned i = 1; i < n; i++) {
        if (slc->partition_size[i] == 0)
            return 0;
        coeff += slc->partition_size[i];
    }

    const uint64_t from_header = (uint64_t)slc->partition_size[0] +
                                 (((uint64_t)slc->macroblock_offset + 7) / 8);
    const uint64_t table = 3u * (uint64_t)(n - 2);
    if ((uint64_t)slc->slice_data_size < table + coeff)
        return 0;
    const uint64_t from_layout =
        (uint64_t)slc->slice_data_size - table - coeff;

    if (from_header != from_layout)
        return 0;
    /* first_part_size is a 19-bit field; zero would describe a control
     * partition with no compressed header in it, which is not a VP8 frame. */
    if (from_header == 0 || from_header > 0x7ffffu)
        return 0;

    *out = (uint32_t)from_header;
    return 1;
}

size_t tva_vp8_build_prefix(const VAPictureParameterBufferVP8 *pic,
                            const VASliceParameterBufferVP8 *slc,
                            const tva_vp8_frame_extras *extras,
                            uint8_t *out, size_t cap)
{
    /* NULL extras is a refusal, not "use defaults": show_frame and the two
     * scale terms have no VA-API field, and any default would be a guess
     * about the stream. */
    if (!pic || !slc || !extras || !out)
        return 0;
    if (extras->show_frame > 1)
        return 0;
    if (extras->horizontal_scale > 3 || extras->vertical_scale > 3)
        return 0;

    /* VA-API's key_frame bit has the same polarity as the frame-type bit:
     * 0 = key frame, 1 = inter frame. */
    const unsigned inter   = pic->pic_fields.bits.key_frame;
    const unsigned version = pic->pic_fields.bits.version;

    /* RFC 6386 defines versions 0..3 (the four reconstruction-filter
     * profiles); 4..7 are reserved.  Emitting a reserved value would hand
     * MediaCodec a header no decoder accepts, so it is refused rather than
     * forwarded. */
    if (version > 3)
        return 0;

    uint32_t first_part_size;
    if (!vp8_first_part_size(slc, &first_part_size))
        return 0;

    const size_t len = inter ? 3u : 10u;
    if (cap < len)
        return 0;

    /* Build into a local buffer and copy only once everything validated, so a
     * failing call leaves `out` untouched. */
    uint8_t tmp[TVA_VP8_PREFIX_MAX];

    const uint32_t tag = (first_part_size << 5) |
                         ((uint32_t)extras->show_frame << 4) |
                         ((uint32_t)version << 1) |
                         (uint32_t)inter;
    tmp[0] = (uint8_t)tag;
    tmp[1] = (uint8_t)(tag >> 8);
    tmp[2] = (uint8_t)(tag >> 16);

    if (!inter) {
        /* The key-frame header carries 14-bit dimensions.  A zero size is an
         * uninitialised parameter buffer, not a picture; anything wider than
         * 14 bits cannot be expressed in the uncompressed chunk. */
        if (pic->frame_width == 0 || pic->frame_width > 0x3fffu)
            return 0;
        if (pic->frame_height == 0 || pic->frame_height > 0x3fffu)
            return 0;

        tmp[3] = 0x9d;
        tmp[4] = 0x01;
        tmp[5] = 0x2a;
        const uint32_t w = ((uint32_t)extras->horizontal_scale << 14) |
                           pic->frame_width;
        const uint32_t h = ((uint32_t)extras->vertical_scale << 14) |
                           pic->frame_height;
        tmp[6] = (uint8_t)w;
        tmp[7] = (uint8_t)(w >> 8);
        tmp[8] = (uint8_t)h;
        tmp[9] = (uint8_t)(h >> 8);
    }

    memcpy(out, tmp, len);
    return len;
}

size_t tva_vp8_build_frame(const VAPictureParameterBufferVP8 *pic,
                           const VASliceParameterBufferVP8 *slc,
                           const tva_vp8_frame_extras *extras,
                           const uint8_t *slice_data, size_t slice_data_size,
                           uint8_t *out, size_t cap)
{
    if (!pic || !slc || !extras || !out)
        return 0;
    if (!slice_data || slice_data_size == 0)
        return 0;
    /* The recovered first_part_size is computed from slc->slice_data_size;
     * if the caller's buffer is a different length the two disagree about
     * where the token partitions are. */
    if (slice_data_size != (size_t)slc->slice_data_size)
        return 0;

    uint8_t prefix[TVA_VP8_PREFIX_MAX];
    const size_t plen = tva_vp8_build_prefix(pic, slc, extras,
                                             prefix, sizeof prefix);
    if (!plen)
        return 0;

    if (slice_data_size > SIZE_MAX - plen)
        return 0;
    const size_t total = plen + slice_data_size;
    if (cap < total)
        return 0;

    /* Refuse overlapping buffers.  Unsigned address arithmetic, so this is
     * not a comparison of unrelated pointers. */
    const uintptr_t o = (uintptr_t)out;
    const uintptr_t d = (uintptr_t)slice_data;
    if (o > UINTPTR_MAX - total || d > UINTPTR_MAX - slice_data_size)
        return 0;
    if (o < d + slice_data_size && d < o + total)
        return 0;

    memcpy(out, prefix, plen);
    memcpy(out + plen, slice_data, slice_data_size);
    return total;
}
