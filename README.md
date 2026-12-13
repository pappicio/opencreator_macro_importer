# OpenCreator Macro Importer

**Automatic macro synchronization from Fluidd to Fluidd and Mainsail on FlashForge Creator 5.**

OpenCreator Macro Importer is a lightweight background service for Creator 5 running OpenCreator. It monitors the original Fluidd macro configuration and automatically imports macro data into every supported web interface installed on the printer.

It supports Fluidd and Mainsail independently or simultaneously.

The plugin is designed to keep both interfaces updated without requiring manual exports, imports, or repeated configuration.

---

## 1. Overview

Creator 5 can have Fluidd and Mainsail installed as web interfaces. However, their macro configuration formats are not identical.

This plugin automates the process of transferring macro information from the original Fluidd configuration into the supported interfaces.

Its main responsibilities are:

- Monitor the original Fluidd `macros.json` file.
- Detect changes using a byte-for-byte comparison.
- Automatically discover installed Fluidd and Mainsail interfaces.
- Import updated macro configurations into each installed interface.
- Convert macro data into the format expected by each destination.
- Discover additional Klipper G-code macros through Moonraker.
- Automatically organize macros into categories.
- Create backups of existing destination data before importing.
- Maintain an independent successful-import baseline for each interface.
- Retry unsuccessful imports without losing the previous successful baseline.

The plugin operates in the background and does not require user interaction during normal operation.

## 2. Supported Interfaces

| Interface | Support | Operation |
|---|---|---|
| Fluidd | Yes | Imports Fluidd macro data |
| Mainsail | Yes | Converts and imports macro data into Mainsail format |

The plugin detects the installed interfaces using their actual installation directories:

- Fluidd: `/usr/data/fluidd`
- Mainsail: `/usr/data/mainsail`

Possible configurations:

- Fluidd only: imports into Fluidd.
- Mainsail only: imports into Mainsail.
- Both installed: imports into both interfaces independently.

An interface that is not installed is skipped automatically.

## 3. Source of Truth

The original macro configuration is the source of truth.

Source file:

`/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/fluidd/macros.json`

This file contains the Fluidd macro configuration used as the starting point for the import process.

The plugin does not use Mainsail as a source and does not perform bidirectional synchronization.

**Synchronization direction:**

`Fluidd macros.json ? Fluidd`

`Fluidd macros.json ? Mainsail`

Changes made directly in a destination interface are not propagated back to the original source.

## 4. Requirements

The plugin requires:

- FlashForge Creator 5.
- OpenCreator.
- Nothing else: the importer is a native static binary (`bin/macro-importer`), no Python needed.
- Moonraker accessible at `http://localhost:7125`.
- Moonraker operating in SOC mode for local API communication.
- At least one supported interface installed.

Moonraker endpoints used by the importer include:

- `/server/database/item`
- `/printer/objects/list`

The database endpoint is used to retrieve and update interface macro configurations.

The printer objects endpoint is used to discover available Klipper G-code macros.

## 5. How It Works

The plugin installs a persistent background monitor.

At startup, the monitor:

1. Locates the plugin installation directory.
2. Creates the persistent data directory if necessary.
3. Registers its process ID.
4. Starts the monitoring loop.
5. Checks the source file every 10 seconds.

Each monitoring cycle checks the source file independently against the last successful import snapshot of every installed interface.

The comparison uses the Unix `cmp` utility.

No file modification timestamps, checksums, or hashing operations are required.

### Change detection

For each installed interface:

- If its baseline matches the source file, no import is performed.
- If no baseline exists, an initial import is performed.
- If the source differs from its baseline, an import is performed.
- If an import fails, the previous baseline is retained.

Before importing, the plugin creates a temporary snapshot of the source file and verifies that the source has not changed during the copy operation.

This prevents importing an incomplete or inconsistent source file.

## 6. Independent Interface Synchronization

Fluidd and Mainsail maintain separate successful-import baselines.

Persistent state files:

- `data/last-successful-fluidd.json`
- `data/last-successful-mainsail.json`

This independent state management is important.

For example, if Fluidd imports successfully but Mainsail fails:

- Fluidd's baseline is updated.
- Mainsail's previous baseline remains unchanged.
- The next monitoring cycle retries Mainsail.
- Fluidd is not unnecessarily imported again if its source has not changed.

One interface failing does not prevent the other interface from completing its import.

## 7. Macro Discovery and Categorization

The original Fluidd macro configuration is enhanced before being imported.

The converter performs additional discovery and categorization using Moonraker and the Creator 5 Klipper configuration.

### 7.1 Existing Fluidd macros

Existing macro entries and categories from the source JSON are retained as the starting point.

### 7.2 VDS Dryer macros

The importer checks for both:

- `printer.accessory.dryer.cfg`
- `printer.dryer.cfg`

When both files exist, it searches the dryer configuration for G-code macro definitions matching the `C5_DRYER_` naming convention.

Discovered macros are added to the `VDS Macros` category.

Existing entries are not duplicated.

### 7.3 Klipper macro discovery

The importer queries Moonraker's printer object list to discover available `gcode_macro` objects.

Private macros beginning with `_` are excluded from automatic categorization.

Macros already present in the source are not added again.

### 7.4 Automatic categories

The converter uses macro names and predefined matching rules to organize discovered macros.

The current categories include:

| Category | Examples of matching names |
|---|---|
| AFC | AFC |
| MIDI | MIDI |
| NOZZLES | NOZZLE |
| Motors | MOTOR, VREF, STEPPER |
| Calibrations | CALIB, MESH, RESONANCE, SHAPER, VFA and related calibration macros |
| Filament | FILAMENT, PURGE, TOOL_LOAD |
| Toolhead | TOOL_SELECT, CHANGE_TOOL, TOOLCHANGE |
| Timelapse | TIMELAPSE, HYPERLAPSE |
| Print | PRINT, CANCEL_PRINT, START_PRINT, PAUSE, RESUME |
| System | CREATOR5, SCREEN_ and related system macros |
| On / Off | NOTIFY_ON, NOTIFY_OFF and PURGE_LINE_ON/OFF |

These rules are based on macro names, not on execution history or macro behavior.

## 8. Destination Import

### 8.1 Fluidd

For Fluidd, the converter:

1. Retrieves the existing Fluidd macro database entry.
2. Creates a backup when existing data is available.
3. Posts the processed macro configuration to Moonraker.
4. Reports the HTTP response status.

### 8.2 Mainsail

Mainsail uses a different macro configuration structure.

The converter:

1. Retrieves the existing Mainsail macro configuration.
2. Creates a backup of the existing configuration.
3. Sets Mainsail macro mode to `expert`.
4. Converts Fluidd categories into Mainsail macro groups.
5. Converts macro entries into Mainsail's expected structure.
6. Discovers additional Klipper macros not already represented.
7. Places those additional macros into the `Non categorizzate` group.
8. Posts the resulting configuration to Moonraker.

Existing Mainsail macro groups are retained where appropriate and matching category names are reused.

The converter handles the format differences between the two interfaces.

## 9. Backups and Recovery

Before replacing an existing destination configuration, the importer attempts to retrieve and back up the current database value.

Backups are stored inside:

`data/backups/`

Example filenames:

- `macros_backup_fluidd_<timestamp>.json`
- `macros_backup_mainsail_<timestamp>.json`

Backups are created independently for each destination.

If no existing configuration can be retrieved, no backup is created for that destination.

The plugin does not automatically restore backups after an import failure. Backups are retained for manual recovery.

## 10. Forced Import

The monitor supports a forced restart.

Command:

```sh
sh /usr/data/opencreator/plugins/opencreator-macro-importer/scripts/monitor.sh restart
```

A forced restart requests a new import for every currently installed supported interface, even when its source file matches its saved baseline.

The force request is maintained independently for each interface.

A force request is cleared only after that interface completes its import and saves its new baseline.

If the import fails, the request remains available for a subsequent retry.

This is useful after manually changing Klipper macro definitions or configuration files that are not themselves monitored by the automatic source-file comparison.

## 11. Automatic Startup

The installer registers the plugin startup hook:

`/usr/data/opencreator/startup/scripts/001-opencreator-macro-importer.sh`

The startup hook launches the monitor through:

`sh scripts/monitor.sh start`

This allows the monitor to start automatically when the OpenCreator startup scripts are executed.

The monitor is designed to run continuously in the background.

## 12. Runtime Files

Runtime files are kept under `/tmp`.

| File | Purpose |
|---|---|
| `/tmp/opencreator-macro-importer.log` | Runtime log |
| `/tmp/opencreator-macro-importer.pid` | Monitor process ID |
| `/tmp/opencreator-macro-importer.lock` | Import cycle lock |
| `/tmp/opencreator-macro-importer-start.lock` | Startup lock |
| `/tmp/opencreator-macro-importer-force-fluidd` | Pending forced Fluidd import |
| `/tmp/opencreator-macro-importer-force-mainsail` | Pending forced Mainsail import |

Persistent synchronization data is stored inside the plugin's `data/` directory.

Temporary runtime files are not stored in the plugin installation directory.

## 13. Commands

All commands are executed on the Creator 5.

### Start

```sh
sh /usr/data/opencreator/plugins/opencreator-macro-importer/scripts/monitor.sh start
```

Starts the monitor if it is not already running.

### Stop

```sh
sh /usr/data/opencreator/plugins/opencreator-macro-importer/scripts/monitor.sh stop
```

Stops the monitor.

### Restart

```sh
sh /usr/data/opencreator/plugins/opencreator-macro-importer/scripts/monitor.sh restart
```

Restarts the monitor and forces a new import into every installed supported interface.

### Status

```sh
sh /usr/data/opencreator/plugins/opencreator-macro-importer/scripts/monitor.sh status
```

Displays the current monitor status and PID.

### View log

```sh
tail -f /tmp/opencreator-macro-importer.log
```

Displays live monitoring and import activity.

## 14. Installation

Install the plugin using the OpenCreator Plugin Manager:

```sh
oc-plugin install https://github.com/pappicio/opencreator_macro_importer
```

The installer:

- Creates the persistent data directory.
- Sets executable permissions on the monitor scripts.
- Installs the automatic startup hook.
- Starts the background monitor.

The first successful import creates the initial baseline for each installed interface.

## 15. Updates

Updates are handled through the OpenCreator Plugin Manager.

The update script stops the current monitor and executes the installation procedure again.

Persistent data is maintained in the plugin's `data/` directory.

## 16. Uninstallation

Uninstallation is handled through the OpenCreator Plugin Manager.

The uninstall script:

- Removes the automatic startup hook.
- Stops the background monitor.
- Does not explicitly delete persistent synchronization data.

The Plugin Manager is responsible for the plugin installation lifecycle.

Destination macro configurations are not automatically removed by the uninstall script.

## 17. Error Handling

The plugin is designed to preserve the last successful synchronization state.

Examples:

| Situation | Behavior |
|---|---|
| Source file missing | Waits and retries |
| Native binary missing | `monitor.sh start` reports it and does not start |
| Source changes during snapshot | Discards the snapshot and retries |
| Moonraker unavailable | Import fails; previous baseline is preserved |
| Destination import fails | Previous baseline is preserved |
| Baseline update fails | Import is retried |
| One interface fails | Other interface can still complete its import |
| Source unchanged | No import is performed |
| Forced restart | Import is requested regardless of baseline comparison |

The importer uses an 8-second timeout for individual HTTP requests.

## 18. Troubleshooting

### Check whether the monitor is running

```sh
sh /usr/data/opencreator/plugins/opencreator-macro-importer/scripts/monitor.sh status
```

### Inspect recent activity

```sh
tail -n 50 /tmp/opencreator-macro-importer.log
```

### Check installed interfaces

```sh
ls -ld /usr/data/fluidd /usr/data/mainsail
```

### Check successful-import baselines

```sh
ls -lh /usr/data/opencreator/plugins/opencreator-macro-importer/data/last-successful-*.json
```

### Force a new import

```sh
sh /usr/data/opencreator/plugins/opencreator-macro-importer/scripts/monitor.sh restart
```

### Check Moonraker connectivity

```sh
curl -s -o /dev/null -w "%{http_code}\n" http://localhost:7125/printer/objects/list
```

A successful connection should return HTTP status `200`.

## 19. Directory Structure

```text
opencreator-macro-importer/
¦
+-- opencreator-plugin.json
+-- README.md
+-- .gitignore
¦
+-- install.sh
+-- update.sh
+-- uninstall.sh
¦
+-- src/
¦   +-- macro_importer.c
¦
+-- bin/
¦   +-- macro-importer
¦
+-- scripts/
¦   +-- monitor.sh
¦
+-- data/
    +-- last-successful-fluidd.json
    +-- last-successful-mainsail.json
    +-- backups/
        +-- macros_backup_fluidd_*.json
        +-- macros_backup_mainsail_*.json
```

The `data/` directory is excluded from Git because it contains printer-specific synchronization state and backups.

## 20. Design Principles

OpenCreator Macro Importer follows a few important principles:

- **Source integrity:** Fluidd `macros.json` remains the source of truth.
- **Independent destinations:** Fluidd and Mainsail have separate synchronization states.
- **Minimal activity:** Unchanged source data does not trigger unnecessary imports.
- **Safe retries:** Failed imports never replace a previously successful baseline.
- **Backup first:** Existing destination data is backed up before replacement whenever available.
- **Automatic operation:** Normal synchronization requires no manual intervention.
- **Lightweight monitoring:** Change detection uses `cmp` rather than periodic hashing.
- **Persistent state:** Successful-import snapshots and backups are kept in the plugin data directory.

---

**Repository:** https://github.com/pappicio/opencreator_macro_importer
**Plugin:** OpenCreator Macro Importer
**Platform:** FlashForge Creator 5 / OpenCreator
**Supported interfaces:** Fluidd and Mainsail

## Native build (1.1.0)

The importer and the monitor loop were ported from Python/shell to one C program, `bin/macro-importer`
(`macro-importer daemon`, or `macro-importer import <macros.json> fluidd|mainsail`). Same sources, state files,
backups and force files as before. Differences:

- The `C5_DRYER_*` macros of `printer.dryer.cfg` are now really added to "VDS Macros" (the old regex had doubled backslashes and never matched).
- Backup files end with a real newline.
- "Source macros.json not found" is logged once, not every 10 s.

Build for the printer: `make mips TC=/path/to/mips-xburst2-linux-toolchain-r6.0.0` (writes the committed `bin/macro-importer`).
Host tests (fake Moonraker, compares with the original Python): `make test`. `tests/import_macros.py` is the old script, kept as the reference.
