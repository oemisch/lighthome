# First release checklist

Changes on `main` are available as source. A public release tag is a separate step.

## Gate

1. Run the Rust and Node suites in a clean checkout. Use the complete default build instructions in [CONTRIBUTING.md](CONTRIBUTING.md).
2. Follow the [Pi installation guide](pi/README.md) with an empty LightHome state directory. Confirm a generic empty profile, the terminal launcher, and a stopped service after installation.
3. Pair a supported Matter lamp and wheel, set their targets, start the service, and verify both device reports and a physical wheel event. Run **Rad testen** and verify that the event appears with its configured targets while the service sends no lamp command for that event. Exit and verify normal control again.
4. Configure autostart, reboot, and verify the service starts and reconnects. A battery-powered wheel may take longer than a mains-powered lamp to reconnect.
5. On an existing setup, stage and activate the candidate. Verify the configuration revision and device pairings survive. Check rollback on a spare test instance when the release changes the configuration format.
6. Review the files included in a source release. Never include a household profile, pairing data, credentials, or runtime logs.

## Hardware used in development

| Device | Connection | Verified behavior |
|---|---|---|
| Raspberry Pi 3 Model B+ | Raspberry Pi OS Lite 64-bit | SSH deployment, systemd user service, restart, and reconnect with the existing controller setup |
| IKEA KAJPLATS GU10 WS 575 lm | Matter over Thread via a HomePod mini | Brightness, tunable white, dim-to-warm |
| IKEA BILRESA scroll wheel | Matter over Thread via a HomePod mini | Rotation, press reporting, and configurable actions on three positions |
| IKEA TRÅDFRI Gateway E1526 | Local gateway connection | Brightness, RGB and tunable white where supported, power-only outlets |

These checks cover specific hardware and firmware in one installation. Treat other combinations as unverified. Installing over a live house's working fabric is an upgrade check. It cannot replace a fresh hardware pairing check.

## Prepare the GitHub release

Use the passing commit as the release target and record the precise revision. In the release notes summarize supported devices, the Pi prerequisites, status and wheel-test behavior, and recovery steps. Link the installation and operating guides. Create a version tag and publish the GitHub release after the fresh-install hardware test passes.
