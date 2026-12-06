#!/usr/bin/env bash
# check-backend-syntax.sh - typecheck the device-only backends.
#
# SPDX-License-Identifier: MIT
#
# backend_*.c needs headers that only exist with the NDK.  Without this script
# those files are never compiled on a plain host, so a typo can sit in the tree
# for weeks and only surface during someone's cross build.
#
# Two modes, and it always says which one it used:
#
#   real NDK   headers come from $ANDROID_NDK_HOME and the NDK clang compiler
#              is used.  This is a genuine typecheck against the real API:
#              wrong argument counts, wrong types, and any NDK function whose
#              signature we got wrong ARE caught.
#
#   stubs      generates minimal headers describing just the API surface the
#              backends use and compiles with the host compiler.  Catches
#              typos, missing declarations and signedness problems - but NOT
#              anything about the real NDK, because the stub itself could be
#              wrong.
#
# Neither mode can tell you whether the backend WORKS.  That needs a device.
#
# Usage: bash scripts/check-backend-syntax.sh
# Exit: 0 clean, 1 a file failed to compile, 2 nothing to check

set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
STUB=${TMPDIR:-/tmp}/tva-ndkstub

# ---- locate an NDK ---------------------------------------------------------
find_ndk() {
    # Three names for the same thing are in the wild: the NDK's own docs use
    # ANDROID_NDK_HOME, hand-written environments (including the one this repo
    # was last measured with) often export NDK_ROOT, and Gradle-era setups use
    # ANDROID_NDK_ROOT.  Accept all three - failing on a name mismatch is a
    # pure waste of a day, and it silently degrades to stub mode.
    for v in "${ANDROID_NDK_HOME:-}" "${NDK_ROOT:-}" "${ANDROID_NDK_ROOT:-}"; do
        [ -n "$v" ] && [ -d "$v" ] && { echo "$v"; return; }
    done
    # The glob matters: the directory is normally android-ndk-r30-beta2, which
    # a bare "$HOME/android-ndk" never matches.
    for c in /opt/android-ndk /opt/ndk /usr/local/android-ndk \
             "$HOME"/android-ndk* "$HOME"/Android/Sdk/ndk/*; do
        [ -d "$c" ] && { echo "$c"; return; }
    done
}

NDK=$(find_ndk || true)
API=${API:-29}
NDK_CC=""
NDK_INC=""

if [ -n "${NDK:-}" ]; then
    # -maxdepth 4 from prebuilt/ reaches prebuilt/<host>/bin/<cc>, which is
    # depth 3.  Do not lower it: a maxdepth of 2 finds nothing at all.
    NDK_CC=$(find "$NDK/toolchains/llvm/prebuilt" -maxdepth 4 \
                  -name "aarch64-linux-android${API}-clang" 2>/dev/null | head -1 || true)
    # Derive the sysroot from the compiler we actually found instead of
    # hardcoding linux-x86_64: on an arm64 host the toolchain lives in
    # linux-arm64/ and only sometimes has a linux-x86_64 symlink next to it.
    if [ -n "${NDK_CC:-}" ]; then
        NDK_INC=$(cd "$(dirname "$NDK_CC")/../sysroot/usr/include" 2>/dev/null && pwd || true)
    fi
    [ -n "${NDK_INC:-}" ] && [ -d "$NDK_INC" ] || NDK_INC=""
fi

if [ -n "$NDK_CC" ] && [ -x "$NDK_CC" ] && [ -n "$NDK_INC" ]; then
    MODE="real NDK"
    CC=$NDK_CC
    EXTRA=(-I"$NDK_INC")
    NOTE="headers: $NDK_INC"
else
    MODE="stubs"
    CC=${CC:-gcc}
    EXTRA=(-I"$STUB")
    NOTE="generated stub headers (install the NDK for a real typecheck)"
fi

# ---- stub headers (only needed in stub mode) -------------------------------
make_stubs() {
    mkdir -p "$STUB/media"
    cat > "$STUB/media/NdkMediaFormat.h" <<'EOF'
#ifndef TVA_STUB_NDKMEDIAFORMAT_H
#define TVA_STUB_NDKMEDIAFORMAT_H
#include <stdint.h>
#include <stdbool.h>
typedef struct AMediaFormat AMediaFormat;
AMediaFormat *AMediaFormat_new(void);
void AMediaFormat_delete(AMediaFormat *);
bool AMediaFormat_setString(AMediaFormat *, const char *, const char *);
bool AMediaFormat_setInt32 (AMediaFormat *, const char *, int32_t);
bool AMediaFormat_getInt32 (AMediaFormat *, const char *, int32_t *);
bool AMediaFormat_getRect  (AMediaFormat *, const char *, int32_t *, int32_t *, int32_t *, int32_t *);
extern const char AMEDIAFORMAT_KEY_MIME[];
extern const char AMEDIAFORMAT_KEY_WIDTH[];
extern const char AMEDIAFORMAT_KEY_HEIGHT[];
extern const char AMEDIAFORMAT_KEY_MAX_INPUT_SIZE[];
extern const char AMEDIAFORMAT_KEY_MAX_WIDTH[];
extern const char AMEDIAFORMAT_KEY_MAX_HEIGHT[];
extern const char AMEDIAFORMAT_KEY_STRIDE[];
extern const char AMEDIAFORMAT_KEY_SLICE_HEIGHT[];
extern const char AMEDIAFORMAT_KEY_COLOR_FORMAT[];
extern const char AMEDIAFORMAT_KEY_DISPLAY_CROP[];
#endif
EOF
    cat > "$STUB/media/NdkMediaCodec.h" <<'EOF'
#ifndef TVA_STUB_NDKMEDIACODEC_H
#define TVA_STUB_NDKMEDIACODEC_H
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>
#include <media/NdkMediaFormat.h>
typedef int32_t media_status_t;
#define AMEDIA_OK 0
typedef struct AMediaCodec AMediaCodec;
typedef struct ANativeWindow ANativeWindow;
typedef struct AMediaCrypto AMediaCrypto;
typedef struct AMediaCodecBufferInfo {
    int32_t  offset;
    int32_t  size;
    int64_t  presentationTimeUs;
    uint32_t flags;
} AMediaCodecBufferInfo;
#define AMEDIACODEC_INFO_TRY_AGAIN_LATER        (-1)
#define AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED  (-2)
#define AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED (-3)
AMediaCodec *AMediaCodec_createDecoderByType(const char *);
media_status_t AMediaCodec_configure(AMediaCodec *, const AMediaFormat *, ANativeWindow *, AMediaCrypto *, uint32_t);
media_status_t AMediaCodec_start(AMediaCodec *);
media_status_t AMediaCodec_stop(AMediaCodec *);
media_status_t AMediaCodec_delete(AMediaCodec *);
media_status_t AMediaCodec_flush(AMediaCodec *);
ssize_t   AMediaCodec_dequeueInputBuffer(AMediaCodec *, int64_t);
uint8_t  *AMediaCodec_getInputBuffer(AMediaCodec *, size_t, size_t *);
media_status_t AMediaCodec_queueInputBuffer(AMediaCodec *, size_t, off_t, size_t, uint64_t, uint32_t);
ssize_t   AMediaCodec_dequeueOutputBuffer(AMediaCodec *, AMediaCodecBufferInfo *, int64_t);
uint8_t  *AMediaCodec_getOutputBuffer(AMediaCodec *, size_t, size_t *);
media_status_t AMediaCodec_releaseOutputBuffer(AMediaCodec *, size_t, bool);
AMediaFormat *AMediaCodec_getOutputFormat(AMediaCodec *);
#endif
EOF
}
[ "$MODE" = "stubs" ] && make_stubs

echo "backend syntax check"
echo "  mode      $MODE"
echo "  compiler  $CC"
echo "  $NOTE"
echo

shopt -s nullglob
files=("$REPO"/src/backend_*.c)
if [ ${#files[@]} -eq 0 ]; then
    echo "no backend_*.c found" >&2
    exit 2
fi

rc=0
for f in "${files[@]}"; do
    name=$(basename "$f")
    log=$(mktemp)
    if "$CC" -fsyntax-only -I"$REPO/include" "${EXTRA[@]}" \
             -std=c11 -Wall -Wextra "$f" 2>"$log"; then
        # -Wall -Wextra as warnings only: a clean pass means no diagnostics.
        if [ -s "$log" ]; then
            echo "WARN $name"; sed 's/^/     /' "$log"; rc=1
        else
            echo "OK   $name"
        fi
    else
        echo "FAIL $name" >&2
        sed 's/^/     /' "$log" >&2
        rc=1
    fi
    rm -f "$log"
done

echo
[ "$rc" -eq 0 ] && echo "backend syntax: clean ($MODE)" || echo "backend syntax: PROBLEMS (see above)" >&2
exit $rc
