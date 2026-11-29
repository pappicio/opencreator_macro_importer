#!/bin/sh
set -eu
STARTUP="/usr/data/opencreator/startup/scripts/001-opencreator-macro-importer.sh"
rm -f "$STARTUP"

PLUGIN_DIR=${OC_PLUGIN_DIR:-$(CDPATH= cd -- "$(dirname "$0")" && pwd)}
if [ -x "$PLUGIN_DIR/scripts/monitor.sh" ]; then
    sh "$PLUGIN_DIR/scripts/monitor.sh" stop || true
fi

echo "OpenCreator Macro Importer removed. Persistent data was preserved."
