#!/usr/bin/env bash
# gen-test-streams.sh - produce REAL elementary streams for P0 acceptance.
#
# SPDX-License-Identifier: MIT
#
# These are genuine encoder output, not synthetic filler: a broken decoder
# cannot fake them.  (The harness embeds no stream of its own precisely
# because a synthetic one would pass on a decoder producing garbage; an
# ffmpeg-encoded stream does not have that problem.)
#
# Each stream targets a specific failure that is otherwise invisible:
#
#   h264_bframes   display-order reordering.  With B-frames the decoder holds
#                  frames before releasing the first; a pairing scheme based on
#                  arrival order rather than seq misorders this, and the bug
#                  only shows up on screen.
#   h264_portrait  THE SILENT ZERO-FRAME CASE.  MediaCodec's adaptive-playback
#                  ceiling is max(w,1920) x max(h,1088) as declared at
#                  configure time.  810x1440 has height 1440 > 1088, so a
#                  daemon that hardcodes 1080p decodes this to ZERO frames
#                  without any error anywhere.  See HANDOFF.md section 6.1.
#   h264_odd       non-multiple-of-16 geometry, to exercise stride/crop maths.
#   h265_main      the HEVC parameter-set path (VPS/SPS/PPS = types 32/33/34,
#                  which H.264's parser would misread).
#   vp9_ivf        a container that is NOT Annex B: each packet is a whole
#                  frame with no start codes, so the splitting path differs.
#
# Requires ffmpeg with libx264 (and libx265 / libvpx for the optional ones).
#
# Usage:
#   bash scripts/gen-test-streams.sh [outdir]      default: ./testdata
#
# Then, on the Android side:
#   TVA_TEST_STREAM=/path/testdata/h264_portrait.h264 bash scripts/harness.sh -v
#   ./build/accel-client --file .../h264_bframes.h264 --codec h264

set -euo pipefail

OUT=${1:-testdata}
DUR=${DUR:-3}
FPS=${FPS:-30}

command -v ffmpeg >/dev/null 2>&1 || {
    echo "ffmpeg not found.  Debian: apt-get install -y ffmpeg" >&2
    exit 1
}

# Encoder detection.
#
# Do NOT write this as `ffmpeg -encoders | grep -q " $1 "`.  Under
# `set -o pipefail` that is a race: grep -q exits the moment it matches, ffmpeg
# then dies of SIGPIPE (141), and pipefail turns the whole pipeline into a
# failure - so a perfectly capable ffmpeg reports "has none of libx264 /
# libx265 / libvpx-vp9" and the script exits 1 without generating anything.
# Measured on ffmpeg 8.1.2 (Debian): the encoders are present and the check
# still failed.  Capture once, then match with a shell pattern: no pipe, no
# race, no SIGPIPE.
ENCODERS=$(ffmpeg -hide_banner -encoders 2>/dev/null || true)

have_encoder() {
    case "$ENCODERS" in
        *" $1 "*) return 0 ;;
        *)        return 1 ;;
    esac
}

has_x264=$(have_encoder libx264 && echo 1 || echo 0)
has_x265=$(have_encoder libx265 && echo 1 || echo 0)
has_vpx=$(have_encoder libvpx-vp9 && echo 1 || echo 0)
has_vp8=$(have_encoder libvpx && echo 1 || echo 0)

if [ "$has_x264" = 0 ] && [ "$has_x265" = 0 ] && [ "$has_vpx" = 0 ]; then
    echo "ffmpeg has none of libx264 / libx265 / libvpx-vp9." >&2
    echo "Install a fuller build, or generate the streams on another machine." >&2
    exit 1
fi

mkdir -p "$OUT"

# A test pattern with motion and a burned-in frame counter, so a human can see
# whether output is ordered, duplicated, or black.
src() {   # src <w> <h> <pattern>
    echo "testsrc2=size=$1x$2:rate=$FPS:duration=$DUR"
}

gen() {   # gen <output> <w> <h> <ffmpeg extra...>
    local out=$1 w=$2 h=$3; shift 3
    if [ -s "$out" ]; then
        printf '  %-28s skip (exists)\n' "$(basename "$out")"
        return 0
    fi
    if ffmpeg -hide_banner -loglevel error -y \
             -f lavfi -i "$(src "$w" "$h")" \
             "$@" "$out" 2>/tmp/tva-gen.$$ ; then
        printf '  %-28s %8s bytes\n' "$(basename "$out")" "$(stat -c %s "$out")"
    else
        printf '  %-28s FAILED\n' "$(basename "$out")"
        sed 's/^/      /' /tmp/tva-gen.$$ >&2
        return 1
    fi
    rm -f /tmp/tva-gen.$$
}

if [ "$has_x264" = 1 ]; then
    echo "H.264 (raw Annex B, start codes required):"
    # B-frames: the reordering case.  bf=3 makes the decoder hold before it
    # emits, which is exactly where arrival-order pairing breaks.
    gen "$OUT/h264_bframes.h264" 640 480 \
        -c:v libx264 -profile:v high -bf 3 -g 30 -pix_fmt yuv420p \
        -f h264
    # The silent zero-frame case: 1440 > the 1088 adaptive-playback ceiling.
    gen "$OUT/h264_portrait.h264" 810 1440 \
        -c:v libx264 -profile:v high -g 30 -pix_fmt yuv420p -f h264
    # Odd geometry, to exercise stride/crop arithmetic.
    gen "$OUT/h264_odd.h264" 1282 722 \
        -c:v libx264 -profile:v main -g 30 -pix_fmt yuv420p -f h264
    # Constrained Baseline, no B-frames: the simplest baseline for a first run.
    gen "$OUT/h264_baseline.h264" 1280 720 \
        -c:v libx264 -profile:v baseline -bf 0 -g 30 -pix_fmt yuv420p -f h264
else
    echo "H.264: skipped (no libx264)"
fi

if [ "$has_x265" = 1 ]; then
    echo "HEVC (VPS/SPS/PPS = types 32/33/34):"
    gen "$OUT/h265_main.h265" 1280 720 \
        -c:v libx265 -x265-params "log-level=error:keyint=30" -pix_fmt yuv420p \
        -f hevc
else
    echo "HEVC: skipped (no libx265)"
fi

if [ "$has_vpx" = 1 ]; then
    echo "VP9 (IVF: whole frames, NO start codes):"
    gen "$OUT/vp9_720p.ivf" 1280 720 \
        -c:v libvpx-vp9 -b:v 2M -g 30 -pix_fmt yuv420p -f ivf
else
    echo "VP9: skipped (no libvpx-vp9)"
fi

if [ "$has_vp8" = 1 ]; then
    echo "VP8 (IVF: whole frames, NO start codes):"
    gen "$OUT/vp8_640x480.ivf" 640 480 \
        -c:v libvpx -b:v 500k -g 30 -pix_fmt yuv420p -f ivf
else
    echo "VP8: skipped (no libvpx)"
fi

# The declared geometry is what caps adaptive playback, so print what the
# streams actually are: comparing these against what the daemon reports is how
# you catch the zero-frame case.
echo
echo "declared geometry (this is what caps MediaCodec adaptive playback):"
for f in "$OUT"/*.h264 "$OUT"/*.h265; do
    [ -e "$f" ] || continue
    info=$(ffprobe -hide_banner -loglevel error -select_streams v:0 \
             -show_entries stream=width,height,codec_name,profile \
             -of csv=p=0 "$f" 2>/dev/null || true)
    [ -n "$info" ] && printf '  %-28s %s\n' "$(basename "$f")" "$info"
done

cat <<EOF

The daemon declares max(w,1920) x max(h,1088) at configure time.  Anything
taller than 1088 depends on the hello carrying the REAL resolution - see
HANDOFF.md section 6.1.  If h264_portrait.h264 yields zero frames and no
error, that missing field is why.
EOF
