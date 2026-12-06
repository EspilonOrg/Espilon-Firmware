# Built-in commands

Commands the firmware answers itself. Modules add their own through ESPM.

A command reaches a board only over its encrypted session with the server, so you send these from C3PO, which is not public yet. Without it, a board has no way to receive a command; see [Provision the board](FLASHING.md#4-provision-the-board).

## Device

| Command | Description |
|---------|-------------|
| `status` | Free heap, uptime, chip model + revision, core count, task count, running modules, registered module commands |
| `reboot` | Restart the device |
| `cmds` | List all static + dynamic commands |
| `mem` | Free heap and largest contiguous block, per capability (executable, 8-bit data, and PSRAM on boards that have it) |
| `help [cmd]` | The list of built-in commands, or what one command does. For a module's command it names the module but has no description |

## Module Management

| Command | Description |
|---------|-------------|
| `mod_load <name> [core] [timeout_ms] [persist]` | Verify, relocate and start a module whose chunks were staged (the server sends them with `mod_chunk`). `core`: `-1` for any core (default) or the index of a core of the chip. `timeout_ms`: the module watchdog, `0` for none, otherwise from `100` up to `42949672` (about 11 h 55 min, at the default 100 Hz tick); default `30000`. `persist`: also store the module in flash so it reloads at boot |
| `mod_chunk` | Internal: the server sends it to stage one piece of a module before `mod_load`. You do not type it |
| `mod_list` | List loaded modules with state |
| `mod_stop <name>` | Stop a module and unregister its commands |
| `mod_purge` | Force-stop all modules |
| `mod_unpersist <name>` | Remove a module from NVS autoload |

`mod_load` answers a bad `core` or `timeout_ms` with an error before it allocates
anything, for example `mod_load: core '1' refused: -1 (any) or 0..0` on a
single-core chip, or `mod_load: timeout '99' refused: 0 (none) or 100..42949672 ms`.
A timeout of `0` is
accepted on purpose: the module then runs with no watchdog and is never killed by it.

## OTA

| Command | Description |
|---------|-------------|
| `ota_update <url>` | Download and flash a firmware update (`https://` only in release images) |
| `ota_status` | Running slot (offset, size), pending boot slot, version, project, build date, IDF version |

> OTA writes only the application to the inactive slot, so point `ota_update` at the
> **`-app.bin`** file. Any other file in the release starts with a bootloader or a
> partition table and is rejected by image validation. See
> [Update a board already in service](FLASHING.md#5-update-a-board-already-in-service-ota).
