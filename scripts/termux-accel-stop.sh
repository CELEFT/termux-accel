#!/bin/sh
# termux-accel-stop - stop acceld gracefully.
#
# SIGTERM lets the daemon unlink its socket and wind down live sessions (it
# waits up to ~5 s for them).  We confirm the process is gone before claiming
# success, and only escalate to SIGKILL when it is genuinely stuck.

set -u

# Resolve the endpoint the same way acceld / termux-accel-start do:
# environment > config file socket > default.  See doc/CONFIG-DESIGN.md.
CFG_FILE=""
if [ -n "${TERMUX_ACCEL_CONFIG:-}" ]; then
    CFG_FILE=$TERMUX_ACCEL_CONFIG
elif [ -n "${HOME:-}" ] && [ -r "$HOME/.config/termux-accel/acceld.conf" ]; then
    CFG_FILE="$HOME/.config/termux-accel/acceld.conf"
else
    _prefix=${PREFIX:-/data/data/com.termux/files/usr}
    if [ -r "$_prefix/etc/termux-accel.conf" ]; then
        CFG_FILE="$_prefix/etc/termux-accel.conf"
    fi
fi
CFG_SOCK=""
if [ -n "$CFG_FILE" ] && [ -r "$CFG_FILE" ]; then
    CFG_SOCK=$(awk '
        {
            line = $0
            sub(/#.*/, "", line)
            eq = index(line, "=")
            if (eq == 0) next
            key = substr(line, 1, eq - 1)
            val = substr(line, eq + 1)
            gsub(/^[ \t\r]+/, "", key); gsub(/[ \t\r]+$/, "", key)
            gsub(/^[ \t\r]+/, "", val); gsub(/[ \t\r]+$/, "", val)
            if (key == "socket") { print val; exit }
        }' "$CFG_FILE" 2>/dev/null)
fi

if [ -n "${TERMUX_ACCEL_SOCKET:-}" ]; then
    SOCK=$TERMUX_ACCEL_SOCKET
elif [ -n "${TERMUX_ACCEL_SOCKET_DIR:-}" ]; then
    SOCK=$TERMUX_ACCEL_SOCKET_DIR/termux-accel.sock
elif [ -n "$CFG_SOCK" ]; then
    case "$CFG_SOCK" in
        *.sock) SOCK=$CFG_SOCK ;;
        *)      SOCK=$CFG_SOCK/termux-accel.sock ;;
    esac
else
    SOCK=${TMPDIR:-/data/data/com.termux/files/usr/tmp}/termux-accel/termux-accel.sock
fi

# Find acceld PIDs by scanning /proc instead of relying on pgrep/pkill (not
# always installed in Termux, and a missing tool must not turn into "removed
# the socket of a daemon that is still running").
accel_pids() {
    for p in /proc/[0-9]*; do
        [ -r "$p/comm" ] || continue
        if [ "$(cat "$p/comm" 2>/dev/null)" = acceld ]; then
            echo "${p#/proc/}"
        fi
    done
}

pids=$(accel_pids)
if [ -z "$pids" ]; then
    echo "acceld is not running"
    rm -f "$SOCK"
    exit 0
fi

for p in $pids; do
    kill -TERM "$p" 2>/dev/null || true
done

i=0
while [ "$i" -lt 10 ]; do
    if [ -z "$(accel_pids)" ]; then
        echo "acceld stopped"
        rm -f "$SOCK"
        exit 0
    fi
    sleep 1
    i=$((i + 1))
done

echo "acceld did not exit within 10s; sending SIGKILL" >&2
for p in $(accel_pids); do
    kill -KILL "$p" 2>/dev/null || true
done
sleep 1
if [ -n "$(accel_pids)" ]; then
    echo "acceld is still running after SIGKILL; leaving $SOCK in place" >&2
    exit 1
fi
rm -f "$SOCK"
exit 0
