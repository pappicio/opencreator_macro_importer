#!/bin/sh
set -eu

PLUGIN_DIR=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
BIN="$PLUGIN_DIR/bin/macro-importer"
PID_FILE="/tmp/opencreator-macro-importer.pid"
LOG_FILE="/tmp/opencreator-macro-importer.log"
START_LOCK="/tmp/opencreator-macro-importer-start.lock"

is_running() {
    [ -s "$PID_FILE" ] || return 1
    pid=$(cat "$PID_FILE" 2>/dev/null || true)
    case "$pid" in ''|*[!0-9]*) return 1 ;; esac
    kill -0 "$pid" 2>/dev/null
}

start() {
    if is_running; then
        echo "OpenCreator Macro Importer is already running (PID $(cat "$PID_FILE"))."
        return 0
    fi
    if ! mkdir "$START_LOCK" 2>/dev/null; then
        echo "OpenCreator Macro Importer startup is already in progress."
        return 0
    fi
    if [ ! -x "$BIN" ]; then
        rmdir "$START_LOCK" 2>/dev/null || true
        echo "Native binary missing: $BIN (build it with: make mips TC=<toolchain>)" >&2
        return 1
    fi
    nohup "$BIN" daemon >> "$LOG_FILE" 2>&1 </dev/null &
    rmdir "$START_LOCK" 2>/dev/null || true
    echo "OpenCreator Macro Importer monitor started."
}

stop() {
    if is_running; then
        pid=$(cat "$PID_FILE")
        kill "$pid" 2>/dev/null || true
        n=0
        while kill -0 "$pid" 2>/dev/null && [ "$n" -lt 5 ]; do
            sleep 1
            n=$((n + 1))
        done
        kill -9 "$pid" 2>/dev/null || true
    fi
    rm -f "$PID_FILE"
    echo "OpenCreator Macro Importer monitor stopped."
}

case "${1:-start}" in
    start) start ;;
    stop) stop ;;
    restart)
        [ -d /usr/data/fluidd ] && : > /tmp/opencreator-macro-importer-force-fluidd
        [ -d /usr/data/mainsail ] && : > /tmp/opencreator-macro-importer-force-mainsail
        stop
        start
        ;;
    status)
        if is_running; then
            echo "RUNNING (PID $(cat "$PID_FILE"))"
        else
            echo "STOPPED"
            exit 1
        fi
        ;;
    *) echo "Usage: $0 {start|stop|restart|status}"; exit 2 ;;
esac
