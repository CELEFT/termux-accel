#!/bin/sh
# termux-accel-start - start acceld, reusing it if it is already healthy.
#
# Deliberately does NOT just check "is the process alive".  It runs the real
# probe, which opens a session, receives the fd handoff and verifies decoded
# frames.  A daemon that answers but produces nothing is treated as down,
# because that is exactly the failure mode that makes a naive watchdog lie.
#
# Environment:
#   TERMUX_ACCEL_SOCKET / TERMUX_ACCEL_SOCKET_DIR   endpoint overrides
#   TERMUX_ACCEL_LOG        log file (default: inside the socket directory)
#   TERMUX_ACCEL_START_WAIT seconds to wait for readiness (default 10)
#   TERMUX_ACCEL_ARGS       extra arguments passed to acceld
#   TERMUX_ACCEL_BIN        path to acceld      (default: $PATH, then build/)
#   TERMUX_ACCEL_PROBE      path to accel-probe (default: $PATH, then build/)

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)

if [ -n "${TERMUX_ACCEL_BIN:-}" ]; then
    BIN=$TERMUX_ACCEL_BIN
elif command -v acceld >/dev/null 2>&1; then
    BIN=$(command -v acceld)
else
    BIN="$SCRIPT_DIR/../build/acceld"
fi

if [ -n "${TERMUX_ACCEL_PROBE:-}" ]; then
    PROBE=$TERMUX_ACCEL_PROBE
elif command -v accel-probe >/dev/null 2>&1; then
    PROBE=$(command -v accel-probe)
else
    PROBE="$SCRIPT_DIR/../build/accel-probe"
fi

# Endpoint resolution mirrors the daemon.
SOCK=${TERMUX_ACCEL_SOCKET:-${TERMUX_ACCEL_SOCKET_DIR:-${TMPDIR:-/data/data/com.termux/files/usr/tmp}/termux-accel}/termux-accel.sock}
SOCK_DIR=$(dirname "$SOCK")
LOG=${TERMUX_ACCEL_LOG:-$SOCK_DIR/termux-accel.log}
WAIT=${TERMUX_ACCEL_START_WAIT:-10}
ARGS=${TERMUX_ACCEL_ARGS:-}

[ -x "$BIN" ] || { echo "acceld not found or not executable: $BIN" >&2; exit 1; }

probe() {
    [ -S "$SOCK" ] || return 1
    "$PROBE" "$SOCK" 5 >/dev/null 2>&1
}

# 1. Already healthy?  Reuse it.
if probe; then
    echo "acceld already serving $SOCK, reusing"
    exit 0
fi

# 2. Not serving.  Clear anything stale, then start fresh.
pkill -x acceld 2>/dev/null
sleep 1

mkdir -p "$SOCK_DIR"

# shellcheck disable=SC2086
nohup "$BIN" $ARGS >>"$LOG" 2>&1 &
echo "acceld starting, log: $LOG"

# 3. Wait for the socket AND for a real end-to-end session.
i=0
while [ "$i" -lt "$WAIT" ]; do
    if [ -S "$SOCK" ]; then
        sleep 1
        if probe; then
            echo "acceld is ready: $SOCK"
            exit 0
        fi
    fi
    i=$((i + 1))
    sleep 1
done

echo "acceld did not become ready within ${WAIT}s; last log lines:" >&2
tail -n 30 "$LOG" >&2 2>/dev/null
exit 1
