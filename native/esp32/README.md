# LightHome ESP32-C5 — experimental bench firmware

**Not a replacement for the running Linux service yet.** This project is isolated
from the Pi deployment, existing device configuration, and Matter fabric.
Nothing here uses SSH, the installed controller, the existing TRÅDFRI gateway,
or any household credentials. Keep the Pi and gateway running while validating
with a spare factory-new test lamp.

## Architecture

- **Board:** Waveshare ESP32-C5 Wi-Fi 6 kit, 8 MiB PSRAM. Firmware assumes at
  least 16 MiB flash (verify the received module before flashing).
- **Platform:** ESP-IDF 5.5.x and its ESP Zigbee SDK 1.6 APIs. Use the vendor
  network stack, commissioning and persistent Zigbee storage, not a bespoke
  encryption implementation. Rust is built as a `no_std` RISC-V static library;
  its allocations use the ESP-IDF heap (large Rust allocations prefer PSRAM,
  with internal fallback) and its float math uses C libm.
- **Rules:** the same `badlicht::Controller` as Linux, including adaptive white,
  RGB, wheel accumulation, and duplicate handling. A bounded dispatcher
  supports 16 lamp and 8 wheel slots, split dim/power groups, disabled targets,
  observation freshness and disconnects. The C ABI is in [main/rules.h](main/rules.h).
- **Zigbee:** direct coordinator (no IKEA gateway). An explicit bench command
  starts/forms its own network, with joining closed; the SDK persists its state.
  Manual serial commands open joining for 60 seconds, discover OnOff endpoints,
  and send or read unicast OnOff. Optional `zigbee-watch` (one lab device per dial position, up to three)
  polls a complete power/level/temperature observation, dispatches Rust-generated
  white/level/power commands, and confirms by reading the device again.
  Synthetic console wheel events and authenticated BILRESA inputs use the same Rust engine. Up to three independent Zigbee lanes can be assigned to dial positions.
- **Matter:** a Rust outbound controller using rs-matter 0.5.1 and the same
  RustCrypto backend as Linux. The ESP-IDF Wi-Fi station enables IPv6 SLAAC;
  the embedded adapter provides nonblocking UDP, FreeRTOS scheduling, Embassy
  monotonic time and ESP hardware RNG (with Wi-Fi enabled). Explicit bench
  requests import a separately commissioned **lab** fabric into RAM, authenticate
  via CASE, read or write OnOff, inspect white lamps and exercise synthetic
  wheel dim-to-warm events with confirmed readbacks. A read-only BILRESA
  subscription uses the same decoder as Linux, discards priming events and
  checks the subscription ID and CASE peer. Commissioning on the ESP is not
  yet supported with production attestation; a computer prepares the separate
  lab fabric. The existing external Thread border router supplies the IPv6
  route to Thread lamps/remotes. Native Thread and Zigbee on this one radio is
  not assumed. Fresh boards start only on explicit request; an authenticated
  opt-in vault can resume the saved topology after power loss.

```text
                  ESP32-C5
            +-------------------+
            | Rust rule engine  |
            |    dispatcher     |
            +--------+----------+
                     |
            +--------+----------+
            | Zigbee  | Matter  |  Matter bench adapter
            | SDK     | IPv6/IP |
            +----+----+----+----+
                 |         |
              Zigbee      Wi-Fi ------ existing Thread border router
                 |         |                         |
           older lamps   Matter Wi-Fi             Thread lamps/wheels
```

Espressif documents unstable single-radio Wi-Fi STA coexistence with a Zigbee
router and recommends separate radio SoCs for production gateways. Test 5 GHz
Wi-Fi and Zigbee together before declaring the single C5 viable. An additional
802.15.4 radio is the fallback if latency, reachability or packet loss is poor.
The board should eventually replace **both** the Pi and IKEA hub, not necessarily
the existing Thread border router.

## Build, without a board

For a clean, project-local installation including the first cross-build,
run this from an internet-connected terminal at the repository root:

```sh
native/esp32/setup-toolchain.sh
```

All installation files are under the ignored `target/esp32-toolchain/` directory.
No firmware is flashed. After the first successful install and dependency
resolution, rebuild without contacting the registry:

```sh
native/esp32/build-local.sh
```

The offline build uses the installed local SDK components explicitly, rather
than running the component manager again. Keep `dependencies.lock` with the
source; the component cache remains ignored. Alternatively, if using a
system-installed toolchain:

Install a stable Rust toolchain with the RISC-V bare-metal target and activate
ESP-IDF v5.5.1 (the selected Zigbee SDK 1.6.8 release is based on this version).
The SDK component manager resolves the pinned Zigbee libraries during the build.

```sh
rustup target add riscv32imac-unknown-none-elf
# Activate your separately installed ESP-IDF 5.5.1:
. /path/to/esp-idf/export.sh
native/esp32/build.sh
```

Run the host tests independently of ESP-IDF:

```sh
native/esp32/test-host.sh
native/esp32/test-vault-host.sh # OpenSSL development headers required
cargo test --locked --manifest-path native/esp32/rules/Cargo.toml --features discovery-tests
cargo test --locked
cargo build --locked
BADLICHT_BINARY="$PWD/target/debug/badlicht" npm test
```

The host ABI test links the actual abort-only `no_std` static archive into a C
program and exercises the dispatcher, not a second implementation. A second
host test runs the production Zigbee watch adapter against mock SDK callbacks
and the actual Rust static library. It checks full observations, non-actuating
first reads, level and temperature commands, command readback, mismatched
responses, stale state, changing network addresses, timeouts and stopping.
These are simulated transport tests, not physical Zigbee tests. The firmware
build separately compiles and links against the actual installed RISC-V SDK.

## First board session (only after the build passes)

Use the [first-board acceptance checklist](FIRST_BOARD.md) for staged verification
and migration go/no-go criteria.

Confirm this is the newly purchased C5, not another connected device. The
following command flashes the ESP itself; never use `erase_flash` to update it.

```sh
cd native/esp32
idf.py -B build/firmware -p /dev/cu.usbmodemXXXX flash monitor
```

A fresh or unarmed board starts a USB serial console without starting the radio.
Expected boot result is `rules_self_test=0`. Use:

1. `status` — report free internal heap, largest block, PSRAM size and free PSRAM
   plus minimum-free heap watermarks. Managed `matter-status` reports its last
   measured task-stack high-water mark.
2. `rules-test` — repeat the synthetic on-device rule test.
3. `zigbee-start` — explicitly create/resume the independent lab network.
4. Wait for the coordinator-ready message. `zigbee-join` opens a 60-second
   window. Pair **only a spare Zigbee lamp**, not a device still on the IKEA hub.
5. `zigbee-close` closes the join window early. Use the short address announced
   in this session with `zigbee-find 0x1234` (synthetic example).
6. Use the reported endpoint with `zigbee-power 0x1234 1 read`,
   `zigbee-power 0x1234 1 on`, and `zigbee-power 0x1234 1 off`.
   Confirm manually and read again; queued commands are not acknowledgements.
   Never store short addresses as durable identities. This manual test does not
   correlate a readback to a prior request; run just one operation at a time.
7. To test the actual rules with this one explicitly selected lamp, enter
   `zigbee-watch 0x1234 1 white` (or `level` for a dimmable non-white lamp,
   `outlet` for on/off only). The coordinator resolves the short address to
   the device's stable IEEE identity for the session and re-resolves it before
   every request. It polls every two seconds and requires a complete baseline
   before issuing any command. `zigbee-watch-status` shows readiness.
   For white mode the lamp must report valid physical color-temperature limits.
8. Test `zigbee-wheel up`, `zigbee-wheel down`, and `zigbee-wheel power`.
   They are synthetic single-wheel events, not physical Matter subscriptions.
   Expect a Rust command followed by readback confirmation, and a temperature
   update after a brightness change. Test external dimming too. If a lamp
   disconnects, a response is invalid, or the observed value differs from a
   command, the adapter invalidates its baseline and does not retry the write.
   `zigbee-unwatch` stops automatic commands. Manual `zigbee-power` is disabled
   while watching to avoid interfering with the readback sequence.
9. Reboot and repeat `zigbee-start` without re-pairing (use the current address).
   No code here erases storage or the Zigbee network on startup. The watch
   configuration is RAM-only and is deliberately not restored automatically.

The partition table reserves separate persistent Zigbee NVRAM and the NVS
area. It is a bench partition layout, not the final OTA upgrade layout.
Don't change it once real devices are paired without a tested backup/migration.

## Matter bench session (separate lab fabric)

The ESP is an outbound-only operational controller. It performs authenticated
CASE, not PASE or device onboarding. The pinned rs-matter commissioner has
no production attestation verifier; do not enable its test-attestation bypass.
For initial physical tests, use the existing matter.js commissioning path on
your Mac with its unchanged library defaults, then stop that controller
before handing its **new lab identity** to the board. No simultaneous use of
the same fabric identity, and never use the live Pi's fabric. The lab copy
exists only in ESP RAM for one request; repeated requests re-import it.
Bench commands do not log the setup code, private key or IPK, or write them to NVS. The optional boot vault below stores only authenticated ciphertext.

1. With the new C5 on USB, start `wifi-start` at its console. SSID and WPA2/WPA3
   password are entered in hidden prompts (disable terminal local echo).
   No values go into a command argument or command history. Run `wifi-status`
   until `ipv6_linklocal=1`; run `matter-net-test` to check UDP and the
   monotonic timer over IPv6 loopback before importing any fabric. For radio
   comparison use `wifi-start 5g` (or `2g` / `auto`). Thread reachability generally requires a routable
   IPv6 path via the external border router. Start with Zigbee stopped.
2. On the Mac, in a **new terminal** at the repository root, create a private
   independent lab directory. The supplied synthetic configuration has a
   lamp role `reading-lamp` and wheel role `living-room-wheel`.

   ```sh
   LAB="$(mktemp -d "$HOME/lighthome-esp32-lab.XXXXXX")"
   chmod 700 "$LAB"
   cp examples/devices.example.json "$LAB/devices.json"
   BADLICHT_STATE_DIR="$LAB" node transport/cli.mjs koppeln reading-lamp
   # Only for a spare lab BILRESA, open its own commissioning window:
   BADLICHT_STATE_DIR="$LAB" node transport/cli.mjs koppeln living-room-wheel
   ```

   Use a fresh code only in the existing hidden prompt; do not write it down.
   Commission a spare lamp/remote or explicitly open a new multi-admin window
   for a device you choose to test. No production config changes are required.
   Each CLI command exits the Mac controller before the ESP uses its identity.
   Keep the private lab directory for subsequent tests. Do not copy any live
   controller data to this directory.
3. Identify the lab peer's operational IPv6 address and UDP port (typically
   5540). On macOS, `dns-sd -B _matter._tcp local.` browses operational services;
   resolve the intended instance with `dns-sd -L INSTANCE _matter._tcp local.`,
   then use `dns-sd -G v6 HOSTNAME`. Stop these browse commands afterwards.
   The board verifies the target node and fabric in CASE, but does not yet
   discover it via mDNS itself. An IPv6 link-local address is scoped to the
   board's station automatically; routed Thread addresses do not use that scope.
4. Close the USB serial monitor (one process owns the USB port at a time).
   In the activated ESP-IDF Python environment (pyserial installed),
   hand the lab fabric over a pipe directly to the board. Substitute the
   actual USB port and lab device address in the examples below; no secret
   values appear in arguments or output.

   ```sh
   node native/export-fabric.mjs "$LAB/badlicht-fabric" | \
     python native/esp32/lab-transfer.py --offline-lab-fabric \
     /dev/cu.usbmodemXXXX fd00::1234 reading-lamp 1 read
   ```

   Repeat with action `on` or `off` only if you intend to change the lab lamp.
   A white-spectrum lamp supports `white` (inspect complete state) and `up`,
   `down`, `toggle` (one synthetic wheel event through the Rust engine).
   The bench refuses incomplete white observations or out-of-range values and
   confirms the resulting level, power and adaptive temperature by reading
   the device again. If the light is in RGB mode use a white-capable lamp in
   white mode instead. Nonzero failures are stage codes, not promises of a write.
   For a BILRESA, use its address, role `living-room-wheel`, endpoint argument
   `1` (ignored for watch), and action `watch`. After the subscription succeeds,
   turn and press the remote for 60 seconds; new authenticated events are
   reported without driving any lamps. Priming/historical data is ignored;
   duplicate event numbers are suppressed. At most 32 events in each report
   exchange are printed, with no automatic reconnect in this bench command.

5. Reopen serial monitor and repeat `status`, compare heap high-water marks,
   then separately test Zigbee coexisting with Wi-Fi. `wifi-stop` stops the
   station. No boot-time Matter commands, pairing windows or automatic target
   mappings are enabled.

## Automatic BILRESA routing (lab session)

The route now runs in a background Matter task, not a blocking console test.
There is one authenticated BILRESA per session. Its three positions can target
up to three explicitly selected Zigbee endpoints, or a mixture of Zigbee
endpoints and **one** Matter lamp. Each position has one target; group fan-out,
other remotes, persistent configuration, and auto-discovery/reconnect are
not yet supported by this adapter.

1. With the new C5, start Wi-Fi (prefer `wifi-start 5g` for the coexistence
   test), then `zigbee-start`. Pair only spare Zigbee devices to the lab
   network; close joining. Identify their short address and endpoint using
   `zigbee-find`. The next commands associate the stable IEEE identity,
   profile and wheel position; the displayed short addresses are synthetic.

   ```text
   zigbee-watch 0x1234 1 white 1
   zigbee-watch 0x2345 1 level 2
   zigbee-watch-status
   ```

   Wait for `baseline=1` for each selected position; verify no writes occurred
   during its initial observation. For on/off-only devices use `outlet`. A
   third Zigbee lamp can be assigned to position 3. Duplicate physical
   endpoints and reconfiguration while a Zigbee route is armed are rejected.

2. Commission a **separate lab BILRESA** and optionally a lab Matter lamp on
   the Mac as above. Close the USB monitor. Run the existing private-fabric
   pipeline, this time with action `route`. The positional endpoint field
   becomes a Zigbee **bitmask**: bit 0 = position 1, bit 1 = position 2,
   bit 2 = position 3. For example, 1 selects position 1, 3 selects
   positions 1 and 2, 7 selects all three. Every selected lane must have a
   fresh baseline. 0 means no Zigbee targets and requires the optional
   Matter target. Use actual IPv6 addresses and serial port.

   ```sh
   # Two Zigbee lamps (positions 1 and 2):
   node native/export-fabric.mjs "$LAB/badlicht-fabric" | \
     python native/esp32/lab-transfer.py --offline-lab-fabric \
     /dev/cu.usbmodemXXXX fd00::5678 living-room-wheel 3 route

   # Alternative: same Zigbee positions, plus a Matter white lamp on position 3:
   # (Stop the previous route first; both peers must belong to this lab fabric.)
   node native/export-fabric.mjs "$LAB/badlicht-fabric" | \
     python native/esp32/lab-transfer.py --offline-lab-fabric \
     /dev/cu.usbmodemXXXX fd00::5678 living-room-wheel 3 route \
     --target-role reading-lamp --target-ipv6 fd00::1234 \
     --target-endpoint 1 --target-position 3 --target-profile white
   ```

   For Matter-only routing, use mask `0` and the target options. The target
   position must not overlap any Zigbee assignment. The helper exits after
   `Matter route ready` (authenticated CASE, subscription and initial
   observations), not merely after uploading the fabric. Reopen the console
   for status. The route runs until stopped, a failure occurs, or one hour
   elapses. No credentials or route configuration are stored on disk by
   the ESP, and nothing restarts automatically after reset.

3. Test all three physical positions: turn clockwise/counterclockwise and
   press. Verify only the chosen lamp responds. White lamps use the shared
   dim-to-warm rules after brightness or power readback. Test quick turns
   followed by a press; same-direction dim events may be coalesced, whereas
   power/direction changes are serialized with readback. External brightness
   changes are polled. The subscription checks CASE fabric, peer and ID,
   ignores priming history and deduplicates event numbers. Each Zigbee lane
   queues up to 32 live events. The Matter peer has a separate bounded queue
   and worker, so receiving a remote report does not wait on lamp I/O.
   No route is automatically restored after missing/failed reads, lost
   subscription, queue overflow or queued input older than three seconds.
   An invalid Zigbee lane disarms the Zigbee routes and ends the session;
   a Matter target failure ends the session too.

4. `matter-status` reports whether the task is running; `zigbee-watch-status`
   shows each selected lane and its pending queue. `matter-stop` requests
   termination; wait until the task reports stopped before reconfiguring,
   importing another lab fabric, stopping Wi-Fi or unplugging. Queued
   inputs are discarded on stop; an already submitted write can still
   complete. The independently selected Zigbee watch continues polling and
   applying its normal adaptive-color rules until `zigbee-unwatch` stops all
   watches. A lost session must be explicitly rerun; no silent automatic
   re-subscription, command retry or pairing changes.

The previous read-only `watch` action remains available. The managed controller
below is the next, separate prototype; it does not change the bench commands.

## Managed multi-remote topology (experimental)

**First flash the new partition table on the unpaired ESP32-C5 test board.**
The existing factory app and Zigbee storage offsets are unchanged; a 64 KiB
NVS partition called `lh_config` stores only the topology and its revision.
Never erase the Pi, TRÅDFRI gateway, or an existing Zigbee network for this
test. No secrets belong in the topology.

The synthetic [topology example](examples/topology.example.json) illustrates
two independent BILRESA wheels, three output positions per wheel, and mixed
Zigbee/Matter lamp groups. Limits are 16 lamp endpoints, eight wheels and 12
distinct Matter nodes, **software limits, not verified radio/heap capacity**.
A lamp has a unique ID, transport-specific stable identity, endpoint and
`white`, `level` or `outlet` profile; `enabled: false` disables a target.
Zigbee IEEE IDs are 16 hex digits in human-readable MSB-first order. Matter
node IDs are decimal strings. The IPv6 `address` is optional (a fallback
if DNS-SD fails); optional `port` (default 5540) applies to that hint. Each wheel has exactly three positions with independent
`dim` and `power` target lists. Empty lists are ignored; outlets cannot dim.
Group power is all-off if any enabled member is on, otherwise all-on, and
requires fresh observations of every member. White lamps use the shared
dim-to-warm curve; optional top-level `colorProfile` overrides the factory curve.

1. Provision **only test devices** on the isolated lab fabric/network as
   described above. Start Wi-Fi and the Zigbee coordinator, close joining
   and stop any bench watches (`zigbee-unwatch`) before managed mode.
2. Copy the example outside Git and replace synthetic IDs/addresses with
   lab device identities. Read `config-show`; create a single-line JSON
   candidate (maximum 8192 bytes) on the Mac:

   ```sh
   python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin), separators=(",",":")))' < /path/to/private-topology.json
   ```

   Or close the serial monitor and use the plan-only transfer helper (it
   verifies the board echoed the exact compact candidate, and never applies):

   ```sh
   python native/esp32/topology-transfer.py /dev/cu.usbmodemXXXX /path/to/private-topology.json
   ```

3. If not using the helper, run `config-plan` on the board and supply that
   single line at its hidden prompt (paste slowly or send in chunks; no secrets). Review the base
   revision, changed flag, device counts, `diff.colorProfile`, effective color values and full
   candidate. `config-cancel` discards it. If changed, run
   `config-apply EXPECTED_REVISION` with the displayed base; a stale plan is
   rejected. Read `config-show` to verify the new revision. Updating config
   never starts/restarts the controller. To roll back, plan the previous JSON
   and apply against the new revision; no automatic revision rewind.
4. Start routing separately: `matter-run REVISION LOCAL_NODE VENDOR_ID`,
   using the committed revision and the **lab** controller identity. Supply
   the same five fabric fields through hidden prompts as in the bench test.
   Alternatively, with the Mac lab controller stopped, the existing
   secret-safe pipe supports the managed action (the IPv6 and role arguments
   select/validate an exported lab peer only, while the endpoint argument is
   the committed topology revision):

   ```sh
   node native/export-fabric.mjs "$LAB/badlicht-fabric" | \
     python native/esp32/lab-transfer.py --offline-lab-fabric \
       /dev/cu.usbmodemXXXX fd00::20 living-room-wheel 1 managed
   ```

   Use actual lab peer role and address, serial device and revision. The
   started message means configuration loaded, **not all peers connected**.
   `matter-status` shows fresh lamp and subscribed wheel bitmasks (bits
   correspond to zero-based JSON array indexes); `zigbee-watch-status`
   shows coordinator watches. Use `matter-stop`, wait until stopped, then
   edit configuration or stop Wi-Fi.
5. Exercise two wheels, every position, shared and mixed groups, rapid turns,
   external lamp changes and a lamp being switched off at the wall. Restore
   power, then verify fresh reads and new inputs work without replaying old
   commands. Disable/re-enable Wi-Fi at the test AP and check subscription
   recovery. Reboot and confirm `config-show` retained its revision and JSON;
   re-enter Wi-Fi/fabric credentials before starting again, unless the opt-in
   boot vault below is armed.

The managed mode independently retries CASE, subscriptions and fresh reads
with bounded exponential retry delays (1–30 s), requests Wi-Fi reconnection
and resolves Zigbee IEEE IDs to their current short addresses. Reports from
old subscriptions, old/overflowed input and unconfirmed writes are discarded.
Groups use confirmed state; cross-protocol writes are not atomic and partial
delivery is possible if a peer fails during fan-out. A failure is not blindly
retried as a lamp command. The controller now queries rs-matter's built-in
operational mDNS resolver for the authenticated fabric's compressed ID and the
configured node ID on each new CASE connection. It tries ranked discovered
IPv6 addresses, then the optional configured hint. A discovery answer alone
never authenticates a device; CASE still validates the expected node and
fabric with the library's original cryptographic defaults. The single IPv6
mDNS socket is rejoined after Wi-Fi disconnect; `matter-status` reports its
join status and last socket error. A discovery-only topology can omit every
Matter `address`. Physical Thread border-router DNS-SD proxy behavior is not
yet verified.

## Opt-in encrypted boot recovery (after the baseline hardware tests)

The new `lh_vault` NVS partition (64 KiB at 0x650000) is separate from the
topology and existing Zigbee SDK partitions. No existing offset moved.
The ESP stores a versioned **AES-256-GCM authenticated ciphertext** of the
already-connected RAM-only Wi-Fi credentials, isolated lab fabric identity
and authorized topology revision. The key is derived with the C5's hardware
HMAC-SHA256 peripheral from a dedicated HMAC_UP eFuse root with a
LightHome-specific domain separator. Nonces use ESP hardware random while
Wi-Fi is active. The active Wi-Fi configuration remains RAM-only and the
firmware does not log/export credentials. The plan retains only ciphertext;
plaintext is wiped after use. The normal Matter library validates the
imported certificate chain and verifies the private key corresponds to the
NOC using its existing verification and UTC policy.

**A fresh board has no vault key.** `boot-status` reports availability,
protected HMAC key, flash encryption, secure boot, record state and whether
the record matches the current topology revision. No firmware code burns
eFuses, selects factory reset, enables secure boot or flash encryption.
Provisioning an eFuse is irreversible; inspect the received board, do the
normal lab hardware tests first, and separately approve/review the one-time
dedicated-key provisioning procedure before enabling credential persistence.
Exactly one already-programmed read- and write-protected HMAC_UP key is
required; missing or ambiguous keys fail closed. There is no plaintext fallback.

This protects the vault against raw flash disclosure/tampering, but not against
arbitrary firmware execution on an unlocked board or physical flash rollback.
Zigbee keys are still handled by the vendor SDK in its existing storage.
For a production physical-access threat model, secure boot, flash encryption,
debug restrictions, external-RAM protection and Zigbee-storage compatibility must be verified before
real household migration. Core dumps are disabled in this build. Normal board
tests do not require permanently changing any security fuse.

After the protected key exists, and Wi-Fi is connected, run `vault-self-test`
for a synthetic hardware crypto smoke test (no persistent writes).

1. Boot the isolated test network, connect the board using `wifi-start`,
   stop the managed controller (`matter-stop`, then wait for stopped status).
   Review `config-show`; the topology revision must be the one you tested.
2. Run `boot-plan REVISION LOCAL_NODE VENDOR_ID` and provide the lab fabric
   through hidden prompts (the already-connected lab Wi-Fi configuration is
   captured, not re-entered). Alternatively, pipe the isolated lab identity
   directly to the board using the helper, with the Mac lab controller stopped:

   ```sh
   node native/export-fabric.mjs "$LAB/badlicht-fabric" | \
     python native/esp32/lab-transfer.py --offline-lab-fabric \
       /dev/cu.usbmodemXXXX fd00::20 living-room-wheel 1 boot-plan
   ```

   The address and role select a lab peer in the export; the numeric field
   is the current topology revision. The helper does not print credentials.
3. Review the revision, Zigbee resume flag, and validation status; then run
   `boot-apply REVISION` separately. The plan expires after five minutes
   and can be canceled via `boot-cancel`. `boot-status` should report
   `record=1 armed=1`. Applying does not restart the service.
4. Power-cycle the board. It should start Wi-Fi, resume an existing Zigbee
   network without forming or opening joining, reconnect to operational
   Matter nodes, rebuild fresh baselines, and resubscribe to remotes. If
   the AP is still down, the detached controller retries until it returns
   or `matter-stop` is requested. No old wheel input is replayed.
5. Test another power cycle with the AP off, restore it, then test each remote.
   Reboot a test lamp at a different IPv6 address with no address hint in
   the configured topology; it should rediscover the same authenticated node.
   Measure `status`, `matter-status`, and `zigbee-watch-status` before
   and after reconnection; compare peak RAM/latency under load.
6. Changing topology via config-plan/apply deliberately disarms the previous
   boot revision. To retain the same encrypted identity, stop the controller,
   start Wi-Fi if required, run `boot-rebind-plan NEW_REVISION` then
   `boot-apply NEW_REVISION`. Use a new boot-plan to change Wi-Fi/fabric
   credentials. `boot-disable` removes the encrypted record without altering
   the active controller, topology or Zigbee pairing state (not physical
   flash sanitization). Reboot after disabling to verify inert startup.

On-board Matter commissioning with production attestation, a final production
security profile, authenticated network administration and running without an
external Thread border router remain work items. Do not copy the live Pi's
fabric identity. Physical tests are required before migrating any real lamps.

## Milestones / go-no-go

| Milestone | Status |
| --- | --- |
| Share rules, no_std archive, bounded routing and C ABI | Host tested |
| ESP-IDF C5 cross-build and link | Passed (ESP-IDF 5.5.1, actual C5 RISC-V ELF and binary) |
| Boot and heap/PSRAM measurement | Pending board |
| New lab Zigbee network and OnOff read/write | SDK adapter compiled; hardware tests pending |
| Zigbee stable identity, level/white polling, writes, Rust dispatch | 16 managed slots compiled; bench and managed mock tests passed; physical pending |
| Wi-Fi, IPv6, CASE reads/writes and white-rule commands | Cross-built and linked; temporary lab fabric and explicit IPv6; hardware pending |
| Operational Matter DNS-SD | Built-in resolver linked; host packet/identity and address policy tests pass; hardware pending |
| Device-key-protected boot vault and recovery | Cross-built; host authenticated envelope/revision/offline boot tests pass; hardware key provisioning and reboot pending |
| On-board commissioning and production security profile | Pending; lab commissioning uses existing Mac controller |
| Matter wheel subscriptions with urgent events | Shared parser + multi-peer resubscription linked; physical reconnect pending |
| BILRESA → Zigbee and Matter position routing | Managed multi-remote/group dispatch linked; rule and mock tests passed; physical pending |
| Revision-checked topology config and NVS | Linked; parser tested; reboot/power-loss testing pending |
| Authenticated network administration and update/rollback | Pending |
| Concurrent radio stress, restart and prolonged physical test | Pending |
| Migrate devices and retire the Pi/gateway | Not authorized yet |

Use a transport task/queue per protocol, a single rules dispatcher, and stable
slot mappings based on IEEE address + endpoint or Matter node + endpoint.
Do not act on partial observations, historical wheel events, stale state, or
failed command readbacks. Refresh observations and invalidate on disconnect.
The manual bench controls are not yet a production configuration, and the watch uses polling rather than unsolicited attribute reports. RGB transport is not yet exposed; custom white curves are available in managed mode.

Config migration uses a separate embedded console plan against an expected revision, with
unrelated settings and the optional top-level `colorProfile` preserved. No
household IDs or access codes belong in the repository. Provisioning must use
hidden input and protected storage, with no logging, arguments or copied codes.

Matter devices can normally join a separate controller fabric while retaining
the current one (only with a new commissioning window and subject to device
capacity). Zigbee devices normally belong to one network at a time: the IKEA
gateway's numeric IDs are not direct Zigbee identities, and migration may
require re-pairing. Do not reset a production light before the replacement
passes physical tests. Keep the Pi and gateway available for rollback.

## Verification so far

- Existing Rust unit tests: 12 passed.
- Embedded Rust routing tests: 6 passed on macOS ARM64.
- Host C / no_std Rust ABI: 100 boot tests and split group dispatch passed.
- Full Node integration suite: 28 passed, 6 blocked by sandbox restrictions on
  system uptime and local socket operations; no full integration pass here.
- Installed ESP-IDF 5.5.1, the RISC-V Rust target, and pinned Zigbee 1.6.8/ZBOSS
  1.6.4 in `target/esp32-toolchain/`. The initial ESP32-C5 build and the updated
  watch-adapter build both completed. Latest `lighthome_esp32.bin`: 745,104 bytes
  (727.6 KiB); ESP-IDF reported 100,090 bytes static HP SRAM (97.7 KiB,
  31.19% of 320,928 bytes). This is link-time usage, not runtime heap or peak RAM.
- Production watch adapter with mock Zigbee callbacks and real Rust core: passed, including two distinct devices, coalescing, duplicate events, failed readback, route stop, overflow and expiry.
- Component manager reconfigure failed in the restricted execution environment
  because it cannot enumerate OS processes; the supported offline build with
  already downloaded dependencies succeeds without that discovery step.
- Separate rs-matter no_std RISC-V probe: compiled successfully, 26,664-byte
  `Matter` object including 11,352-byte transport (compile-time layout only).
  This was the initial probe, not the linked firmware or total memory usage.
- Integrated Matter + Zigbee firmware: 1,622,128-byte binary (1.55 MiB),
  152,704 bytes static HP SRAM (47.58% of 320,928 bytes). Runtime heap,
  task stack and radio coexistence are not yet measured.
- Lab transfer validation: four synthetic Python tests passed.
- Native Linux service test build on this Mac is blocked by missing
  pkg-config/libcoap development dependencies; embedded shared wheel code
  compiled and linked on C5, but this is not a native-service test pass.
- Managed topology: ten Rust tests passing at that checkpoint, 100 Rust/C ABI self-tests, Zigbee
  mock including slot 10, guarded write and mismatched readback, and four
  Python lab-transfer tests. Full firmware linked for C5; runtime heap,
  multi-peer CASE, reboot/NVS and recovery still require hardware testing.
- Boot/discovery milestone: 13 embedded Rust tests with discovery-tests feature,
  including synthetic DNS-SD answers, and independent AES-GCM vault host test
  with mocked eFuse/NVS/radios. Actual ESP hardware HMAC, Mbed TLS, persistence
  and AP/Thread outage recovery require the board.
- Physical results: none. No board, Pi, gateway or pairings were changed.

Reference documentation:

- [Waveshare C5 kit](https://www.waveshare.com/product/esp32-c5-wifi6-kit-n16r4.htm)
- [ESP32-C5 radio coexistence](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c5/api-guides/coexist.html)
- [ESP Zigbee SDK 1.x on C5](https://docs.espressif.com/projects/esp-zigbee-sdk/en/release-v1.0/esp32c5/developing.html)
- [Zigbee SDK release notes](https://github.com/espressif/esp-zigbee-sdk/blob/main/RELEASE_NOTES.md)
- [ESP Matter controller example](https://github.com/espressif/esp-matter/tree/main/examples/controller)
