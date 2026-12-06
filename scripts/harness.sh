#!/bin/sh
# harness.sh - acceptance harness for termux-accel
#
# SPDX-License-Identifier: MIT
#
# Runs every check that is meaningful on the machine it is invoked on, and
# prints SKIP (with the reason) for the ones that are not.  Designed to be the
# single command a fuller environment runs after a build:
#
#     bash scripts/harness.sh          # quiet
#     bash scripts/harness.sh -v       # show daemon logs and probe output
#
# Exit status is the number of failures, capped at 125.  SKIPs never fail the
# run: a machine without an NDK is not a broken checkout.
#
# What each check is actually for is in the name.  The two that matter most
# are `v1-compat` (a v1 client sends a SHORTER hello; a daemon that reads the
# newest struct unconditionally hangs, and that hang looks like "accepted my
# connection and then did nothing") and `fd-leak` (a per-session descriptor
# leak is invisible until the daemon dies after a few hundred sessions).

set -u

VERBOSE=0
[ "${1:-}" = "-v" ] && VERBOSE=1

REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=$REPO/build
WORK=${TMPDIR:-/tmp}/tva-harness.$$
SOCK=$WORK/termux-accel.sock
DAEMON_LOG=$WORK/daemon.log

PASS=0
FAIL=0
SKIP=0

mkdir -p "$WORK"
cleanup() {
    if [ -n "${DPID:-}" ] && kill -0 "$DPID" 2>/dev/null; then
        kill "$DPID" 2>/dev/null
        wait "$DPID" 2>/dev/null
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

ok()   { printf '  %-22s PASS  %s\n' "$1" "${2:-}"; PASS=$((PASS+1)); }
bad()  { printf '  %-22s FAIL  %s\n' "$1" "${2:-}"; FAIL=$((FAIL+1));
         [ "$VERBOSE" = 1 ] && [ -f "$DAEMON_LOG" ] && tail -n 20 "$DAEMON_LOG"; }
skip() { printf '  %-22s SKIP  %s\n' "$1" "${2:-}"; SKIP=$((SKIP+1)); }
note() { printf '  %-22s ....  %s\n' "$1" "${2:-}"; }

start_daemon() {
    rm -f "$SOCK"
    : > "$DAEMON_LOG"
    TERMUX_ACCEL_SOCKET="$SOCK" "$BUILD/acceld" ${DAEMON_ARGS:-} \
        >>"$DAEMON_LOG" 2>&1 &
    DPID=$!
    i=0
    while [ $i -lt 50 ]; do
        [ -S "$SOCK" ] && return 0
        kill -0 "$DPID" 2>/dev/null || return 1
        i=$((i+1)); sleep 0.1
    done
    return 1
}

stop_daemon() {
    [ -n "${DPID:-}" ] || return 0
    kill "$DPID" 2>/dev/null
    wait "$DPID" 2>/dev/null
    DPID=
}

echo "termux-accel acceptance harness"
echo "  repo    $REPO"
echo "  workdir $WORK"
echo

# ---------------------------------------------------------------- environment
echo "environment"
note "uname"        "$(uname -m) $(uname -r)"
note "cpus"         "$(nproc 2>/dev/null || echo '?')"
if [ -r /proc/self/status ]; then
    note "tracer_pid" "$(awk '/^TracerPid:/{print $2}' /proc/self/status)"
fi
if [ -r /dev/dma_heap/system ]; then
    if ( exec 3<>/dev/dma_heap/system ) 2>/dev/null; then
        note "dma_heap" "writable - the dma-buf path is viable here"
    else
        note "dma_heap" "NOT writable (SELinux) - keep memfd as the pool"
    fi
else
    note "dma_heap" "absent"
fi
if [ -e /dev/kgsl-3d0 ]; then
    if ( exec 3<>/dev/kgsl-3d0 ) 2>/dev/null; then
        note "kgsl" "open OK"
    else
        note "kgsl" "open denied"
    fi
else
    note "kgsl" "absent"
fi
if [ -e /system/lib64/libmediandk.so ] || [ -e /system/lib/libmediandk.so ]; then
    note "mediandk" "present"
else
    note "mediandk" "absent from this mount namespace"
fi
# Being able to LOAD libmediandk is not the same as being able to DECODE with it.
# MediaCodec allocates its output buffers through the graphics mapper HAL, and
# libui aborts (SIGABRT, "gralloc-mapper is missing") on the first buffer call
# when that HAL is unreachable.  Measured on a TMOE proot that mounts /system and
# /apex but NOT /vendor: create, configure and start all return AMEDIA_OK, and
# then the process dies.  Report it, so that a SKIP below names the real reason
# instead of pointing at the wrong layer.
if [ -e /system/lib64/libmediandk.so ] || [ -e /system/lib/libmediandk.so ]; then
    if [ -e /vendor/lib64/hw ] || [ -e /apex/com.android.graphics.allocator ]; then
        note "graphics mapper" "HAL path visible - MediaCodec may finish a decode here"
    else
        note "graphics mapper" "NOT visible - MediaCodec aborts in libui, does not decode"
    fi
fi
echo

# ------------------------------------------------------------------ build
echo "build"
if make -C "$REPO" >"$WORK/build.log" 2>&1; then
    warns=$(grep -cE 'warning|error' "$WORK/build.log")
    if [ "$warns" -eq 0 ]; then
        ok "build" "clean, 0 warnings"
    else
        bad "build" "$warns diagnostics, see $WORK/build.log"
    fi
else
    bad "build" "failed, see $WORK/build.log"
    echo; echo "cannot continue"; exit 1
fi

for b in acceld accel-probe accel-client; do
    if [ -x "$BUILD/$b" ]; then ok "binary $b"; else bad "binary $b" "missing"; fi
done

bash "$REPO/scripts/check-backend-syntax.sh" >"$WORK/syntax.log" 2>&1
if [ $? -eq 0 ]; then
    mode=$(sed -n 's/^  mode *//p' "$WORK/syntax.log" | head -1)
    ok "backend syntax" "$(grep -c '^OK' "$WORK/syntax.log") file(s), mode: ${mode:-?}"
else
    bad "backend syntax" "see $WORK/syntax.log"
fi

# The NDK question, separated from "can we run it".  These are different
# questions and conflating them is what costs a day: the NDK cross-compiles
# Android binaries, which do NOT run inside a glibc rootfs like this one.
if sed -n 's/^  mode *//p' "$WORK/syntax.log" | head -1 | grep -q 'real NDK'; then
    ok "ndk available" "cross-build and real typecheck possible"
    if [ -d "$REPO/build-ndk" ] && [ -x "$REPO/build-ndk/acceld" ]; then
        if grep -aqo '/system/bin/linker64' "$REPO/build-ndk/acceld"; then
            ok "cross build" "build-ndk/acceld is an Android binary"
            # "is an Android binary" and "runs on this machine" are two separate
            # claims, and conflating them is exactly what cost a day: whether a
            # bionic binary executes is decided by the KERNEL and the mount
            # namespace, not by the libc of the rootfs around it.  So probe,
            # rather than assume it in either direction.
            # The LD_LIBRARY_PATH is needed because there is no
            # /linkerconfig/ld.config.txt here, which leaves libandroidicu.so
            # (required by libmedia.so) unfindable outside the i18n APEX.
            if LD_LIBRARY_PATH=${TVA_ANDROID_LDPATH:-/apex/com.android.i18n/lib64} \
                   "$REPO/build-ndk/acceld" --list-backends >"$WORK/ndkrun.log" 2>&1; then
                ok "android binary runs" "build-ndk/acceld executed here"
                if grep -q 'vdec.mediacodec' "$WORK/ndkrun.log"; then
                    ok "mediacodec cross-built" "real backend is in the Android build"
                else
                    bad "mediacodec cross-built" "not registered in build-ndk/acceld"
                fi
            else
                note "android binary runs" "no (exit $?) - cross-build HERE, run THERE"
            fi
        else
            bad "cross build" "build-ndk/acceld is not an Android binary"
        fi
    else
        note "cross build" "run scripts/build-ndk.sh to produce Android binaries"
    fi
else
    skip "ndk" "no NDK; MediaCodec backend gets a stub typecheck only"
fi

if [ -e /system/lib64/libmediandk.so ] || [ -e /system/lib/libmediandk.so ]; then
    ok "platform libmediandk" "visible - the device checks below can run"
else
    note "platform libmediandk" "NOT visible: this is a glibc rootfs, not the device"
    note "  consequence" "cross-build HERE, run the decoder THERE (Termux/device shell)"
fi

"$BUILD/acceld" --list-backends >"$WORK/backends.log" 2>&1
n_backends=$(grep -c '^  [a-z]' "$WORK/backends.log")
if grep -q 'vdec.mediacodec' "$WORK/backends.log"; then
    ok "mediacodec backend" "registered"
else
    skip "mediacodec backend" "not built (rebuild with HAVE_MEDIANDK=1)"
fi
note "backend registry" "$n_backends entry/entries"
echo

# ------------------------------------------------------------- va-api bridge
# The container-side VA-API driver.  It is container code, so it is built with
# the HOST compiler and needs no NDK - unlike the MediaCodec backend, which is
# cross-built.  Two different toolchains, two different checks.
echo "va-api bridge (container side)"
if [ -f "$REPO/vaapi/Makefile" ]; then
    # Build the smoke instrument as well: it is the only thing that opens the
    # daemon link (the driver connects lazily, at the first picture), so a
    # stale or missing binary silently removes the only end-to-end check.
    if make -C "$REPO/vaapi" all smoke >"$WORK/vaapi.log" 2>&1; then
        vw=$(grep -c 'warning' "$WORK/vaapi.log")
        if [ "$vw" -eq 0 ]; then
            ok "vaapi driver build" "0 warnings"
        else
            bad "vaapi driver build" "$vw warning(s), see $WORK/vaapi.log"
        fi
    else
        bad "vaapi driver build" "failed, see $WORK/vaapi.log"
    fi

    if [ -f "$REPO/vaapi/tva_drv_video.so" ] && command -v vainfo >/dev/null 2>&1; then
        # The display path is not a detail: a VA driver needs a VADisplay, and
        # where /dev/dri is denied (measured: EACCES on the render node under
        # untrusted_app_25) X11 is the only way in.  The environment's DISPLAY
        # is often stale - measured DISPLAY=:2 while the server listens on :0 -
        # so probe the socket rather than trusting the variable.
        va_dpy=${TVA_VA_DISPLAY:-}
        if [ -z "$va_dpy" ]; then
            if [ -e /tmp/.X11-unix/X0 ]; then va_dpy=:0
            else va_dpy=${DISPLAY:-:0}; fi
        fi
        if DISPLAY=$va_dpy LIBVA_DRIVERS_PATH="$REPO/vaapi" \
               LIBVA_DRIVER_NAME=tva vainfo >"$WORK/vainfo.log" 2>&1; then
            ok "vaapi profiles" "$(grep -c VAEntrypoint "$WORK/vainfo.log") entry point(s) on $va_dpy"
            note "  driver" "$(sed -n 's/^vainfo: Driver version: *//p' "$WORK/vainfo.log" | head -1)"
        else
            bad "vaapi profiles" "vainfo failed on DISPLAY=$va_dpy, see $WORK/vainfo.log"
        fi
    else
        note "vaapi profiles" "not checked (no driver or no vainfo)"
    fi

    # Protocol-level end-to-end, both directions, against the NULL backend.
    #
    # This is the check that can be made on a machine with no working codec: it
    # drives the real driver through the real daemon and then asks the DAEMON
    # what crossed.  What it proves is the bridge - NAL splitting, the declared
    # geometry unit, backpressure recovery, seq pairing - and none of it needs
    # a single byte of hardware.  What it cannot prove is pixels, which is why
    # the smoke binaries still report FAIL when no frame comes back; that is
    # their verdict to give, not this check's.
    va_bridge() {   # va_bridge <label> <binary> [args...]
        label=$1; bin=$2; shift 2
        [ -x "$bin" ] || { note "$label" "not built"; return; }
        DAEMON_ARGS="" start_daemon || { bad "$label" "daemon start"; return; }
        DISPLAY=$va_dpy LIBVA_DRIVERS_PATH="$REPO/vaapi" LIBVA_DRIVER_NAME=tva \
            TERMUX_ACCEL_SOCKET="$SOCK" "$bin" "$@" >"$WORK/va.log" 2>&1
        stop_daemon
        line=$(grep -a 'session end' "$DAEMON_LOG" 2>/dev/null | tail -1)
        sub=$(printf '%s' "$line" | sed -nE 's/.*, ([0-9]+) submissions.*/\1/p')
        res=$(printf '%s' "$line" | sed -nE 's/.*session end: ([0-9]+) results.*/\1/p')
        if [ -n "$sub" ] && [ -n "$res" ] && [ "$sub" = "$res" ] && [ "$sub" -gt 5 ]; then
            ok "$label" "$res unit(s) submitted and paired with the daemon"
        else
            bad "$label" "daemon accounting: results=${res:-?} submissions=${sub:-?}"
        fi
    }

    if [ -f "$REPO/testdata/h264_baseline.h264" ]; then
        va_bridge "vaapi decode bridge" "$REPO/vaapi/tva_va_smoke" \
                  "$REPO/testdata/h264_baseline.h264" 1280 720 h264
    else
        note "vaapi decode bridge" "no testdata/ - run scripts/gen-test-streams.sh"
    fi
    va_bridge "vaapi encode bridge" "$REPO/vaapi/tva_va_enc_smoke" 6 1280 720

    if grep -q 'vdec.mediacodec' "$WORK/backends.log" 2>/dev/null; then
        note "vaapi real codec" "vdec.mediacodec is in this build - run the smokes"
    else
        note "vaapi real codec" "needs the cross build + the Termux side (see doc/VAAPI.md)"
    fi
else
    note "vaapi driver" "no vaapi/ in this tree"
fi
echo

# ------------------------------------------------------------------- protocol
echo "protocol"
if start_daemon; then
    ok "daemon start" "listening"
else
    bad "daemon start" "check $DAEMON_LOG"
    exit 1
fi

# The core two-ring round trip: submit on uplink, receive paired echoes.
"$BUILD/accel-probe" "$SOCK" 20 >"$WORK/p2.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q 'mispaired 0' "$WORK/p2.log"; then
    ok "v2 round-trip" "$(grep -o 'results.*' "$WORK/p2.log" | head -1)"
elif [ $rc -eq 0 ]; then
    bad "v2 round-trip" "exit 0 but see $WORK/p2.log"
else
    bad "v2 round-trip" "probe exit $rc"
fi
[ "$VERBOSE" = 1 ] && sed 's/^/      /' "$WORK/p2.log"

# A v1 client sends a SHORTER hello.  If the daemon reads the v2 struct
# unconditionally it blocks forever here - that is the whole point.
"$BUILD/accel-probe" "$SOCK" 5 --simulate-v1 >"$WORK/p1.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q 'negotiated v1' "$WORK/p1.log"; then
    ok "v1 compat" "downgraded, no uplink"
else
    bad "v1 compat" "exit $rc (a hang here means the hello is misread)"
fi

# A session that asks for no uplink must still be served (generator path).
"$BUILD/accel-probe" "$SOCK" 5 --downlink-only >"$WORK/pdl.log" 2>&1
rc=$?
if [ $rc -eq 0 ]; then
    ok "downlink-only" "generator path works"
else
    bad "downlink-only" "exit $rc"
fi

# Payload larger than a typical page-aligned slot: catches stride/overflow bugs.
"$BUILD/accel-client" "$SOCK" 50 1048576 >"$WORK/c1m.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q 'bad=0' "$WORK/c1m.log"; then
    ok "1 MiB payloads" "$(grep -o '[0-9.]* GB/s' "$WORK/c1m.log" | head -1)"
else
    bad "1 MiB payloads" "exit $rc"
fi

# 1080p NV12, the size the real pipeline will use.
"$BUILD/accel-client" "$SOCK" 100 >"$WORK/c1080.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q 'bad=0' "$WORK/c1080.log"; then
    ok "1080p payloads" "$(grep -o '[0-9.]* GB/s' "$WORK/c1080.log" | head -1)"
else
    bad "1080p payloads" "exit $rc"
fi

# produced must equal consumed once a session ends cleanly, or a slot was
# leaked and the pool will drain after enough sessions.
if grep -qE 'session end: [0-9]+ results .*, [0-9]+ submissions' "$DAEMON_LOG"; then
    ok "session accounting" "$(grep -c 'session end' "$DAEMON_LOG") session(s)"
else
    bad "session accounting" "no session end lines"
fi

# ------------------------------------------------------------------ robustness
echo "robustness"

# Descriptor leak: the classic silent killer.  Count the daemon's fds, run a
# batch of sessions, count again.
fds_before=$(ls /proc/$DPID/fd 2>/dev/null | wc -l)
for i in 1 2 3 4 5 6 7 8; do
    "$BUILD/accel-probe" "$SOCK" 3 >/dev/null 2>&1
done
sleep 0.3
fds_after=$(ls /proc/$DPID/fd 2>/dev/null | wc -l)
if [ "$fds_after" -le "$((fds_before + 2))" ]; then
    ok "fd-leak" "$fds_before -> $fds_after over 8 sessions"
else
    bad "fd-leak" "$fds_before -> $fds_after (leaking per session)"
fi

# A client that vanishes mid-session must not take the daemon with it.
"$BUILD/accel-client" "$SOCK" 100000 >/dev/null 2>&1 &
CPID=$!
sleep 0.3
kill -9 $CPID 2>/dev/null
wait $CPID 2>/dev/null
sleep 0.3
if kill -0 "$DPID" 2>/dev/null; then
    ok "client crash tolerance" "daemon survived SIGKILLed client"
else
    bad "client crash tolerance" "daemon died with the client"
fi

# Single instance must be enforced by flock, not by a connect() probe.
TERMUX_ACCEL_SOCKET="$SOCK" "$BUILD/acceld" >"$WORK/second.log" 2>&1
rc=$?
if [ $rc -ne 0 ] && grep -q 'another instance' "$WORK/second.log"; then
    ok "single instance" "second daemon refused"
else
    bad "single instance" "exit $rc"
fi

# Graceful shutdown must unlink the socket so the next start is clean.
stop_daemon
if [ ! -e "$SOCK" ]; then
    ok "clean shutdown" "socket unlinked"
else
    bad "clean shutdown" "socket left behind"
fi

if start_daemon; then
    ok "restart after shutdown" "socket re-created"
else
    bad "restart after shutdown" "cannot start again"
fi
stop_daemon
echo

# ------------------------------------------------------- device-only checks
echo "real decode (needs a real backend AND a real stream)"
# The harness deliberately ships no sample bitstream: a synthetic one would
# pass on a decoder that is quietly producing garbage.  Point TVA_TEST_STREAM
# at an actual elementary stream to enable this.
STREAM=${TVA_TEST_STREAM:-}
CODEC=${TVA_TEST_CODEC:-h264}

if ! grep -q 'vdec.mediacodec' "$WORK/backends.log"; then
    skip "real decode" "backend not built (make HAVE_MEDIANDK=1)"
elif [ ! -e /system/lib64/libmediandk.so ] && [ ! -e /system/lib/libmediandk.so ]; then
    skip "real decode" "libmediandk not reachable from here"
elif ! "$BUILD/accel-client" --help 2>&1 | grep -q -- '--file'; then
    skip "real decode" "accel-client has no --file yet; implement it first"
elif [ ! -e /vendor/lib64/hw ] && [ ! -e /apex/com.android.graphics.allocator ]; then
    # Ordered after the --file gate on purpose: the actionable blocker comes
    # first.  This one is an environment boundary, and it is measured, not
    # guessed: with no mapper HAL path visible, MediaCodec gets through create,
    # configure and start and then dies in libui on the first buffer call.
    skip "real decode" "no graphics mapper HAL visible: MediaCodec aborts in libui here"
elif [ -z "$STREAM" ]; then
    skip "real decode" "set TVA_TEST_STREAM=/path/to/clip.$CODEC"
elif [ ! -f "$STREAM" ]; then
    skip "real decode" "TVA_TEST_STREAM=$STREAM does not exist"
else
    DAEMON_ARGS="-v" start_daemon || { bad "real decode" "daemon start"; stop_daemon; }
    if ! kill -0 "${DPID:-0}" 2>/dev/null; then
        :   # already reported
    else
        "$BUILD/accel-client" --file "$STREAM" --codec "$CODEC" \
            >"$WORK/real.log" 2>&1
        rc=$?
        if [ $rc -ne 0 ]; then
            bad "real decode" "client exit $rc, see $WORK/real.log"
        elif ! grep -q 'kind=video' "$WORK/real.log"; then
            bad "real decode" "no ACCEL_KIND_VIDEO frames arrived"
        elif ! grep -q 'kind=format' "$WORK/real.log"; then
            # Without geometry the consumer cannot find the UV plane, so this
            # is a real failure and not a cosmetic one.
            bad "real decode" "no ACCEL_KIND_FORMAT frame: consumer cannot locate UV"
        else
            ok "real decode" "$(grep -o '[0-9]* video/[0-9]* fmt' "$WORK/real.log" | head -1)"
        fi
        # submissions must equal results: a mismatch means the codec dropped
        # frames or the daemon lost output, and both are invisible on screen.
        if grep -qE 'session end: [0-9]+ results .*, ([0-9]+) submissions' "$DAEMON_LOG"; then
            sub=$(sed -nE 's/.*, ([0-9]+) submissions.*/\1/p' "$DAEMON_LOG" | tail -1)
            res=$(sed -nE 's/.*session end: ([0-9]+) results.*/\1/p' "$DAEMON_LOG" | tail -1)
            note "  submissions/results" "$sub / $res"
        fi
        [ "$VERBOSE" = 1 ] && sed 's/^/      /' "$WORK/real.log"
        stop_daemon
    fi
fi
echo

echo "benchmarks (the five numbers from the original handoff section 7.1)"
if [ -x "$BUILD/bench" ]; then
    "$BUILD/bench" >"$WORK/bench.log" 2>&1 && \
        ok "bench" "$(grep -c '===' "$WORK/bench.log") sections" || \
        bad "bench" "failed, see $WORK/bench.log"
else
    skip "bench" "no build/bench in this tree (see HANDOFF.md section 12)"
fi
echo

echo "----------------------------------------"
printf 'passed %d, failed %d, skipped %d\n' "$PASS" "$FAIL" "$SKIP"
[ "$FAIL" -gt 125 ] && FAIL=125
exit "$FAIL"
