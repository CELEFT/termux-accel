#!/bin/sh
# termux-accel-start - start acceld, reusing it if it is already healthy.
#
# Default configuration needs no environment variables at all:
#   scripts/termux-accel-start.sh              start (or reuse if healthy)
#   scripts/termux-accel-start.sh --restart    stop the old instance, then start
#   scripts/termux-accel-start.sh --status     process + socket + probe
#
# Configuration file (see doc/CONFIG-DESIGN.md and scripts/acceld.conf.example):
#   --config <path> > $TERMUX_ACCEL_CONFIG
#   > ~/.config/termux-accel/acceld.conf
#   > $PREFIX/etc/termux-accel.conf
#   > built-in defaults
#
# Environment overrides (kept for compatibility):
#   TERMUX_ACCEL_SOCKET / TERMUX_ACCEL_SOCKET_DIR   endpoint overrides
#   TERMUX_ACCEL_LOG        log file (default: config log_file, else in socket dir)
#   TERMUX_ACCEL_START_WAIT seconds to wait for readiness (default 10)
#   TERMUX_ACCEL_ARGS       extra arguments passed to acceld
#   TERMUX_ACCEL_BIN        path to acceld      (default: config bin, then build-ndk/, $PATH, build/)
#   TERMUX_ACCEL_PROBE      path to accel-probe (default: next to acceld, $PATH, then build/)
#
# Deliberately does NOT just check "is the process alive".  It runs the real
# probe, which opens a session, receives the fd handoff and verifies decoded
# frames.  A daemon that answers but produces nothing is treated as down, because
# that is the same failure mode that makes a naive watchdog lie.

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$SCRIPT_DIR/.." && pwd)

MODE=start
FORCE=0
CFG_ARG=""
EXTRA=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [--restart|--status] [--config <path>] [--force] [extra acceld args]

  --restart        stop any running acceld gracefully, then start a new one
  --status         print process/socket/probe status and exit
  --config <path>  use this configuration file
  --force          allow starting inside a PRoot container (testing only)
  -h, --help       this help

Config file search: --config > \$TERMUX_ACCEL_CONFIG >
  ~/.config/termux-accel/acceld.conf > \$PREFIX/etc/termux-accel.conf > defaults
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --restart) MODE=restart ;;
        --status)  MODE=status ;;
        --force)   FORCE=1 ;;
        --config)
            [ $# -ge 2 ] || { echo "--config requires a path" >&2; exit 2; }
            CFG_ARG=$2
            shift
            ;;
        -h|--help) usage; exit 0 ;;
        --) shift; while [ $# -gt 0 ]; do EXTRA="$EXTRA $1"; shift; done; break ;;
        *) EXTRA="$EXTRA $1" ;;
    esac
    shift
done

# ---- resolve config file (mirrors src/accel_cfg.c) ------------------------
CFG_FILE=""
if [ -n "$CFG_ARG" ]; then
    CFG_FILE=$CFG_ARG
elif [ -n "${TERMUX_ACCEL_CONFIG:-}" ]; then
    CFG_FILE=$TERMUX_ACCEL_CONFIG
elif [ -n "${HOME:-}" ] && [ -r "$HOME/.config/termux-accel/acceld.conf" ]; then
    CFG_FILE="$HOME/.config/termux-accel/acceld.conf"
else
    _prefix=${PREFIX:-/data/data/com.termux/files/usr}
    if [ -r "$_prefix/etc/termux-accel.conf" ]; then
        CFG_FILE="$_prefix/etc/termux-accel.conf"
    fi
fi
if [ -n "$CFG_FILE" ] && [ ! -r "$CFG_FILE" ]; then
    echo "config file not readable: $CFG_FILE" >&2
    exit 1
fi

# Minimal key = value reader (no sourcing: a config file is data, not code).
cfg_get() {
    _key=$1
    _def=$2
    if [ -z "$CFG_FILE" ] || [ ! -r "$CFG_FILE" ]; then
        printf '%s' "$_def"
        return 0
    fi
    _v=$(awk -v k="$_key" '
        {
            line = $0
            sub(/#.*/, "", line)
            eq = index(line, "=")
            if (eq == 0) next
            key = substr(line, 1, eq - 1)
            val = substr(line, eq + 1)
            gsub(/^[ \t\r]+/, "", key); gsub(/[ \t\r]+$/, "", key)
            gsub(/^[ \t\r]+/, "", val); gsub(/[ \t\r]+$/, "", val)
            if (key == k) { print val; exit }
        }' "$CFG_FILE" 2>/dev/null)
    if [ -n "$_v" ]; then printf '%s' "$_v"; else printf '%s' "$_def"; fi
}

CFG_BIN=$(cfg_get bin auto)
CFG_LD=$(cfg_get ld_library_path /apex/com.android.i18n/lib64)
CFG_SOCK=$(cfg_get socket "")
CFG_LOG=$(cfg_get log_file "")

# ---- resolve binary / probe ----------------------------------------------
if [ -n "${TERMUX_ACCEL_BIN:-}" ]; then
    BIN=$TERMUX_ACCEL_BIN
elif [ -n "$CFG_BIN" ] && [ "$CFG_BIN" != auto ]; then
    case "$CFG_BIN" in
        /*) BIN=$CFG_BIN ;;
        *)  if [ -x "$REPO/$CFG_BIN" ]; then BIN="$REPO/$CFG_BIN"; else BIN=$CFG_BIN; fi ;;
    esac
elif [ -x "$REPO/build-ndk/acceld" ]; then
    BIN="$REPO/build-ndk/acceld"
elif command -v acceld >/dev/null 2>&1; then
    BIN=$(command -v acceld)
else
    BIN="$REPO/build/acceld"
fi

if [ -n "${TERMUX_ACCEL_PROBE:-}" ]; then
    PROBE=$TERMUX_ACCEL_PROBE
elif [ -x "$(dirname "$BIN")/accel-probe" ]; then
    PROBE="$(dirname "$BIN")/accel-probe"
elif command -v accel-probe >/dev/null 2>&1; then
    PROBE=$(command -v accel-probe)
else
    PROBE="$REPO/build/accel-probe"
fi

# ---- endpoint / log (same precedence as the daemon) -----------------------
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
SOCK_DIR=$(dirname "$SOCK")

if [ -n "${TERMUX_ACCEL_LOG:-}" ]; then
    LOG=$TERMUX_ACCEL_LOG
elif [ -n "$CFG_LOG" ]; then
    LOG=$CFG_LOG
else
    LOG=$SOCK_DIR/termux-accel.log
fi
WAIT=${TERMUX_ACCEL_START_WAIT:-10}
ARGS=${TERMUX_ACCEL_ARGS:-}

# The dynamic loader reads LD_LIBRARY_PATH before main(), so it must be set
# before launching acceld AND before running the NDK-built accel-probe.  The
# config path is appended when missing; an existing environment value is kept
# (environment precedence) so the loader still searches it first.
if [ -n "$CFG_LD" ]; then
    case ":${LD_LIBRARY_PATH:-}:" in
        *":$CFG_LD:"*) ;;
        *)
            if [ -n "${LD_LIBRARY_PATH:-}" ]; then
                LD_LIBRARY_PATH="$LD_LIBRARY_PATH:$CFG_LD"
            else
                LD_LIBRARY_PATH=$CFG_LD
            fi
            export LD_LIBRARY_PATH
            ;;
    esac
fi

[ -x "$BIN" ] || { echo "acceld not found or not executable: $BIN" >&2; exit 1; }
if [ ! -x "$PROBE" ]; then
    echo "warning: accel-probe not found ($PROBE); readiness check will fail" >&2
fi

# /proc scan instead of pgrep: Termux may lack procps, and a missing tool must
# not be mistaken for "not running".
accel_alive() {
    for p in /proc/[0-9]*; do
        [ -r "$p/comm" ] || continue
        [ "$(cat "$p/comm" 2>/dev/null)" = acceld ] && return 0
    done
    return 1
}

probe() {
    [ -S "$SOCK" ] || return 1
    [ -x "$PROBE" ] || return 1
    "$PROBE" "$SOCK" 5 >/dev/null 2>&1
    rc=$?
    # 0 = healthy round-trip (synthetic backend).  8 = reply/handoff OK but
    # zero synthetic results, which is what a real vdec/venc backend answers
    # to the synthetic probe; the daemon is up and serving.  Anything else
    # (missing endpoint, handshake failure, corrupt frames, inode mismatch)
    # is not ready.
    [ "$rc" -eq 0 ] || [ "$rc" -eq 8 ]
}

status() {
    if ! accel_alive; then
        echo "acceld is not running (socket: $SOCK)"
        return 1
    fi
    if probe; then
        echo "acceld is healthy (socket: $SOCK)"
        return 0
    fi
    echo "acceld is running but probe failed (socket: $SOCK; log: $LOG)" >&2
    return 1
}

if [ "$MODE" = status ]; then
    status
    exit $?
fi

# Refuse to launch inside a PRoot container: MediaCodec aborts there on the
# first buffer (gralloc-mapper missing), and the failure looks like a daemon bug.
if [ "$FORCE" = 0 ]; then
    case "${TMOE_PROOT:-}" in
        true|1) echo "termux-accel-start: PRoot container detected; run on the Termux native side (or pass --force)" >&2; exit 1 ;;
    esac
    if [ -n "${PROOT_TMP_DIR:-}" ]; then
        echo "termux-accel-start: PRoot container detected; run on the Termux native side (or pass --force)" >&2
        exit 1
    fi
fi

if [ "$MODE" = restart ]; then
    if [ -n "$CFG_FILE" ]; then
        TERMUX_ACCEL_CONFIG=$CFG_FILE
        export TERMUX_ACCEL_CONFIG
    fi
    if [ -x "$REPO/scripts/termux-accel-stop.sh" ]; then
        if ! sh "$REPO/scripts/termux-accel-stop.sh" >/dev/null 2>&1; then
            echo "failed to stop the running acceld; not starting a second instance" >&2
            sh "$REPO/scripts/termux-accel-stop.sh" >&2 2>&1 || true
            exit 1
        fi
    elif command -v termux-accel-stop >/dev/null 2>&1; then
        if ! termux-accel-stop >/dev/null 2>&1; then
            echo "failed to stop the running acceld; not starting a second instance" >&2
            exit 1
        fi
    else
        for p in $(for d in /proc/[0-9]*; do [ -r "$d/comm" ] && [ "$(cat "$d/comm" 2>/dev/null)" = acceld ] && echo "${d#/proc/}"; done); do
            kill -TERM "$p" 2>/dev/null || true
        done
        sleep 2
    fi
    sleep 1
fi

# 1. Already healthy?  Reuse it.
if probe; then
    echo "acceld already serving $SOCK, reusing"
    exit 0
fi

# 2. Not serving.  Start fresh.  Do NOT kill an existing acceld here: it may
# be serving a different endpoint.  A stale instance on the same endpoint makes
# the new one refuse with "another instance already serves ..." (use --restart
# to stop it first).
#
mkdir -p "$SOCK_DIR"
mkdir -p "$(dirname "$LOG")"

# Build the argument list: --config first so the daemon reads the same file.
set --
if [ -n "$CFG_FILE" ]; then
    set -- --config "$CFG_FILE"
fi

# shellcheck disable=SC2086
nohup "$BIN" "$@" $EXTRA $ARGS >>"$LOG" 2>&1 &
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
    if ! accel_alive && [ "$i" -ge 1 ]; then
        echo "acceld exited during startup; last log lines:" >&2
        tail -n 30 "$LOG" >&2 2>/dev/null
        exit 1
    fi
    i=$((i + 1))
    sleep 1
done

echo "acceld did not become ready within ${WAIT}s; last log lines:" >&2
tail -n 30 "$LOG" >&2 2>/dev/null
exit 1
