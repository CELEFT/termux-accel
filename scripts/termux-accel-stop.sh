#!/bin/sh
# termux-accel-stop - stop acceld gracefully.
#
# SIGTERM lets the daemon unlink its socket and wind down live sessions (it
# waits up to ~5 s for them).  We confirm the process is gone before claiming
# success, and only escalate to SIGKILL when it is genuinely stuck.

set -u

SOCK=${TERMUX_ACCEL_SOCKET:-${TERMUX_ACCEL_SOCKET_DIR:-${TMPDIR:-/data/data/com.termux/files/usr/tmp}/termux-accel}/termux-accel.sock}

if ! pgrep -x acceld >/dev/null 2>&1; then
    echo "acceld is not running"
    rm -f "$SOCK"
    exit 0
fi

pkill -TERM -x acceld

i=0
while [ "$i" -lt 10 ]; do
    if ! pgrep -x acceld >/dev/null 2>&1; then
        echo "acceld stopped"
        rm -f "$SOCK"
        exit 0
    fi
    sleep 1
    i=$((i + 1))
done

echo "acceld did not exit within 10s; sending SIGKILL" >&2
pkill -KILL -x acceld 2>/dev/null
sleep 1
rm -f "$SOCK"
exit 1
