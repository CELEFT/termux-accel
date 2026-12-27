/*
 * tva_hevc_parse.h - read HEVC parameter sets out of a stream, in the form
 *                    tva_hevc_build_ps() needs
 *
 * SPDX-License-Identifier: MIT
 *
 * WHY THIS EXISTS
 *
 * tva_hevc_ps.c rebuilds the VPS, SPS and PPS a VA-API decode path is not
 * given, and it is byte-exact against every real stream it was tested on.
 * But it can only be byte-exact because its caller attests the fields
 * VA-API does not carry - the profile tier and level, the three parameter
 * set ids, the DPB ordering declarations and the whole VUI - through
 * tva_hevc_ps_extras.  Nothing in the tree produced those attestations: the
 * decode buffers do not have them, and the driver had no way to fill them
 * except by guessing, which is exactly what the synthesiser refuses.
 *
 * The other source for those fields is the stream itself.  This module finds
 * the VPS, SPS and PPS in an Annex-B buffer (or file), parses them, and hands
 * back the extras plus the rest of the synthesiser's inputs.  The driver can
 * then synthesise the parameter sets instead of forwarding the stream's own
 * bytes, and can do so for a stream whose parameter sets it has seen only in
 * the compressed bitstream.
 *
 * THE CONTRACT
 *
 * tva_hevc_parse_ps() returns 0 only when all of the following hold:
 *
 *   - the buffer carries a VPS (nal_unit_type 32), an SPS (33) and a PPS
 *     (34), with a two-byte NAL header for layer 0 and TemporalId 0;
 *   - the parameter sets are fully parsed, and are within what
 *     tva_hevc_build_ps() can express (see "WHAT IS REFUSED" below);
 *   - building from the parsed fields reproduces the three NAL units byte
 *     for byte, including their emulation prevention bytes.
 *
 * So a successful call is a proof that the synthesiser's inputs describe
 * these parameter sets exactly: the caller never has to compare bytes itself,
 * and a stream this module accepts is one the synthesiser can reproduce.
 * Everything else returns -1 with a reason naming what stopped it.  The
 * output structure is only written on success.
 *
 * Duplicate parameter sets are normal - encoders repeat VPS/SPS/PPS before
 * every IRAP picture - and an exact duplicate is ignored.  Two parameter sets
 * of the same type that differ are a conflict and are refused: taking the
 * first would silently describe the wrong stream.
 *
 * WHAT IS REFUSED
 *
 * Constructs the synthesiser does not emit, so a byte-exact rebuild is
 * impossible; each has its own reason so the caller can tell a stream it
 * cannot use from a malformed one:
 *
 *   conformance window, VPS timing info, VPS/SPS/PPS extension blocks (range
 *   extension, multilayer, 3D, SCC), scaling lists, PCM, SPS-level reference
 *   picture set tables, long-term reference arrays, tiles, VUI HRD parameters,
 *   the range-extension branch of profile_tier_level(), more than one layer or
 *   one sub-layer, chroma formats other than 4:2:0, bit depths other than
 *   8/10, profiles other than Main and Main 10 (tva_hevc_build_ps() maps only
 *   those two VA profiles), a source-format constraint or PTL reserved bit
 *   set, a PPS whose deblocking block is present with all four values zero
 *   (the builder writes that block only when one of them is non-zero; the
 *   two encodings mean the same thing but are not the same bytes), and a
 *   sub-layer ordering flag of 0 (likewise an equivalent encoding).
 *
 * What is returned
 *
 * tva_hevc_ps_source holds the extras, the VAProfile (general_profile_idc
 * mapped to Main or Main 10), the parameter-set view of
 * VAPictureParameterBufferHEVC, and the three NAL units as found.  The
 * picture buffer is rebuilt from the parameter sets: it is what VA-API
 * *should* report for this stream, which is not necessarily what it does
 * report, and comparing the two is the check this project learned to want
 * from the H.264 PPS defaults.  Fields that are slice syntax or picture
 * properties rather than parameter sets - RapPicFlag, IdrPicFlag,
 * IntraPicFlag, NoPicReorderingFlag, NoBiPredFlag, st_rps_bits, the tile and
 * PCM arrays - are left zero, because the parameter sets do not declare them.
 */
#ifndef TVA_HEVC_PARSE_H
#define TVA_HEVC_PARSE_H

#include <stddef.h>
#include <stdint.h>

#include <va/va.h>

#include "tva_hevc_ps.h"

/*
 * Longer than this and a parameter set cannot be reproduced: tva_hevc_build_ps()
 * never emits more than TVA_HEVC_PS_MAX bytes for one NAL unit.  A stream that
 * carries a longer VPS/SPS/PPS is refused as soon as its length is known,
 * before its syntax is parsed, so a parameter set file or stream cannot make
 * this module allocate or copy without bound.
 */
#define TVA_HEVC_PS_NAL_MAX TVA_HEVC_PS_MAX

/*
 * The synthesiser's inputs taken from a stream's own VPS, SPS and PPS.
 *
 * The NAL units are copied in, so the structure stays valid after the buffer
 * it was parsed from is gone.
 */
typedef struct tva_hevc_ps_source {
    tva_hevc_ps_extras            extras;   /* what VA-API does not carry */
    VAProfile                     profile;  /* Main / Main 10 */
    VAPictureParameterBufferHEVC  pic;      /* the parameter sets' own view */
    uint8_t                       nal[3][TVA_HEVC_PS_NAL_MAX];
    size_t                        nal_len[3];
    /* nal[0] is the VPS (32), nal[1] the SPS (33), nal[2] the PPS (34):
     * two-byte NAL header plus payload with its emulation prevention bytes,
     * no start code - exactly what tva_hevc_build_ps() emits per NAL. */
} tva_hevc_ps_source;

/*
 * Parse the first VPS, SPS and PPS in `buf`.
 *
 * Returns 0 and fills `out` when the contract above holds, or -1 when it does
 * not.  On -1 `out` is left untouched and, when `why` is not NULL, *why is set
 * to a static string naming the reason ("hevc_ps_conflicting_vps", ...); on
 * success *why is set to NULL.  `why` may be NULL.
 *
 * `buf` may be a whole Annex-B stream: NAL units that are not parameter sets
 * (SEI, AUD, slices) are skipped, and the search covers the whole buffer.
 */
int tva_hevc_parse_ps(const uint8_t *buf, size_t len,
                      tva_hevc_ps_source *out, const char **why);

/*
 * Same as tva_hevc_parse_ps() for a file, read in chunks so the file's size
 * does not bound the memory used.  The whole file is scanned, as in
 * tva_hevc_parse_ps(): the parameter sets of a stream normally sit at the
 * front, and the rest is skipped.
 */
int tva_hevc_parse_ps_file(const char *path, tva_hevc_ps_source *out,
                           const char **why);

#endif /* TVA_HEVC_PARSE_H */
