#!/bin/sh
# oc-plugin stops the service. Macros already imported stay in Fluidd/Mainsail.
rm -f /usr/data/opencreator/startup/scripts/001-opencreator-macro-importer.sh /tmp/opencreator-macro-importer-force-fluidd /tmp/opencreator-macro-importer-force-mainsail
echo "OpenCreator Macro Importer removed. Imported macros were preserved."
