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
| Status and devices | Inspect connection status, last recorded device contact, recent wheel events, and the outcome of the last lamp command. Stale reports are marked. |
| Wheel test | Open a short test window for one wheel. See the incoming event and its configured targets while LightHome pauses commands from that wheel. |
| Assign wheel positions | Pick a wheel and position. Select independent rotation and press targets by number. |
| Pair Matter devices | Register a new dimmer, dimmable lamp, or on/off outlet. The service pauses briefly and resumes after the pairing attempt. |
| Enable lights and outlets | Explicitly allow LightHome to control a registered device. |
| TRÅDFRI gateway and devices | Authorize the gateway through a hidden prompt, list its devices, and import selected targets. |
| Restore backups | Restore an earlier configuration without changing device pairings. |
| Logs and restart | Review device messages or restart the local service. |
| Dim-to-warm and RGB | Edit the white curve and RGB anchor colors, preview the result, or restore the defaults. |

Newly added lamps are disabled until you enable them. An imported on/off outlet can be a press target and cannot be a rotation target. You can edit settings before the devices are reachable. A group action waits for all its configured targets to be available.

## Testing a wheel

Choose **Rad testen**, select the wheel, and start the 30-second test. Turn or press the wheel. The terminal shows the position, direction or press, event phase, and configured targets. Targets are a preview. LightHome does not send their lamp commands during the test. Apple Home and other controllers can still operate devices. Press Enter to end early. The test expires without changing the saved configuration.

Use **Status und Geräte** to distinguish a wheel waiting to connect from a wheel that connected and reported an event. The contact timestamp records a report handled by LightHome. An old timestamp alone does not mean a device is offline. A transport-confirmed lamp command says the protocol accepted the command. The device's own report is the independent confirmation of the resulting state.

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
- Use `enabled: true` to allow a target to be controlled. Use **Dim-to-Warm und RGB einstellen** in the terminal or set the optional `colorProfile` object over the same validated agent workflow.

Config, backups, logs, pairing data and gateway credentials stay in the local state directory. Use the config backup feature to recover a bad edit. Use the Pi deployment rollback for a bad build. If the older build cannot parse a newer config, restore a compatible config before rolling back the build.

## Color profiles

The optional top-level `colorProfile` applies to all color-capable lamps. Temperature commands stay within the physical range each lamp reports. Pure dimmers and outlets receive no color commands.

| Field | Default | Meaning |
|---|---|---|
| `warmKelvin` | `null` | Use the lamp's warmest white, with a 2202 K fallback for the legacy curve. Set an integer from 1000 to 6500 to request a specific low-brightness endpoint. |
| `brightKelvin` | `3000` | Warm-white target at full brightness, 1000–6500 K. It must be at least `warmKelvin` when the latter is set. |
| `gamma` | `1.2` | Shape of the white-temperature curve, 0.1–5. |
| `rgbSplit` | `0.4` | The transition point as a fraction of brightness, 0.05–0.95. RGB-only lamps keep using RGB from there to full brightness. Lamps that support color temperature switch to their white curve there. |
| `rgb` | `[[255,104,18],[255,152,57],[255,180,119]]` | RGB anchors at minimum, transition, and full brightness. Each channel is an integer from 0 to 255. Black anchors are excluded. |

Missing fields use the defaults. To reset the complete profile, remove `colorProfile` from the configuration. The terminal accepts RGB colors as hex, such as `#FF6812`, and shows the transition as a percentage. Rendering can vary by lamp and gateway.

For an agent, keep the full existing configuration and modify only the desired field. This example creates a candidate with a 2900 K bright white:

```sh
lighthome agent config | jq '.raw | .colorProfile.brightKelvin = 2900' > candidate.json
lighthome agent validate < candidate.json
lighthome agent plan < candidate.json
lighthome agent apply EXPECTED_REVISION < candidate.json
systemctl --user restart badlicht.service
```

The plan includes `diff.colorProfile` with before and after values when the effective profile differs. As with other config changes, keep the running service's revision in view. The lamp follows the new profile on its next brightness change or switch-on after the service loads it.
