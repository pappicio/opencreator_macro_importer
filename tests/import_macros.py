#!/usr/bin/env python3
import json
import os
import re
import sys
import time
import urllib.request
import uuid
from pathlib import Path

BASE = "http://localhost:7125/server/database/item"
BACKUP_DIR = Path("/usr/data/opencreator/plugins/opencreator-macro-importer/data/backups")
CONFIG = Path("/usr/data/opencreator/klipper/config")
TIMEOUT = 8


def get(ns, key):
    try:
        req = urllib.request.Request(f"{BASE}?namespace={ns}&key={key}")
        with urllib.request.urlopen(req, timeout=TIMEOUT) as response:
            return json.load(response)["result"]["value"]
    except Exception:
        return None


def post(ns, key, val):
    request = urllib.request.Request(
        BASE,
        data=json.dumps({"namespace": ns, "key": key, "value": val}).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(request, timeout=TIMEOUT) as response:
        return response.status


def backup(ns, val):
    if val is None:
        return
    BACKUP_DIR.mkdir(parents=True, exist_ok=True)
    path = BACKUP_DIR / f"macros_backup_{ns}_{time.time_ns()}.json"
    path.write_text(json.dumps(val, ensure_ascii=False, indent=2) + "\\n", encoding="utf-8")
    print(f"backup: {path}")


def ensure_category(src, name):
    cat = next((c for c in src["categories"] if c["name"].lower() == name.lower()), None)
    if cat is None:
        cat = {"id": str(uuid.uuid4()), "name": name}
        src["categories"].append(cat)
        src.setdefault("expanded", []).append(len(src["categories"]))
    return cat


def add_vds_macros(src):
    accessory = CONFIG / "printer.accessory.dryer.cfg"
    cfg = CONFIG / "printer.dryer.cfg"
    if not (accessory.is_file() and cfg.is_file()):
        return

    names = re.findall(r"^\\[gcode_macro (C5_DRYER_\\w+)\\]", cfg.read_text(encoding="utf-8"), re.M)
    if not names:
        return

    cat = ensure_category(src, "VDS Macros")
    existing = {m.get("name", "").upper() for m in src["stored"]}
    added = 0
    for name in names:
        if name.upper() not in existing:
            src["stored"].append({
                "alias": "", "visible": True, "disabledWhilePrinting": True,
                "color": "", "categoryId": cat["id"], "name": name
            })
            existing.add(name.upper())
            added += 1
    print(f"  VDS Macros added: {added}")


def categorize_macros(src):
    rules = [
        ("AFC", r"AFC"),
        ("MIDI", r"MIDI"),
        ("NOZZLES", r"NOZZLE"),
        ("Motors", r"MOTOR|VREF|STEPPER"),
        ("Calibrations", r"CALIB|MESH|RESONANCE|SHAPER|VFA|SCREWS_TILT|BELTS_RESPONSES|VIBRATIONS_PROFILE|EXCITATE_AXIS|BABYSTEP|LEVEL_SAVE|CENTER_Z"),
        ("Filament", r"FILAMENT|PURGE|TOOL_LOAD"),
        ("Toolhead", r"TOOL_SELECT|SELECT_TOOL|UNSELECT_TOOL|CHANGE_TOOL|TOOLCHANGE"),
        ("Timelapse", r"TIMELAPSE|HYPERLAPSE|STREAM_DELAY"),
        ("Print", r"PRINT|CANCEL_PRINT|START_PRINT|PAUSE|RESUME|SMART_PARK|SET_PAUSE|SET_PRINT_STATS"),
        ("System", r"CREATOR5|SCREEN_|SPEGNI_STAMPANTE"),
        ("On / Off", r"NOTIFY_(ON|OFF)|PURGE_LINE_(ON|OFF)"),
    ]

    with urllib.request.urlopen("http://localhost:7125/printer/objects/list", timeout=TIMEOUT) as response:
        objects = json.load(response)["result"]["objects"]

    existing = {m.get("name", "").upper() for m in src["stored"]}
    added = {}
    for obj in sorted(objects):
        if not obj.startswith("gcode_macro "):
            continue
        name = obj.split(" ", 1)[1]
        if name.startswith("_") or name.upper() in existing:
            continue
        for category, pattern in rules:
            if re.search(pattern, name, re.IGNORECASE):
                cat = ensure_category(src, category)
                src["stored"].append({
                    "alias": "", "visible": True, "disabledWhilePrinting": True,
                    "color": "", "categoryId": cat["id"], "name": name
                })
                existing.add(name.upper())
                added[category] = added.get(category, 0) + 1
                break
    for category, count in added.items():
        print(f"  {category}: {count} macros added")


def to_fluidd(src):
    backup("fluidd", get("fluidd", "macros"))
    print("fluidd:", post("fluidd", "macros", src))


def to_mainsail(src):
    current = get("mainsail", "macros") or {"mode": "expert", "macrogroups": {}}
    backup("mainsail", current)
    current["mode"] = "expert"
    by_name = {group["name"]: gid for gid, group in current["macrogroups"].items()}

    for category in src["categories"]:
        gid = by_name.get(category["name"]) or str(uuid.uuid4())
        macros = [m for m in src["stored"] if m.get("categoryId") == category["id"]]
        current["macrogroups"][gid] = {
            "name": category["name"], "color": "primary", "colorCustom": "#fff",
            "showInStandby": True, "showInPause": True, "showInPrinting": True,
            "macros": [
                {"pos": i + 1, "name": macro["name"], "color": "group",
                 "showInStandby": True, "showInPrinting": True, "showInPause": True}
                for i, macro in enumerate(macros)
            ],
        }
        print(f"  {category['name']}: {len(macros)} macros")

    with urllib.request.urlopen("http://localhost:7125/printer/objects/list", timeout=TIMEOUT) as response:
        objects = json.load(response)["result"]["objects"]
    klipper_macros = sorted(obj.split(" ", 1)[1] for obj in objects if obj.startswith("gcode_macro "))
    used = {
        macro["name"].upper()
        for group in current["macrogroups"].values()
        if group["name"] != "Non categorizzate"
        for macro in group["macros"]
    }
    orphaned = [name for name in klipper_macros if name.upper() not in used and not name.startswith("_")]
    if orphaned:
        gid = by_name.get("Non categorizzate") or str(uuid.uuid4())
        current["macrogroups"][gid] = {
            "name": "Non categorizzate", "color": "primary", "colorCustom": "#fff",
            "showInStandby": True, "showInPause": True, "showInPrinting": True,
            "macros": [
                {"pos": i + 1, "name": name, "color": "group",
                 "showInStandby": True, "showInPrinting": True, "showInPause": True}
                for i, name in enumerate(orphaned)
            ],
        }
        print(f"  Non categorizzate: {len(orphaned)} macros")

    print("Total in source JSON:", len(src["stored"]))
    print("mainsail:", post("mainsail", "macros", current))


def main():
    if len(sys.argv) != 3 or sys.argv[2] not in ("fluidd", "mainsail"):
        raise SystemExit("Usage: import_macros.py macros.json fluidd|mainsail")
    source = Path(sys.argv[1])
    with source.open("r", encoding="utf-8") as stream:
        src = json.load(stream)

    if not isinstance(src, dict) or not isinstance(src.get("stored"), list) or not isinstance(src.get("categories"), list):
        raise ValueError("Invalid Fluidd macros.json structure")

    add_vds_macros(src)
    categorize_macros(src)

    if sys.argv[2] == "fluidd":
        to_fluidd(src)
    else:
        to_mainsail(src)


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise
