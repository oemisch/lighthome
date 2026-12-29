# Native LightHome

This directory contains the Rust Matter controller and the work toward a native
TRÅDFRI transport. See the [migration plan](migration.html) for the service
cutover.

## Build and test

```sh
cargo build --manifest-path native/Cargo.toml --release --locked
LIGHTHOME_NATIVE="$PWD/native/target/release/lighthome-native" \
    node --test native/export-fabric.test.mjs
```

The test creates synthetic credentials and binds a simulated Matter light to
IPv6 loopback. Node.js is used to export a legacy fabric and to provide the
test peer. The native executable runs separately.

For a Pi running 64-bit Linux, the Matter executable can also be cross-compiled.

```sh
rustup target add aarch64-unknown-linux-musl
CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER=rust-lld \
    cargo build --manifest-path native/Cargo.toml --release --locked \
    --target aarch64-unknown-linux-musl
```

## Controller commands

Use a synthetic or offline fabric snapshot and supply a new state file
under a private directory. The exporter passes operational credentials
through the pipe. The native import creates a private file and refuses to
overwrite an existing path. Keep that file outside Git and protect it as
you would the original fabric store.

```sh
set -o pipefail
node native/export-fabric.mjs /path/to/offline-fabric \
    | lighthome-native import-fabric /path/to/private/fabric.json
lighthome-native read-power /path/to/private/fabric.json fixture-lamp '[::1]:5540' 1
lighthome-native set-power /path/to/private/fabric.json fixture-lamp '[::1]:5540' 1 off
```

Use a single running controller per operational identity. Both commands take a
numeric socket address, perform a CASE handshake and read the On/Off attribute.
The write command reads back the state after the device acknowledges the command.
Physical devices, discovery, subscriptions, reconnection and service operation
are follow-up work.

## TRÅDFRI

The adapter in `tradfri/` uses libcoap 3 (4.3.1 or later) with a standard
DTLS backend. Packaged builds use OpenSSL by default. Set
`LIGHTHOME_LIBCOAP_BACKEND=gnutls` to select the packaged GnuTLS backend,
whose standard cipher list includes AES-128-CCM-8 for TinyDTLS peers.
Both builds retain the backend's DTLS defaults. `LIBCOAP_DIR` can point to
an existing CMake installation with its chosen DTLS backend and generic
`libcoap-3` library.

Run `cargo test --manifest-path native/tradfri/Cargo.toml --locked` with
the development library and pkg-config installed. The library loads the
existing private credentials and provides inventory, state reads and device
commands. The adapter passed an OpenSSL DTLS loopback test that read and
changed a simulated light.

## Native service trial

Build with `--features service` to include both transports. The trial executable
loads the effective configuration produced by the existing agent CLI and checks
its revision. It resolves operational Matter addresses through the Pi's Avahi
service, observes lamp power and brightness, subscribes to BILRESA Switch events,
and polls the TRÅDFRI gateway. Both transports use the existing Rust color and
dimmer rules. The trial accepts a duration from 1 to 3600 seconds.

```sh
native/pi-trial.sh stage
native/pi-trial.sh build gnutls
native/pi-trial.sh trial "$EXPECTED_REVISION" 45 observe
```

The trial stops the legacy controller before importing its Matter identity and
restores the legacy service on exit. All temporary fabric state stays in a
private directory on the Pi. Observe mode disables lamp writes. Active mode
allows the native rules to respond to brightness and wheel events. Node.js is
used for the legacy config snapshot and one-time fabric export. The timed
native process runs the two transports without Node.js.

## Verification

The standalone ARM64 command imported a synthetic matter.js fabric, authenticated
to a simulated light, read its initial on state, and switched it off with a readback
on the Raspberry Pi 3B+. The commands reported about 5.6 MiB peak RSS. The full
service trial records sampled PSS to evaluate the 10 MiB target.

The native TRÅDFRI worker passed a synthetic DTLS read, temperature write and
readback, and a wheel-driven brightness change. All current test and trial
results are scoped to the exercised devices and features.


### Existing pairings on the Raspberry Pi 3B+

A 45-second observe trial using the distro libcoap GnuTLS backend read all six
enabled lamp and outlet states and established both BILRESA subscriptions. The
native process and its sampled process tree each peaked at 5,077 KiB PSS
(4.96 MiB), with zero SwapPss in one-second samples. The legacy service measured
147,536 KiB PSS (144.1 MiB) immediately before the trial, with zero SwapPss.
Node.js was used only during preparation. The legacy service resumed afterward.

The OpenSSL backend reached the two Matter lamps and both remotes, but the
physical TRÅDFRI gateway rejected its DTLS handshake. GnuTLS worked with its
distribution defaults and the existing gateway credentials. The successful
trial disabled writes and received no wheel events. Confirm physical dimming,
group commands and longer-running reconnect behavior before switching the
installed service to the native implementation.

A follow-up 75-second active trial used urgent Switch event subscriptions,
matching the legacy Matter client. The user confirmed that the physical
dimmer changed its assigned light. The native service decoded and routed 16
wheel events, received 16 command acknowledgements and reported no failed
wheel commands. All six enabled lamp and outlet states and both subscriptions
were confirmed. Peak one-second samples were 5,173 KiB PSS for the native
process and 7,629 KiB for its process tree, with zero SwapPss. The native trial
exited successfully and the legacy service resumed.

## Installing the native service

Build and stage the ARM64 executable with the GnuTLS backend, then use
`native/pi-install.sh install "$EXPECTED_REVISION"`. The installer validates the
current configuration, retains the existing assignments and reuses the already
paired Matter identity and gateway credentials. It switches the existing enabled
user unit to the native `serve` command with an exclusive controller lock.
During startup it checks the executable and waits for every enabled device to
appear as connected in the native runtime health file. A failed cutover restores
the previous service.

The native service reads the effective configuration snapshot prepared for
its release. The legacy administrative tools are still available for reading
configuration and health. Applying configuration or commissioning changes for
the native service requires preparing a new native release snapshot. Keep the
previous release and its fabric data for rollback until the observation period
is complete. To restore it, run `native/pi-install.sh rollback`.

## Wheel response on the Pi

The native-to-native comparison exercised a physical dimmer assigned to both a
Matter lamp and a TRÅDFRI lamp. The second round introduced a 1.2-second
delay in unrelated background reads. The figures are medians from receipt of
a decoded wheel event to acknowledgement of its lamp command.

| Transport | Normal baseline | Normal candidate | Delayed baseline | Delayed candidate |
|---|---:|---:|---:|---:|
| Matter | 468 ms | 57 ms | 777 ms | 50 ms |
| TRÅDFRI | 449 ms | 4 ms | 1,101 ms | 4 ms |

The normal round recorded 12 baseline and 21 candidate acknowledgements
per transport. The delayed round recorded 34 baseline and 36 candidate
acknowledgements per transport. In that round the largest observed times
fell from 1,983 to 101 ms for Matter and from 2,563 to 87 ms for TRÅDFRI.

The user confirmed that both physical lamps responded at least as fast and
kept up in the delayed round. The candidate recorded 114 acknowledgements,
zero reported command failures, and readiness for all six enabled lamps and
outlets and both wheels. These controller timings end at acknowledgement.
The delayed TRÅDFRI case was also tested against a synthetic DTLS gateway
that acknowledged immediately and delivered the reply 1.2 seconds later.
A gateway that withholds the initial CoAP acknowledgement can still block
its shared session.

The upgraded service was verified against its staged executable with all
eight devices connected. Its first post-upgrade spot check measured
5,274 KiB PSS and zero SwapPss. Use
`native/pi-install.sh upgrade "$EXPECTED_REVISION"` for a native-to-native
upgrade. Use `native/pi-install.sh rollback-native` to restore the previous
native release.

## Delegating one Matter lamp's color adjustments

The native service accepts `LIGHTHOME_EXTERNAL_COLOR_LAMP` with the exact ID
of one enabled, dimmable Matter lamp from `agent config`. An unknown ID,
a disabled lamp, a gateway device or an on/off-only target prevents startup.
The Pi continues reading power and level for this lamp and handling its
wheel and group commands. It skips color reads and automatic white/RGB
corrections. The configuration revision, groups and pairings stay unchanged.

Keep the second controller in observe mode until the handoff is verified.
Use a separate user systemd drop-in for `badlicht.service`, e.g.
`95-external-color.conf` with the following content using a synthetic ID.

```ini
[Service]
Environment=LIGHTHOME_EXTERNAL_COLOR_LAMP=desk
```

With a compatible binary installed, run `systemctl --user daemon-reload`,
then `systemctl --user restart badlicht.service`. Check the current process's
journal for `External color control enabled for Matter lamp desk` and check
device readiness before enabling external writes. Verify wheel dimming and
group switching physically. If the external controller goes offline, the Pi
does not automatically resume corrections. To restore local control, first
disable external corrections, remove only this drop-in, reload and restart.
Do this before reverting to an older binary or the legacy Node service,
which ignore the override.

## Embedded target experiment

The [ESP32-C5 bench firmware](esp32/README.md) shares the Rust rules but uses
a separate firmware build and Zigbee coordinator. It does not participate in
the Pi installer or the deployed controller identity.
