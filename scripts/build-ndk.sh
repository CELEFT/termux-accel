#!/usr/bin/env bash
# build-ndk.sh - cross-build termux-accel for Android with the NDK.
#
# SPDX-License-Identifier: MIT
#
# READ THIS FIRST.  An earlier revision of this header asserted that NDK
# binaries "DO NOT RUN inside a glibc rootfs such as a Debian proot".  That was
# measured on one machine and then generalised to all of them.  It is wrong, and
# believing it costs a day.
#
#   Whether a bionic binary RUNS is decided by the KERNEL and the mount
#   namespace, not by the libc of the userspace around it:
#
#     * Android kernel + /system visible  -> the kernel execs
#       /system/bin/linker64 and bionic takes over.  Android binaries DO run,
#       including inside a Debian proot.  Measured (2026-09-30) on a TMOE proot
#       over Android 14 / kernel 6.1.57-android14: an NDK hello-world and this
#       repo's own build-ndk/acceld both executed there.
#     * Ordinary Linux kernel -> no bionic support, they never run.
#
#   So probe it, do not assume it, in either direction:
#       LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 ./build-ndk/acceld --list-backends
#   (scripts/harness.sh now probes this for you and says which machine you are
#   on.  See NEXT-AGENT.md section 0.5 for the full measured picture.)
#
#   What IS true everywhere: the NDK sysroot's libmediandk.so is LINK-TIME only.
#   The implementation that runs comes from /system/lib64/libmediandk.so, and
#   bionic must also resolve its ~25 transitive dependencies.  A successful
#   cross-build therefore proves only that the code compiles and links against
#   the real API surface - never that a decoder works.
#
# Usage:
#   ANDROID_NDK_HOME=/path/to/ndk bash scripts/build-ndk.sh
#   ANDROID_NDK_HOME=... API=29 bash scripts/build-ndk.sh
#
# Output: build-ndk/ (aarch64 Android binaries, including the MediaCodec
# backend).  It does NOT overwrite build/, so the host-native harness keeps
# working.

set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT_DIR:-$REPO/build-ndk}
API=${API:-29}          # 29 matches the reference project; API 28 is the
                        # floor for AMediaFormat_getRect

# Accept every name this variable is known by.  The NDK documents
# ANDROID_NDK_HOME; hand-written environments (including the one this repo was
# last measured with) often export NDK_ROOT instead.  A name mismatch used to
# abort here with "no NDK found" on a machine that plainly had one.
for v in "${ANDROID_NDK_HOME:-}" "${NDK_ROOT:-}" "${ANDROID_NDK_ROOT:-}"; do
    if [ -n "$v" ] && [ -d "$v" ]; then ANDROID_NDK_HOME=$v; break; fi
done

if [ -z "${ANDROID_NDK_HOME:-}" ]; then
    # Conventional locations.  "$HOME"/android-ndk* is a glob on purpose: the
    # real directory is normally android-ndk-r30-beta2, which a bare
    # "$HOME/android-ndk" never matches.
    for cand in /opt/android-ndk /opt/ndk /usr/local/android-ndk \
                "$HOME"/android-ndk* "$HOME"/Android/Sdk/ndk/*; do
        if [ -d "$cand" ] && { [ -e "$cand/toolchains/llvm" ] || [ -e "$cand/source.properties" ]; }; then
            ANDROID_NDK_HOME=$cand
            break
        fi
    done
fi

if [ -z "${ANDROID_NDK_HOME:-}" ] || [ ! -d "$ANDROID_NDK_HOME" ]; then
    cat >&2 <<'EOF'
ANDROID_NDK_HOME is not set and no NDK was found in the usual places.

  export ANDROID_NDK_HOME=/path/to/android-ndk-r29
  bash scripts/build-ndk.sh

Note: an NDK is only needed to build the MediaCodec backend.  The host-native
harness (bash scripts/harness.sh) does not need one.
EOF
    exit 1
fi

TRIPLE="aarch64-linux-android${API}"
PREBUILT_ROOT="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt"

# The host directory is NOT always linux-x86_64.  On an arm64 host the toolchain
# lives in linux-arm64/ (with linux-x86_64 sometimes left as a symlink to it),
# and darwin hosts use darwin-x86_64.  Keep the conventional path as the fast
# case, then search.  -maxdepth 4 from prebuilt/ reaches prebuilt/<host>/bin/<cc>
# (depth 3); a maxdepth of 2 finds nothing at all.
CC="$PREBUILT_ROOT/linux-x86_64/bin/${TRIPLE}-clang"
if [ ! -x "$CC" ]; then
    CC=$(find "$PREBUILT_ROOT" -maxdepth 4 \
              -name "${TRIPLE}-clang" 2>/dev/null | head -1 || true)
fi
if [ -z "${CC:-}" ] || [ ! -x "$CC" ]; then
    echo "cannot find ${TRIPLE}-clang under $ANDROID_NDK_HOME" >&2
    exit 1
fi

if [ -f "$ANDROID_NDK_HOME/source.properties" ]; then
    ver=$(sed -n 's/^Pkg\.Revision *= *//p' "$ANDROID_NDK_HOME/source.properties")
    echo "NDK        $ver"
fi
echo "compiler   $CC"
echo "api        $API"
echo "output     $OUT"
echo

# Remove ONLY our own output directory.  Calling `make clean` here would run
# `rm -rf build`, which is the HOST build the harness depends on - a cross
# build would quietly destroy the native one and the next `harness.sh` run
# would rebuild from scratch or fail outright.
rm -rf "$OUT"

# Only CC is overridden.  Passing CFLAGS on the command line would replace the
# Makefile's own -Iinclude (a command-line assignment beats every assignment in
# the makefile, including +=), which produces a baffling "tva.h not found".
make -C "$REPO" \
     CC="$CC" \
     BUILD=build-ndk \
     OBJ=build-ndk/obj \
     HAVE_MEDIANDK=1

echo
echo "checking the binaries really are Android, not host builds"
#
# This guard exists because the failure it catches is silent and expensive: a
# misconfigured toolchain produces binaries that LINK fine and then cannot run
# at all.  "It built" is not evidence of anything.
#
# It deliberately does NOT use file(1): minimal containers (including the
# Debian proot this was developed against) often do not have it installed, and
# a build script that dies on a missing optional tool is its own bug.
# The interpreter path and libc marker are literal strings, so grep is enough.
# P0-C1 prototype: MediaCodec -> ImageReader -> AHardwareBuffer -> dma-buf.
# Standalone probe, wires into nothing (see tools/image_reader_probe.c).
$CC -O2 -Wall -Wextra -o "$OUT/image-reader-probe" \
    "$REPO/tools/image_reader_probe.c" -lmediandk -landroid
# P0-C2 bridge prototype: ImageReader frame -> UMM registry (lifecycle).
$CC -O2 -Wall -Wextra -I"$REPO/include" -o "$OUT/umm-reader-probe" \
    "$REPO/tools/umm_reader_probe.c" "$REPO/src/accel_umm.c" \
    -lmediandk -landroid
# regression probe for the daemon's AHB -> dma-buf export (fd leak)
$CC -O2 -Wall -Wextra -I"$REPO/include" -I"$REPO/src" -DHAVE_AHB \
    -o "$OUT/dmabuf-leak-probe" "$REPO/tools/dmabuf_leak_probe.c" \
    "$REPO/src/accel_dmabuf.c" -landroid

fail=0
for b in acceld accel-probe accel-client image-reader-probe umm-reader-probe dmabuf-leak-probe; do
    f="$OUT/$b"
    if [ ! -x "$f" ]; then
        echo "  MISSING $b" >&2
        fail=1
        continue
    fi

    interp=""
    grep -aqo '/system/bin/linker64' "$f" && interp=linker64
    grep -aqo '/lib/ld-linux-aarch64.so.1' "$f" && interp="ld-linux-aarch64.so.1"

    if [ "$interp" != "linker64" ]; then
        echo "  $b: NOT an Android binary (interpreter: ${interp:-none found})" >&2
        if grep -aq 'GNU C Library' "$f"; then
            echo "       it is a glibc build.  The compiler is not the NDK one," >&2
            echo "       or CC was overridden after this script set it." >&2
        fi
        fail=1
        continue
    fi
    case "$b" in
        dmabuf-leak-probe) ;;   # pure AHardwareBuffer probe: no mediandk
        *)
            if ! grep -aqo 'libmediandk.so' "$f"; then
                echo "  $b: Android, but does not link libmediandk - the MediaCodec" >&2
                echo "       backend is not actually in this binary." >&2
                fail=1
                continue
            fi
            ;;
    esac

    size=$(stat -c %s "$f" 2>/dev/null || echo '?')
    printf '  %-14s OK  Android PIE aarch64, %s bytes\n' "$b" "$size"
done

if [ "$fail" -ne 0 ]; then
    echo >&2
    echo "Build produced something, but not Android binaries." >&2
    exit 1
fi

cat <<EOF

Built.  Three things a successful link does NOT prove:

  1. That these binaries run on this machine.  Whether a bionic binary executes
     depends on the KERNEL, not on the libc of the rootfs around it.  Probe it:
         LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 ./build-ndk/acceld --list-backends
     (scripts/harness.sh does this probe for you and reports which machine you
     are on, rather than assuming either way.)

  2. That libmediandk can be loaded.  The NDK sysroot copy is link-time only;
     the runtime one is /system/lib64/libmediandk.so, and bionic must also
     resolve its ~25 transitive dependencies.  Where the platform does not
     provide /linkerconfig/ld.config.txt this usually needs:
         export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
     because libandroidicu.so, which libmedia.so needs, lives only in the i18n
     APEX - it is NOT in /system/lib64.

  3. That a decoder can allocate buffers.  create, configure and start can all
     return AMEDIA_OK and the first buffer call still abort in libui with
     "gralloc-mapper is missing": that HAL lives in /vendor, which a proot that
     mounts only /system and /apex cannot see.  Measured on a TMOE proot.

Next, with a real stream to feed (needs accel-client --file first):

  LD_LIBRARY_PATH=/apex/com.android.i18n/lib64 \\
  TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec ./acceld -v -t &
  ./accel-client --file /path/to/real-clip.h264 --codec h264

and confirm, in order:
  1. an ACCEL_KIND_FORMAT frame arrives BEFORE the first video frame
  2. stride/slice_height/crop match what the consumer actually uses
     (stride != width on Qualcomm is NORMAL - width is aligned to 128)
  3. video frames carry kind=ACCEL_KIND_VIDEO and a non-zero seq
  4. at session end, submissions == results
EOF
