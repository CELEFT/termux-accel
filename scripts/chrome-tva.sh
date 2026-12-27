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
exec "${CHROME_BIN:-google-chrome}" --hardware-video-device-path="$FAKE" "$@"
