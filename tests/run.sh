#!/bin/sh
# Compares the C importer with the original Python script on a fake Moonraker, then exercises the daemon.
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
BIN="$HERE/build/macro-importer"
PY=${PYTHON:-python3}
W=$(mktemp -d)
PORT=17125
trap 'kill $(cat "$W/fake.pid" 2>/dev/null) 2>/dev/null || true; kill $(cat "$W/tmp/opencreator-macro-importer.pid" 2>/dev/null) 2>/dev/null || true; rm -rf "$W"' EXIT
mkdir -p "$W/cfg" "$W/tmp" "$W/data"

start_fake() { "$PY" -I "$HERE/tests/fake_moonraker.py" $PORT ${1:-} & echo $! > "$W/fake.pid"; sleep 0.7; }
stop_fake()  { kill "$(cat "$W/fake.pid")"; wait "$(cat "$W/fake.pid")" 2>/dev/null || true; }
dump()       { "$PY" -I -c "import urllib.request;print(urllib.request.urlopen('http://127.0.0.1:$PORT/_dump').read().decode())"; }
# replace uuids by their order of appearance, then pretty-print with sorted keys
norm() { "$PY" -I -c "
import json,re,sys
t=sys.stdin.read(); seen={}
def r(m): return seen.setdefault(m.group(0),'U%d'%len(seen))
t=re.sub(r'[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}',r,t)
print(json.dumps(json.loads(t),indent=1,sort_keys=True))"; }

# patched copy of the original script (port + paths)
sed -e "s#http://localhost:7125#http://127.0.0.1:$PORT#g" -e "s#Path(\"/usr/data/opencreator/plugins/.*backups\")#Path(\"$W/pybackups\")#" \
    -e "s#Path(\"/usr/data/opencreator/klipper/config\")#Path(\"$W/cfg\")#" "$HERE/tests/import_macros.py" > "$W/import_macros.py"

export MI_PORT=$PORT MI_CONFIG_DIR="$W/cfg" MI_BACKUP_DIR="$W/cbackups" MI_DATA_DIR="$W/data" MI_TMP_DIR="$W/tmp"
fail=0
for chunk in "" chunked; do
  for target in fluidd mainsail; do
    start_fake $chunk; "$PY" -I "$W/import_macros.py" "$HERE/tests/macros.json" $target >/dev/null; dump | norm > "$W/py.$target.json"; stop_fake
    start_fake $chunk; "$BIN" import "$HERE/tests/macros.json" $target >/dev/null; dump | norm > "$W/c.$target.json"; stop_fake
    if diff -u "$W/py.$target.json" "$W/c.$target.json" > "$W/diff.txt"; then echo "PASS equivalent to python: $target ${chunk:+(chunked)}"; else echo "FAIL $target $chunk"; cat "$W/diff.txt"; fail=1; fi
  done
done
ls "$W/cbackups" | grep -q mainsail && echo "PASS backups written" || { echo "FAIL no backup"; fail=1; }

# dryer macros (the python regex never matched these)
cat > "$W/cfg/printer.accessory.dryer.cfg" <<'CFG'
[include printer.dryer.cfg]
CFG
printf '[gcode_macro C5_DRYER_START]\ngcode:\n[gcode_macro C5_DRYER_STOP]\n [gcode_macro C5_DRYER_INDENTED]\n[gcode_macro OTHER]\n' > "$W/cfg/printer.dryer.cfg"
start_fake; "$BIN" import "$HERE/tests/macros.json" fluidd >/dev/null
dump | "$PY" -I -c "
import json,sys
d=json.load(sys.stdin)['fluidd']['macros']
names=[m['name'] for m in d['stored']]
cat=[c for c in d['categories'] if c['name']=='VDS Macros'][0]
vds=[m['name'] for m in d['stored'] if m['categoryId']==cat['id']]
assert vds==['C5_DRYER_START','C5_DRYER_STOP'], vds
assert names.count('C5_DRYER_START')==1
print('PASS vds macros', vds)" || fail=1
stop_fake

# invalid source and unreachable Moonraker must fail cleanly
echo '{"x":1}' > "$W/bad.json"
"$BIN" import "$W/bad.json" fluidd 2>/dev/null && { echo "FAIL bad json accepted"; fail=1; } || echo "PASS bad json rejected"
"$BIN" import "$HERE/tests/macros.json" mainsail 2>/dev/null && { echo "FAIL import without moonraker succeeded"; fail=1; } || echo "PASS moonraker down -> error"

# daemon: import on first run, nothing on unchanged source, re-import after a change, force file
mkdir -p "$W/fluidd" "$W/mainsail"
cp "$HERE/tests/macros.json" "$W/source.json"
start_fake
MI_SOURCE="$W/source.json" MI_FLUIDD_DIR="$W/fluidd" MI_MAINSAIL_DIR="$W/mainsail" MI_INTERVAL=1 "$BIN" daemon > "$W/daemon.log" 2>&1 &
sleep 3
[ -f "$W/data/last-successful-fluidd.json" ] && [ -f "$W/data/last-successful-mainsail.json" ] && echo "PASS daemon first import" || { echo "FAIL daemon first import"; cat "$W/daemon.log"; fail=1; }
n1=$(grep -c "Detected new" "$W/daemon.log"); sleep 2; n2=$(grep -c "Detected new" "$W/daemon.log")
[ "$n1" = "$n2" ] && echo "PASS daemon idle when unchanged" || { echo "FAIL daemon re-imported"; fail=1; }
sed -i 's/MY_MACRO/MY_MACRO2/' "$W/source.json"; sleep 3
dump | grep -q MY_MACRO2 && echo "PASS daemon re-import on change" || { echo "FAIL daemon change"; cat "$W/daemon.log"; fail=1; }
: > "$W/tmp/opencreator-macro-importer-force-fluidd"; sleep 3
[ ! -f "$W/tmp/opencreator-macro-importer-force-fluidd" ] && echo "PASS force file consumed" || { echo "FAIL force file"; fail=1; }
kill "$(cat "$W/tmp/opencreator-macro-importer.pid")"; sleep 2
[ ! -f "$W/tmp/opencreator-macro-importer.pid" ] && echo "PASS daemon stops, pid removed" || { echo "FAIL pid left"; fail=1; }
stop_fake
[ $fail = 0 ] && echo "ALL OK" || { echo "FAILURES"; exit 1; }
