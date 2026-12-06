#!/bin/sh
# termux-accel-watchdog - keep acceld healthy.
#
# Every interval it runs the real probe: connect, hello, receive the fd
# handoff, count and verify frames.  Process liveness cannot catch the
# "alive and answering, producing nothing" class; only a real session can.
#
# Probe exit codes and how they are handled:
#   0  healthy              -> reset counters
#   1  endpoint missing     -> failure (down / socket gone)
#   2  handshake failed     -> failure (alive but not serving)
#   4  corrupt frames       -> failure (a real bug; restarting may help)
#   7  endpoint mismatch    -> WARN ONLY, never restart.  The path does not
#                             lead to the endpoint that answered; that is a
#                             mount problem, and restarting cannot fix it.
#                             Restarting here just adds churn on top of a
#                             configuration fault.
#   8  zero frames          -> failure (the sneaky class)
#   3  usage error          -> logged, not counted (bad installation)
#
# After MAX_FAILS consecutive failures the daemon is restarted.  After
# COOLDOWN restarts without ever seeing a healthy probe the watchdog stops
# restarting and waits for a human, so a genuinely broken build cannot spin
# the device.
#
# Environment:
#   TERMUX_ACCEL_WD_INTERVAL  probe interval seconds      (default 5)
#   TERMUX_ACCEL_WD_MAX_FAILS failures before restart     (default 5)
#   TERMUX_ACCEL_WD_COOLDOWN  restarts before pausing     (default 10)
#   TERMUX_ACCEL_WD_GRACE     seconds before first restart allowed (45)
#   TERMUX_ACCEL_LOG          watchdog log file

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)

if [ -n "${TERMUX_ACCEL_PROBE:-}" ]; then
    PROBE=$TERMUX_ACCEL_PROBE
elif command -v accel-probe >/dev/null 2>&1; then
    PROBE=$(command -v accel-probe)
else
    PROBE="$SCRIPT_DIR/../build/accel-probe"
fi

if command -v termux-accel-start >/dev/null 2>&1; then
    START=termux-accel-start
else
    START="$SCRIPT_DIR/termux-accel-start.sh"
fi

SOCK=${TERMUX_ACCEL_SOCKET:-${TERMUX_ACCEL_SOCKET_DIR:-${TMPDIR:-/data/data/com.termux/files/usr/tmp}/termux-accel}/termux-accel.sock}
SOCK_DIR=$(dirname "$SOCK")
LOG=${TERMUX_ACCEL_LOG:-$SOCK_DIR/termux-accel-watchdog.log}

INTERVAL=${TERMUX_ACCEL_WD_INTERVAL:-5}
MAX_FAILS=${TERMUX_ACCEL_WD_MAX_FAILS:-5}
COOLDOWN=${TERMUX_ACCEL_WD_COOLDOWN:-10}
GRACE=${TERMUX_ACCEL_WD_GRACE:-45}

# Single-instance guard via an atomic mkdir.  The lock lives inside the
# socket directory on purpose: Termux wipes $TMPDIR when its service is
# destroyed, and a wiped lock is harmless - unlike a stale lock outside it.
LOCKDIR="$SOCK_DIR/watchdog.lock"
if ! mkdir "$LOCKDIR" 2>/dev/null; then
    echo "another watchdog appears to be running ($LOCKDIR), exiting" >&2
    exit 1
fi
trap 'rmdir "$LOCKDIR" 2>/dev/null' EXIT INT TERM

mkdir -p "$SOCK_DIR"

fail_count=0
restarts=0
start_ts=$(date +%s)

log() {
    echo "$(date '+%Y-%m-%d %H:%M:%S') watchdog: $*" >>"$LOG"
}

log "started (interval=${INTERVAL}s max_fails=${MAX_FAILS} cooldown=${COOLDOWN} grace=${GRACE}s endpoint=$SOCK)"

while :; do
    "$PROBE" "$SOCK" >/dev/null 2>&1
    rc=$?

    case $rc in
    0)
        if [ "$fail_count" -gt 0 ] || [ "$restarts" -gt 0 ]; then
            log "healthy again (frames verified), failures=$fail_count restarts=$restarts"
        fi
        fail_count=0
        restarts=0
        start_ts=$(date +%s)
        ;;
    7)
        log "WARN: endpoint inode mismatch (rc=7) - mount/configuration problem," \
            "not restarting; make both sides stat the same socket"
        ;;
    3)
        log "probe usage error (rc=3); check the accel-probe installation"
        ;;
    1|2|4|8)
        fail_count=$((fail_count + 1))
        case $rc in
        1) reason="endpoint missing / connect failed" ;;
        2) reason="handshake or fd handoff failed (alive but not serving)" ;;
        4) reason="frames arrived but failed verification" ;;
        8) reason="handshake ok but zero frames (not producing)" ;;
        esac
        log "probe failure #$fail_count/$MAX_FAILS: $reason"

        if [ "$fail_count" -ge "$MAX_FAILS" ]; then
            now=$(date +%s)
            if [ $((now - start_ts)) -lt "$GRACE" ]; then
                log "grace period not elapsed, skipping restart"
            elif [ "$restarts" -ge "$COOLDOWN" ]; then
                log "restart limit ($COOLDOWN) reached without recovery, paused - manual intervention required"
                sleep 300
            else
                log "restarting acceld (restart #$((restarts + 1)))"
                if "$START" >>"$LOG" 2>&1; then
                    log "restart completed, re-probing"
                else
                    log "restart script failed"
                fi
                restarts=$((restarts + 1))
                fail_count=0
                start_ts=$(date +%s)
            fi
        fi
        ;;
    *)
        log "unknown probe exit code $rc, counted as failure"
        fail_count=$((fail_count + 1))
        ;;
    esac

    sleep "$INTERVAL"
done
