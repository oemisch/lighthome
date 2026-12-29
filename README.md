# LightHome

**Local lighting automation for low-compute homes.** LightHome brings adaptive lighting, configurable dimmers, and local device control to a Raspberry Pi. Set it up with a coding agent, or keep it running yourself from a terminal.

| Designed for | What you get |
|---|---|
| **Low RAM** | **131–153 MiB PSS** across two snapshots on a Raspberry Pi 3B+ in a real household. The Node.js transport accounted for about 129–151 MiB and the Rust workers for about 2 MiB. No always-on web UI, database, or AI runtime. |
| **Configurable lighting** | Dim-to-warm follows the brightness the lamp reports, including changes made by another controller. RGB lamps transition from sunset orange to warm white. Tune both curves from the terminal or agent CLI. A dimmer position can use separate rotary and on/off targets. |
| **Agent-friendly setup** | A JSON CLI exposes status and effective configuration. Agents can validate a change, preview its diff, apply it against an expected revision, and restore an earlier configuration. |
| **Manual fallback** | A numbered terminal menu handles pairing, device status, dimmer assignments, a live wheel test, TRÅDFRI inventory, and configuration backups. An AI subscription is optional. |

LightHome is an **early, lighting-focused alternative to running a full Home Assistant stack** for this use case. It currently supports selected Matter lights and BILRESA dimmers through matter.js, plus lights and outlets behind an IKEA TRÅDFRI gateway. Compatibility varies by device. It is not a general automation engine or a replacement for every Home Assistant integration.

## Set up on a Raspberry Pi

1. Install Raspberry Pi OS Lite (64-bit) and enable SSH with public-key authentication. Put the Pi and the Matter controller or Thread border router on the same local network.
2. On the Pi install Node.js **22.13+**, npm, Rust with Edition 2024 support, a C linker, and the standard Linux utilities listed in [the Pi guide](pi/README.md).
3. From a workstation with this repository checked out, build and install over SSH. Replace the example target with your SSH login.

```sh
./pi/deploy user@lighthome.local check
./pi/deploy user@lighthome.local install
ssh -t user@lighthome.local '~/.local/bin/lighthome'
```

The first activation installs a stopped user service. Open **Matter-Gerät koppeln** to add and pair a device with its fresh setup code, or **TRÅDFRI-Gateway und Geräte** to import devices from a gateway. Use **Lampen und Steckdosen freigeben** and **Radplätze belegen** to decide what LightHome may control. Start the user service after checking that any competing automatic color controls on the same lamps are paused.

Once you have checked the device operation, enable autostart on the Pi:

```sh
sudo loginctl enable-linger "$(id -un)"
systemctl --user enable --now badlicht.service
```

Use `~/.local/bin/lighthome` for the terminal menu. On macOS, the included [Pi-Verwaltung.command](Pi-Verwaltung.command) opens it over SSH. Set `BADLICHT_PI_TARGET=user@lighthome.local` if you use a different SSH target.

## SwiftUI apps

Use the SwiftUI app to view device status, tune the color profile, and review configuration changes. It uses SSH on demand through the existing agent CLI. See [macOS setup](macos/README.md) or [iPhone and iPad setup](ios/README.md).

## Agent workflow

The same configuration is available to an agent and the terminal menu. Read state, produce a small JSON change, validate it, and inspect its revision and diff before applying it.

```sh
lighthome agent status
lighthome agent config
lighthome agent plan < candidate.json
lighthome agent apply EXPECTED_REVISION < candidate.json
```

`apply` saves configuration atomically and leaves the running service alone. Restart explicitly to load the new revision. A stale revision yields a conflict instead of overwriting another operator's work. Fresh Matter setup codes are entered through a hidden terminal prompt. The JSON interface never accepts or exports them. See the [operator and agent guide](OPERATIONS.md) for the full workflow and [a device profile](examples/devices.example.json) for the schema.

## Resource measurement

The reference build ran on a Pi 3B+ with Raspberry Pi OS Lite, six controlled targets across Matter and TRÅDFRI, and two BILRESA dimmers. Summed proportional set size (PSS) from Linux `smaps_rollup` was about 153 MiB before the maintenance update and 131 MiB after the updated service had reconnected. PSS apportions shared pages across processes. These are two snapshots for that setup. They do not establish peak RAM, a minimum requirement, or a benchmark against Home Assistant. Builds use additional memory.

## Contribute

Read [CONTRIBUTING.md](CONTRIBUTING.md) for the architecture, setup, tests, and hardware test expectations. Issues and PRs should include device model, transport, versions, and reproducible steps. Use synthetic device configurations and redact access details.

[Release checklist and hardware tested](RELEASE_CHECKLIST.md) · [MIT license](LICENSE)
