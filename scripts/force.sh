#!/bin/sh
# Rebuild the automatic groups from scratch (colors and order in them are lost; a backup is written first).
for t in fluidd mainsail; do
    [ -d "/usr/data/$t" ] && : > "/tmp/opencreator-macro-importer-force-$t"
done
echo "Rebuild requested: done within about 10 seconds if Klipper is ready."
