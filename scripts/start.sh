#!/bin/sh
# Service started, supervised and stopped by oc-plugin.
PLUGIN_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BIN="$PLUGIN_DIR/bin/macro-importer"

# Before 1.2.1 the plugin started itself with its own boot script: remove it and stop the monitor it left running.
rm -f /usr/data/opencreator/startup/scripts/001-opencreator-macro-importer.sh
PID=$(cat /tmp/opencreator-macro-importer.pid 2>/dev/null)
case "$PID" in
    ''|*[!0-9]*) ;;
    *)  if grep -q 'macro-importer' "/proc/$PID/cmdline" 2>/dev/null; then
            kill "$PID" 2>/dev/null
            n=0
            while kill -0 "$PID" 2>/dev/null && [ $n -lt 5 ]; do sleep 1; n=$((n + 1)); done
        fi ;;
esac

[ -x "$BIN" ] || chmod 755 "$BIN"
exec "$BIN" daemon
