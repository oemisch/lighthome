# Install and update on Raspberry Pi

## Prepare a fresh Pi

1. Use [Raspberry Pi Imager](https://www.raspberrypi.com/documentation/computers/imager.html) to install 64-bit Raspberry Pi OS Lite. In the Imager, choose your own hostname and non-root account. Enable SSH with your public key and configure Wi-Fi if you use it.
2. Connect the Pi and your Matter border router to the same local network. IPv6 and multicast discovery must work between them.
3. Confirm SSH access. Before accepting a new host key, compare its fingerprint with the one displayed on the Pi by `ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub`. [Raspberry Pi SSH guide](https://www.raspberrypi.com/documentation/computers/remote-access.html#ssh)

The Pi needs Node.js 22.13 or later with npm, Rust and Cargo 1.85 or later, a C compiler and linker, and the standard Raspberry Pi OS utilities including Bash, GNU coreutils, tar, flock, and systemd. The Pi compiles the Rust binary for its own architecture. The workstation needs Bash, SSH, and tar.

Install any missing build prerequisites on the Pi yourself. On Raspberry Pi OS, the usual build packages are `build-essential` and `cargo`. If the OS ships an older Node.js or Rust, use the [official Node.js distribution](https://nodejs.org/en/download) for your Pi architecture and the [official Rust installer](https://rustup.rs/). For a user-local Node.js installation, put the `node` and `npm` launchers in `~/.local/bin`. The deployment scripts use that directory and `~/.cargo/bin`.

## Install LightHome

In a checkout or extracted source release on your workstation, replace the example username and hostname with your Pi account.

```sh
./pi/deploy user@lighthome.local check
./pi/deploy user@lighthome.local install
ssh -t user@lighthome.local '~/.local/bin/lighthome'
```

The `install` command checks prerequisites, packages the build inputs, and runs the pinned npm install and test suites on the Pi. It installs the user service only after the selected release passes those checks. It does not use sudo or install OS packages. The first install leaves the service stopped and disabled at boot. It creates an empty private device profile if one does not already exist. For an existing installation use the update procedure below.

Use the terminal menu to configure the device assignments. Then pair Matter devices using fresh codes entered at the hidden prompt, or connect to a TRÅDFRI gateway. To check connections and reported state before live operation, run:

```sh
~/.local/bin/lighthome beobachten
```

Press Ctrl+C to stop the observation. Once you've checked the assignments and paused any competing color controls for the same lamps, enable automatic startup on the Pi.

```sh
sudo loginctl enable-linger "$(id -un)"
systemctl --user enable --now badlicht.service
~/.local/bin/lighthome agent status
```

The linger setting is only needed so the user service can run at boot without a login. You can stop LightHome and disable automatic startup with `systemctl --user disable --now badlicht.service`.

Use an accessory's supported Matter sharing flow to preserve its Apple Home pairing. See [the operating guide](../OPERATIONS.md) for pairing, recovery, and agent commands, and [the gateway guide](TRADFRI.md) for TRÅDFRI setup.

## Update an existing installation

```sh
./pi/deploy user@lighthome.local stage
./pi/deploy user@lighthome.local activate
```

Staging tests a new release without interrupting the live service. Activation switches releases and restarts the service if it was running. If the service fails to start during activation, the deployment attempts to restore the previous release. Run `./pi/deploy user@lighthome.local rollback` to return to the previous release explicitly.

The existing Matter fabric, device profile, service name and state directory under `~/.local/share/badlicht/state` are preserved when releases change. The service retains the name `badlicht.service` for installations made before the LightHome rename.

The deployment uses your usual SSH configuration. Set `BADLICHT_SSH_IDENTITY` and `BADLICHT_SSH_KNOWN_HOSTS` to use different paths. Keep your private key in your local SSH directory or another private path.

For manual Matter commissioning on the Pi, set `BADLICHT_MATTER_COUNTRY` to the two-letter regulatory code if the default `DE` is unsuitable.

## Verify the installer without hardware

Run `bash pi/test-install` from the workstation. The test uses an isolated home directory and replaces SSH, systemd, and build tools with test doubles. It verifies that a failed build cannot install the service, that a first install leaves the service stopped, and that update and rollback preserve device state. Run the application test suites separately to verify the real build.
