# Install and update on Raspberry Pi

## Prepare the host

Use 64-bit Raspberry Pi OS Lite with SSH enabled and set up a key for a non-root account. Use the network available to your Matter devices and border router. IPv6 and multicast discovery must work between the Pi and that network.

Install Node.js 22.13 or newer, npm, Rust with Edition 2024 support, a C linker, Bash, `tar`, `flock`, and systemd. The Pi compiles the Rust binary for its own architecture. The deploy check reports missing prerequisites. Use an official Node.js release if your OS package is older than 22.13.

## First install

From the checkout on your workstation:

```sh
./pi/deploy user@lighthome.local check
./pi/deploy user@lighthome.local stage
./pi/deploy user@lighthome.local activate
ssh -t user@lighthome.local '~/.local/share/badlicht/current/pi/run'
```

The initial activation installs the service without starting it. Use the terminal menu for Matter commissioning, TRÅDFRI access, and assignments. A new Matter pairing preserves the accessory's existing Apple Home connection when using the accessory's supported multi-admin flow. Seed the live setup using a fresh setup code to add LightHome as another controller.

On the Pi, enable automatic startup once you are satisfied with the device assignments:

```sh
sudo loginctl enable-linger "$(id -un)"
systemctl --user enable --now badlicht.service
~/.local/bin/lighthome agent status
```

Existing installations preserve their Matter fabric, state directory, and service name. See [the operating guide](../OPERATIONS.md) for pairing, recovery, and agent commands. TRÅDFRI setup is covered in [the gateway guide](TRADFRI.md).

## Updates

`stage` transfers source and lockfiles, installs the pinned dependencies, and runs tests without interrupting the live service. `activate` changes the active release after a successful stage. If the service was running, activation restarts it. `rollback` switches back to the previous release. State lives under `~/.local/share/badlicht/state` separately from release files.

Set `BADLICHT_SSH_IDENTITY` and `BADLICHT_SSH_KNOWN_HOSTS` to override your regular SSH configuration. Verify a new Pi's SSH host key before trusting it. Keep your private key in your local SSH directory or another private path.

Set `BADLICHT_MATTER_COUNTRY` to the two-letter regulatory country code for a manual pairing session if the default `DE` is unsuitable. The variable applies to the interactive commissioning process on the Pi.
