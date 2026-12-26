# Operating LightHome

LightHome runs as a local systemd user service. The terminal and agent commands run on demand over SSH. The current service and state directory keep the name `badlicht` for compatibility with existing installs.

```mermaid
flowchart LR
  Human[Terminal menu] --> Admin[Local configuration commands]
  Agent[Agent over SSH] --> Admin
  Admin --> State[Configuration and versioned backups]
  State --> Controller[LightHome service]
  Controller <--> Rust[Rust lighting rules]
  Controller <--> Devices[Matter and TRÅDFRI devices]
```

## Terminal

Run `~/.local/bin/lighthome` on the Pi, or use [the macOS launcher](Pi-Verwaltung.command) from a workstation. The menu shows:

| Action | Use |
|---|---|
| Status and devices | Inspect the daemon, connection status, and all wheel assignments. Stale reports are marked. |
| Assign wheel positions | Pick a wheel and position. Select independent rotation and press targets by number. |
| Pair Matter devices | Register a new dimmer, dimmable lamp, or on/off outlet. The service pauses briefly and resumes after the pairing attempt. |
| Enable lights and outlets | Explicitly allow LightHome to control a registered device. |
| TRÅDFRI gateway and devices | Authorize the gateway through a hidden prompt, list its devices, and import selected targets. |
| Restore backups | Restore an earlier configuration without changing device pairings. |
| Logs and restart | Review device messages or restart the local service. |

Newly added lamps are disabled until you enable them. An imported on/off outlet can be a press target and cannot be a rotation target. You can edit settings before the devices are reachable. A group action waits for all its configured targets to be available.

## Agent CLI

The commands below run on the Pi. From macOS you can use `./Pi-Verwaltung.command agent …`, which uses SSH without a TTY. Alternatively, use an SSH connection configured with your own host name and key.

| Command | Input | Result |
|---|---|---|
| `lighthome agent status` | None | Service state, revision, and a filtered device connectivity snapshot when available. |
| `lighthome agent config` | None | Raw configuration, effective devices and assignments, and content revision. |
| `lighthome agent validate` | Full JSON on stdin | Validation and effective configuration. |
| `lighthome agent plan` | Full JSON on stdin | Expected revision, proposed revision, and changes by device ID. |
| `lighthome agent apply REVISION` | Same full JSON on stdin | Atomically stores changes if the expected revision matches. Existing valid config is backed up. |
| `lighthome agent backups` | None | Available backup revisions. |
| `lighthome agent restore BACKUP REVISION` | None | Restores an earlier configuration with the same revision check. |

Commands emit JSON on stdout. Exit status `3` means a revision conflict or another write in progress. Read the current config again and rebuild the proposed change. Exit status `2` means invalid input or an I/O failure. Pairing is deliberately separate. Run `lighthome paaren DEVICE_ID` in an interactive terminal after registering the device ID.

After an apply, `systemctl --user restart badlicht.service` explicitly loads the configuration. Compare the stored revision with the running revision in `agent status`. Older runtime snapshots are marked stale. Use `journalctl --user -u badlicht.service` for additional service diagnostics.

## Editing devices

Start with [the example](examples/devices.example.json). Existing installations can retain the built-in bathroom roles for compatibility. Generic installations should use `includeBathroomDefaults: false`.

- A Matter target uses its pairing ID. Multiple lights behind a Matter bridge can use the same `peer` with different `endpoint` values.
- A TRÅDFRI target uses `gatewayId` from the local inventory. Set `onOffOnly: true` for outlets.
- A wheel has three positions. Each can be `null`, an individual lamp ID, a group of lamp IDs, or an object with separate `dim` and `power` targets.
- Use `enabled: true` to allow a target to be controlled. The default RGB and white curves are implemented in Rust. This version does not expose a menu for editing the curve.

Config, backups, logs, pairing data and gateway credentials stay in the local state directory. Use the config backup feature to recover a bad edit. Use the Pi deployment rollback for a bad build. If the older build cannot parse a newer config, restore a compatible config before rolling back the build.
