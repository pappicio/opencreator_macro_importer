#!/bin/sh
set -eu

PLUGIN_DIR=${OC_PLUGIN_DIR:-$(CDPATH= cd -- "$(dirname "$0")" && pwd)}
STARTUP_DIR="/usr/data/opencreator/startup/scripts"
TARGET="$STARTUP_DIR/001-opencreator-macro-importer.sh"

mkdir -p "$STARTUP_DIR" "$PLUGIN_DIR/data"
chmod 755 "$PLUGIN_DIR/scripts/monitor.sh" "$PLUGIN_DIR/scripts/daemon.sh"
cat > "$TARGET" <<EOF
#!/bin/sh
# OPENCREATOR_MACRO_IMPORTER_STARTUP
exec sh "$PLUGIN_DIR/scripts/monitor.sh" start
EOF
chmod 755 "$TARGET"

sh "$PLUGIN_DIR/scripts/monitor.sh" start
echo "OpenCreator Macro Importer installed."
