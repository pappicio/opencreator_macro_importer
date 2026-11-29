#!/bin/sh

PLUGIN_DIR=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
SOURCE="/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/fluidd/macros.json"

DATA_DIR="$PLUGIN_DIR/data"
PID_FILE="/tmp/opencreator-macro-importer.pid"
LOCK_DIR="/tmp/opencreator-macro-importer.lock"
LOG_FILE="/tmp/opencreator-macro-importer.log"
IMPORTER="$PLUGIN_DIR/src/import_macros.py"
PYTHON="/usr/data/python-hf/bin/python3"
INTERVAL=10

log() {
    printf '%s [macro-importer] %s\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo 'time-unavailable')" "$*" >> "$LOG_FILE"
}

cleanup() {
    if [ -f "$PID_FILE" ] && [ "$(cat "$PID_FILE" 2>/dev/null)" = "$$" ]; then
        rm -f "$PID_FILE"
    fi
    rmdir "$LOCK_DIR" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

mkdir -p "$DATA_DIR"
printf '%s\n' "$$" > "$PID_FILE"
log "Monitor started; polling interval: ${INTERVAL}s"

while :; do
    if ! mkdir "$LOCK_DIR" 2>/dev/null; then
        sleep "$INTERVAL"
        continue
    fi

    if [ ! -f "$SOURCE" ]; then
        log "Source macros.json not found; waiting."
    elif [ ! -x "$PYTHON" ]; then
        log "Python runtime not found: $PYTHON"
    else
        for target in fluidd mainsail; do
            case "$target" in
                fluidd) TARGET_DIR="/usr/data/fluidd" ;;
                mainsail) TARGET_DIR="/usr/data/mainsail" ;;
            esac

            [ -d "$TARGET_DIR" ] || continue

            TARGET_STATE="$DATA_DIR/last-successful-$target.json"
            SNAPSHOT="$DATA_DIR/.candidate-$target.json"

            FORCE_FILE="/tmp/opencreator-macro-importer-force-$target"

            if [ ! -f "$FORCE_FILE" ] &&
               [ -f "$TARGET_STATE" ] &&
               cmp -s "$SOURCE" "$TARGET_STATE"; then
                continue
            fi

            # Work from a stable snapshot; if the source changes while copied,
            # discard this attempt and retry on the next polling cycle.
            cp "$SOURCE" "$SNAPSHOT" 2>/dev/null || {
                log "Could not snapshot source for $target."
                rm -f "$SNAPSHOT"
                continue
            }
            if ! cmp -s "$SOURCE" "$SNAPSHOT"; then
                log "Source changed while being copied; retrying next cycle."
                rm -f "$SNAPSHOT"
                continue
            fi

            log "Detected new/changed macros.json; importing to $target."
            if "$PYTHON" "$IMPORTER" "$SNAPSHOT" "$target" >> "$LOG_FILE" 2>&1; then
                if mv -f "$SNAPSHOT" "$TARGET_STATE"; then
                    rm -f "$FORCE_FILE"
                    log "Import to $target completed; saved comparison baseline."
                else
                    log "Import to $target succeeded but baseline update failed; will retry."
                    rm -f "$SNAPSHOT"
                fi
            else
                status=$?
                log "Import to $target failed (exit $status); previous baseline preserved."
                rm -f "$SNAPSHOT"
            fi
        done
    fi

    rmdir "$LOCK_DIR" 2>/dev/null || true
    sleep "$INTERVAL"
done
