# OpenCreator Macro Importer

Groups the Klipper macros in Fluidd and/or Mainsail on the FlashForge Creator 5 (SoC mode). One native static binary, no Python.
SBC (tunneled) version: https://github.com/pappicio/oc-tunneled-macro-importer

> **Disclaimer**
>
> This plugin is provided "as is", without warranty of any kind, express or implied. Whoever installs or uses it does so entirely at
> their own risk and under their own full responsibility. To the maximum extent permitted by law, the author accepts no
> liability of any kind for any damage, loss or injury, direct or indirect, to the printer, to prints, to property, to data or
> to people, arising from installing it, using it or not being able to use it. By installing it you accept these terms.

Install: `oc-plugin install https://github.com/pappicio/opencreator_macro_importer`

## How it works

The macros shown are the ones Klipper has loaded, found by following the `[include]`s from `printer.cfg`. Files that
nothing includes are ignored. `macros.json` only suggests the category (and alias) of the macros it knows; the ones it
lists that Klipper does not have are skipped.

**When it runs.** Every 10 seconds it only checks whether Klipper's socket or `macros.json` changed (a few `stat()`
calls: no config is read, Moonraker is not contacted). It works once, and only after:

- a Klipper start or restart (the socket is recreated every time);
- a change of `macros.json`, for example after an OpenCreator update;
- its own start, or a forced rebuild.

It then waits for Klipper to be `ready`. If Klipper stops in error, it sleeps until the next start.

**Groups**, in this order:

1. the category in `macros.json`;
2. the switches (`TUNNELED_MODE`, `SOC_MODE`, `SCREEN_...`) in System, and the macros in the files of the plugins (folders
   `plugins/`, `api-server/`, `mode-monitor/`, `notifier/` of the config) in a group with the name of the plugin, the same
   on both machines: `oc-tunneled-wled.cfg` -> WLED;
3. rules on the name (On / Off, VDS Macros, AFC, MIDI, NOZZLES, Motors, Calibrations, Filament, Toolhead, Timelapse, Print, System);
4. families: 3 or more remaining macros with the same first word (`WLED_ON`, `WLED_OFF`, `WLED_TOGGLE` -> WLED);
5. the file that defines them (`printer.power_loss_recovery.cfg` -> Power Loss Recovery).

Macros starting with `_` and overridden G-code commands (`M106`, `G29`...) are left out.

**Your changes are kept.** It adds new macros and removes the ones that no longer exist. Colors, order, groups of your
own and macros you moved stay as they are, and a macro you deleted from a group does not come back. Only a forced
rebuild refills the automatic groups from scratch. Every write is preceded by a backup in `data/backups/`.
The update to 1.3.0 does that rebuild by itself, once, because the groups of the plugins are new.

## Commands

    cd /usr/data/opencreator/plugins/opencreator-macro-importer
    ./bin/macro-importer plan          # show the groups, write nothing
    sh scripts/force.sh                # forced rebuild of the automatic groups
    oc-plugin status opencreator-macro-importer
    oc-plugin logs opencreator-macro-importer

It is started and supervised by `oc-plugin`. The boot script of the versions before 1.2.1
(`startup/scripts/001-opencreator-macro-importer.sh`) is removed automatically.

## Paths

| What | Where |
|---|---|
| Klipper config | `/usr/data/opencreator/klipper/config/printer.cfg` |
| Klipper socket | `/tmp/uds` |
| `macros.json` | `/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/fluidd/macros.json` |
| Interfaces | `/usr/data/fluidd`, `/usr/data/mainsail` (a missing one is skipped) |
| Moonraker | `127.0.0.1:7125` |
| State | `data/placed-*.txt` |

## Build

Printer: `make mips TC=/path/to/mips-xburst2-linux-toolchain-r6.0.0` (writes `bin/macro-importer`, which is committed).
Host tests: `make test`.

## What it installs or checks

The OpenCreator plugins work together, so installing or updating any of them checks that these are present on both
machines, and installs the missing ones:

| Machine | Plugin | What it is for |
|---|---|---|
| Creator 5 (SoC) | [api-server](https://github.com/pappicio/api-server) | dashboard of the Creator, SoC / tunneled switch, sync with the SBC |
| SBC | [oc-plugin manager for SBC](https://github.com/pappicio/oc-plugin-manager-for-SBC-) | `oc-plugin` on the SBC: installs and starts its plugins |
| SBC | [oc-tunneled-mode-monitor](https://github.com/pappicio/oc-tunneled-mode-monitor) | dashboard of the SBC, SoC / tunneled switch, sync with the Creator |

The two machines find each other with OpenCreator's own link ([oc-plugin link](https://opencreatorcfw.github.io/cfw/rpi-klipper/link/)): mDNS is not needed any more. The plugins opencreator-mdns and oc-tunneled-mdns are removed when all the plugins on both machines are up to date.

For itself, this plugin also installs or checks:

- removes the boot script of older versions

- **At install** it asks if an SBC is connected. If yes, it asks IP address (suggested when the two are linked), user `[pi]`,
  SSH port `[22]` and password. Without an SBC, only the Creator side is installed.
- What is already there is updated only when its repository has a newer version; its settings stay. The password goes to `ssh` only and is not stored.
- **An update** asks for the other machine only if something is missing there or too old.
- If the other machine is off or the password is wrong, this plugin is installed all the same.
- During a print nothing of this is installed. To run the check later, from the plugin folder: `sh scripts/oc-peer.sh`
- **Uninstalling** removes only this plugin, never the ones in the table.
