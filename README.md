# OpenCreator Macro Importer

A lightweight background monitor for Creator 5.

- Checks the Fluidd `macros.json` source every 10 seconds.
- Uses `cmp` (byte-for-byte comparison); no clock or hash dependency.
- Imports only into installed Fluidd and/or Mainsail interfaces.
- Keeps an independent last-successful source snapshot for each interface in `data/`.
- A target's snapshot is replaced only after that target import succeeds.
- Runtime log and PID/lock files are stored under `/tmp`.
- Startup hook is installed under `/usr/data/opencreator/startup/scripts/`.

Source:
`/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/fluidd/macros.json`

Targets are detected under:
`/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/fluidd`
`/usr/data/opencreator/opencreator-fs/fs/usr/data/opencreator/mainsail`

Moonraker must be reachable at `http://localhost:7125` (SOC mode).

Install/update/uninstall using the OpenCreator Plugin Manager. The monitor starts
when its startup hook is executed. Running `scripts/monitor.sh restart` manually
restarts the monitor; it performs a comparison and imports only changed/new data.
