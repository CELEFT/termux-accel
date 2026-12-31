#!/bin/sh
# chrome-tva.sh - launch Chrome with its VA-API wired to the tva driver.
#
# Why this is needed: Chrome's VaapiWrapper enumerates /dev/dri with a
# statically linked libdrm and skips non-PCI devices.  Inside this container
# (SELinux untrusted_app_25) /dev/dri cannot be listed or opened, so Chrome
# finds no render node and VA-API stays off even though VA-API itself works
# (ffmpeg path).  Chrome has a switch that skips enumeration entirely:
# --hardware-video-device-path.  The tva driver does not use DRM at all
# (socket + memfd), so any openable file can stand in for the device.  The
# LD_PRELOAD shim is only needed because libva-drm's dynamic
# drmGetNodeTypeFromFd() must answer "render node" for that fd.
#
# Build the shim once:
#   cc -O2 -Wall -Wextra -shared -fPIC -I/usr/include/libdrm \
#      -o build/libtva_drm_shim.so tools/drm_shim_tva.c
#
# Usage: scripts/chrome-tva.sh [chrome args...]
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
SHIM=${TVA_DRM_SHIM:-$HERE/build/libtva_drm_shim.so}
if [ ! -f "$SHIM" ]; then
    echo "missing $SHIM; build it:" >&2
    echo "  cc -O2 -Wall -Wextra -shared -fPIC -I/usr/include/libdrm -o build/libtva_drm_shim.so tools/drm_shim_tva.c" >&2
    exit 2
fi
FAKE=${TVA_FAKE_DRM:-/tmp/fake_dri}
: > "$FAKE" 2>/dev/null || { echo "cannot create $FAKE" >&2; exit 2; }
export LIBVA_DRIVERS_PATH=${LIBVA_DRIVERS_PATH:-$HERE/vaapi}
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-tva}
export LD_PRELOAD="$SHIM${LD_PRELOAD:+:$LD_PRELOAD}"

# Chrome on Linux picks VaapiVideoDecoder only through
# media/mojo/services/gpu_mojo_media_client_linux.cc:
#   * "AcceleratedVideoDecoder" (default on where VA-API is compiled in)
#   * with a Vulkan GL context (--use-vulkan): VulkanFromANGLE and
#     DefaultANGLEVulkan (both off by default), and the driver check accepts
#     only Intel; anything else (this device is Qualcomm/Turnip) additionally
#     needs VaapiIgnoreDriverChecks
#   * with a GL context: AcceleratedVideoDecodeLinuxGL (already on by default)
# Without these, about:gpu keeps "Video Acceleration Information" empty even
# though the tva driver is loaded and answers every profile query.
# Feature names have no "k" prefix (BASE_FEATURE drops it from the C++
# identifier); the older name "VaapiVideoDecoder" no longer exists in 158.
# The Vulkan compositing path is the one that both decodes and displays
# correctly here (the default GL path makes Chrome look for an NV12 -> AR24
# image processor that the tva VPP does not provide, and it falls back to
# software).  Add --use-angle=vulkan --use-vulkan unless the caller chose a
# graphics backend themselves.
have_vulkan=0
have_gfx=0
for a in "$@"; do
    case "$a" in
        --use-vulkan)        have_vulkan=1 ;;
        --use-angle=*|--use-gl=*|--ozone-platform=*) have_gfx=1 ;;
    esac
done
if [ "$have_vulkan" = 0 ] && [ "$have_gfx" = 0 ]; then
    set -- --use-angle=vulkan --use-vulkan "$@"
    have_vulkan=1
fi

EXTRA_FEATURES=VaapiIgnoreDriverChecks,VulkanFromANGLE,DefaultANGLEVulkan
if [ "$have_vulkan" = 1 ]; then
    EXTRA_FEATURES="Vulkan,$EXTRA_FEATURES"
fi

# Merge the required features into any --enable-features the caller passed
# instead of dropping them: the flag is a single list, and a user who only
# passed one feature would otherwise silently lose the decoder selection.
_merged=
for a in "$@"; do
    case "$a" in
        --enable-features=*)
            a="--enable-features=$EXTRA_FEATURES,${a#--enable-features=}"
            ;;
    esac
    _merged="$_merged $a"
done
set -- $_merged
if [ -z "$_merged" ] || ! printf '%s\n' $_merged | grep -q '^--enable-features='; then
    set -- "$@" --enable-features="$EXTRA_FEATURES"
fi

# Chrome is single-instance per profile: if a browser is already running with
# the target profile the flags above are ignored (the new process only asks the
# old one to open a window), so a silent "it still doesn't work" is likely.
chrome_running() {
    for p in /proc/[0-9]*; do
        case "$(readlink "$p/exe" 2>/dev/null)" in
            *"/chrome"|*"/google-chrome"|*"/chromium") return 0 ;;
        esac
    done
    return 1
}
if chrome_running; then
    echo "chrome-tva: warning: Chrome appears to be running." >&2
    echo "  Quit it completely first (or add --user-data-dir=<new dir>); otherwise the" >&2
    echo "  new launch only opens a window in the old process and ignores the" >&2
    echo "  --hardware-video-device-path / --enable-features / LD_PRELOAD set here." >&2
fi

exec "${CHROME_BIN:-google-chrome}" --hardware-video-device-path="$FAKE" "$@"
