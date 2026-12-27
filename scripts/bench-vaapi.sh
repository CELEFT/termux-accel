#!/bin/sh
# bench-vaapi.sh - decode throughput through the public VA-API entry points.
#
# Times one full tva_va_smoke run per stream: every picture is synced, so the
# figure includes the sync round-trip and the smoke tool's own frame read.  It
# compares streams and builds with each other; it is not a hardware spec.
#
# Needs: a running acceld (native side), DISPLAY, and a built smoke tool.
# Usage: sh scripts/bench-vaapi.sh
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1
export LIBVA_DRIVERS_PATH=${LIBVA_DRIVERS_PATH:-$ROOT/vaapi}
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-tva}
export TVA_VA_SLOT_BYTES=${TVA_VA_SLOT_BYTES:-13000000}
export TVA_VA_UP_SLOT_BYTES=${TVA_VA_UP_SLOT_BYTES:-8388608}
SMOKE=vaapi/tva_va_smoke
[ -x "$SMOKE" ] || { echo "build it first: make -C vaapi smoke" >&2; exit 2; }

run() { # path width height codec
    if [ ! -f "$1" ]; then
        printf '  %-28s missing\n' "$(basename "$1")"
        return
    fi
    t0=$(date +%s%N)
    out=$(timeout 180 "$SMOKE" "$1" "$2" "$3" "$4" 2>&1)
    t1=$(date +%s%N)
    frames=$(printf '%s\n' "$out" |
        sed -n 's/.*(\([0-9][0-9]*\)\/[0-9][0-9]* pictures synced.*/\1/p' | head -1)
    sec=$(awk -v a="$t0" -v b="$t1" 'BEGIN{printf "%.2f",(b-a)/1e9}')
    fps=$(awk -v f="${frames:-0}" -v s="$sec" \
        'BEGIN{ if (s>0 && f>0) printf "%.1f", f/s; else printf "-"}')
    printf '  %-26s %5s frames  %6s s  %8s fps\n' \
        "$(basename "$1")" "${frames:-?}" "$sec" "$fps"
}

echo "decode throughput (tva_va_smoke, all pictures synced)"
run testdata/h264_baseline.h264 1280 720 h264
run testdata/hevc_2k.h265 2560 1440 hevc
run testdata/hevc_4k.h265 3840 2160 hevc
run samples/real_av1_4k_60f.ivf 3840 2160 av1
run testdata/vp9_720p.ivf 1280 720 vp9
run testdata/vp8_640x480.ivf 640 480 vp8
