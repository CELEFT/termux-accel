#!/bin/sh
# check-vaapi-reader.sh - acceptance for the experimental ImageReader output
# mode of the MediaCodec decode backend (P0-C2 second half).
#
# The daemon must be running, in the Termux native side, with
#     TVA_MC_OUTPUT=image-reader
# (its log then contains: "[mc] output=image-reader ...").  With the default
# ByteBuffer output this script would still pass its frame counts, so the
# mode itself is asserted on the daemon log, not here.
#
# What is checked, for every test stream:
#   * the VA-API decode path delivers the full frame count to the driver
#     (counted from TVA_VA_DEBUG=1 "stored frame" lines - NOT from the ffmpeg
#     exit code or frame=, which a software fallback also satisfies);
#   * for H.264 720p the decoded NV12 output (hwdownload) is byte-identical to
#     a software decode of the same stream;
#   * no vaSyncSurface "no frame arrived" failures.
#
# Usage (inside the container):
#   export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
#   sh scripts/check-vaapi-reader.sh
#
# Exit: 0 all PASS, 1 otherwise, 2 setup problem.

set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
FFMPEG=${FFMPEG:-ffmpeg}
TMP=${TMPDIR:-/tmp}/tva-reader-check.$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT INT TERM

PASS=0
FAIL=0

command -v "$FFMPEG" >/dev/null 2>&1 || {
    echo "ffmpeg not found" >&2; exit 2; }
[ -x "$REPO/vaapi/tva_drv_video.so" ] || [ -f "$REPO/vaapi/tva_drv_video.so" ] || {
    echo "vaapi/tva_drv_video.so missing - build the driver first" >&2; exit 2; }
[ -n "${DISPLAY:-}" ] || echo "warning: DISPLAY is unset (vaGetDisplay X11 will fail)" >&2

# run_one <label> <expected-frames> <ffmpeg-input-args...>
run_one() {
    label=$1; want=$2; shift 2
    log="$TMP/$label.log"
    TVA_VA_DEBUG=1 timeout 120 "$FFMPEG" -hide_banner -loglevel warning \
        -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
        "$@" -f null - >"$log" 2>&1
    got=$(grep -c 'stored frame' "$log")
    bad=$(grep -c 'no frame arrived\|Failed to sync' "$log")
    if [ "$got" = "$want" ] && [ "$bad" = 0 ]; then
        printf '  %-22s PASS  stored=%s/%s\n' "$label" "$got" "$want"
        PASS=$((PASS+1))
    else
        printf '  %-22s FAIL  stored=%s/%s sync_fail=%s\n' "$label" "$got" "$want" "$bad"
        FAIL=$((FAIL+1))
        tail -n 6 "$log" | sed 's/^/      /'
    fi
}

echo "image-reader decode acceptance (daemon must have TVA_MC_OUTPUT=image-reader)"
run_one h264_baseline  90 -f h264 -i "$REPO/testdata/h264_baseline.h264"
run_one h264_bframes   90 -f h264 -i "$REPO/testdata/h264_bframes.h264"
run_one h264_portrait  90 -f h264 -i "$REPO/testdata/h264_portrait.h264"
run_one hevc_2k        30 -f hevc -i "$REPO/testdata/hevc_2k.h265"
run_one vp9            90 -f ivf  -i "$REPO/testdata/vp9_720p.ivf"
run_one vp8            90 -f ivf  -i "$REPO/testdata/vp8_640x480.ivf"

# AV1 needs the IVF as parameter-set source (VA-API carries no refresh flags).
log="$TMP/av1_2k.log"
TVA_VA_PS_FILE="$REPO/testdata/av1_2k.ivf" TVA_VA_DEBUG=1 timeout 120 \
    "$FFMPEG" -hide_banner -loglevel warning \
    -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
    -f ivf -i "$REPO/testdata/av1_2k.ivf" -f null - >"$log" 2>&1
got=$(grep -c 'stored frame' "$log")
bad=$(grep -c 'no frame arrived\|Failed to sync' "$log")
if [ "$got" = 30 ] && [ "$bad" = 0 ]; then
    printf '  %-22s PASS  stored=%s/30\n' av1_2k "$got"; PASS=$((PASS+1))
else
    printf '  %-22s FAIL  stored=%s/30 sync_fail=%s\n' av1_2k "$got" "$bad"
    FAIL=$((FAIL+1))
fi

# Byte-exact check: hardware decode -> hwdownload NV12 must equal a software
# decode of the same stream, frame by frame.
"$FFMPEG" -v error -init_hw_device vaapi=va::0 -hwaccel vaapi \
    -hwaccel_output_format vaapi -hwaccel_device va \
    -f h264 -i "$REPO/testdata/h264_baseline.h264" \
    -vf hwdownload,format=nv12 -f rawvideo -y "$TMP/hw.yuv" 2>"$TMP/hw.err"
"$FFMPEG" -v error -f h264 -i "$REPO/testdata/h264_baseline.h264" \
    -vf format=nv12 -f rawvideo -y "$TMP/sw.yuv" 2>"$TMP/sw.err"
if [ -s "$TMP/hw.yuv" ] && cmp -s "$TMP/hw.yuv" "$TMP/sw.yuv"; then
    printf '  %-22s PASS  %s bytes byte-identical to software decode\n' \
        h264_pixels "$(wc -c < "$TMP/hw.yuv")"
    PASS=$((PASS+1))
else
    hwsz=$(wc -c < "$TMP/hw.yuv" 2>/dev/null || echo 0)
    swsz=$(wc -c < "$TMP/sw.yuv" 2>/dev/null || echo 0)
    printf '  %-22s FAIL  hardware decode differs (hw=%s B sw=%s B)\n' \
        h264_pixels "$hwsz" "$swsz"
    cmp "$TMP/hw.yuv" "$TMP/sw.yuv" 2>&1 | head -n 2 | sed 's/^/      /'
    head -n 3 "$TMP/hw.err" 2>/dev/null | sed 's/^/      /'
    FAIL=$((FAIL+1))
fi

echo
echo "summary: $PASS PASS, $FAIL FAIL"
[ "$FAIL" = 0 ]
