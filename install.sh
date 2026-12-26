#!/bin/sh
# Also the update script. oc-plugin starts the service.
set -eu
PLUGIN_DIR=${OC_PLUGIN_DIR:-$(CDPATH= cd -- "$(dirname "$0")" && pwd)}
[ -f "$PLUGIN_DIR/bin/macro-importer" ] || { echo "ERROR: native binary missing (build it with: make mips TC=<toolchain>)"; exit 1; }
# Other side (SoC / SBC), mDNS, API Server and Mode Monitor: asks, and installs only what is missing. Never fatal.
sh "$PLUGIN_DIR/scripts/oc-peer.sh" soc "${1:-}" || true
chmod 755 "$PLUGIN_DIR/bin/macro-importer" "$PLUGIN_DIR/scripts/start.sh" "$PLUGIN_DIR/scripts/force.sh" 2>/dev/null || true
rm -f /usr/data/opencreator/startup/scripts/001-opencreator-macro-importer.sh
echo "OpenCreator Macro Importer installed. Log: oc-plugin logs opencreator-macro-importer"
