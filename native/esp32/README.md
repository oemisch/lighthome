# LightHome ESP32-C5 — experimental bench firmware

The firmware supports Matter controllers and an optional original IKEA
TRÅDFRI gateway on the local network. Direct Zigbee remains experimental.
Use a single active controller for each automation. Preserve existing
pairings and validate wheel response before retiring the old installation.

## Existing TRÅDFRI hub over Wi-Fi

The managed controller can reach the original gateway on UDP 5684 through
mbedTLS DTLS with its own generated PSK. Keep the hub powered and its local
IPv4 address stable. Reserve the address in the router if needed. No reset
of Zigbee accessories or Apple Home commissioning is involved.

1. Provision a separate gateway client using the hidden terminal flow in
   `transport/tradfri-setup.mjs`. Its private state directory must remain
   outside Git. Only the generated client identity and PSK go to the board.
   Never submit the printed setup code to the serial console.
2. With the gateway worker inactive, use `gateway-read IPv4 ID [ID ...]`
   (up to eight IDs) and answer the two hidden prompts through a trusted
   local USB connection with echo disabled. Verify each instance against
   the source inventory. Profiles 1 through 4 mean RGB, white, fixed
   dimmer and outlet. Zero means unavailable and negatives indicate failure.
3. Check `gateway-status` for an absent record. Stage `gateway-plan REV IPv4`
   with the same hidden inputs. Check the revision and address. Apply
   `gateway-apply REV PLAN_ID` and verify `gateway_record=1`. The encrypted
   device-bound record is separate from the topology and boot credentials.
   This provisioning flow cannot replace an existing record.
4. In the offline mapping, use a lamp peer such as
   `{"type":"tradfri","id":1001}` with endpoint 1. This ID belongs to the
   gateway and must equal the corresponding source gatewayId. Do not assign
   a bridge endpoint. Check each profile and wheel group manually against
   live gateway reads. The direct Zigbee inventory schema cannot prove
   gateway membership. Keep disabled roles disabled.
5. Check the candidate echo, revision, effective color profile and digest
   through the normal topology plan. Apply with the controller stopped.
   Rebind the encrypted start record to the new revision via
   `boot-rebind-plan`, review and apply separately, then start.
   Check `gateway-worker-status`, `matter-status` and the fresh lamp mask
   after a restart. No setup prompt or Mac relay is needed on reboot.

A separate FreeRTOS task owns the shared DTLS socket. The Rust dispatcher
can process independent targets while another lamp is awaiting readback.
Each enabled gateway device polls every two seconds after its last read.
`radio-log` distinguishes `hub_command` (acknowledgement) from
`hub_readback` (observed state). Field a is the one-based lamp slot,
negative on failure. Field b measures milliseconds from command processing,
excluding the physical wheel and any prior queue delay.

## Architecture

- **Board:** Waveshare ESP32-C5-WIFI6-KIT-N32R8-U (SKU 34455), with 32 MiB flash,
  8 MiB PSRAM and an external dual-band antenna. The bench images currently use
  a 16 MiB flash layout, which fits within this board's flash. Confirm the
  fitted module before flashing and measure PSRAM on first boot.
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
  checks the subscription ID and CASE peer. Experimental board-owned commissioning
  now uses independent production trust checks; the existing separately commissioned
  lab fabric remains the fallback for initial physical tests. The external Thread border router supplies the IPv6
  route to Thread lamps/remotes. The C5 learns advertised Thread ULA `/64`
  routes on Wi-Fi via the ESP-IDF lwIP hooks; `wifi-status` reports the number
  of active learned routes, Wi-Fi channel and station RSSI. When rebuilding from
  an existing `sdkconfig`, enable the custom `ND6_GET_GW` and `IP6_INPUT` hooks
  to match `sdkconfig.defaults`. Native Thread and Zigbee on this one radio is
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
ESP-IDF v5.5.6, the project's pinned patch release. The ESP32-C5 revision 1.2
requires ESP-IDF 5.5.2 or newer in the 5.5 series.
The SDK component manager resolves the pinned Zigbee libraries during the build.

```sh
rustup target add riscv32imac-unknown-none-elf
# Activate your separately installed ESP-IDF 5.5.6:
. /path/to/esp-idf/export.sh
native/esp32/build.sh
```

For rapid feedback from the repository root, run
`python3 native/esp32/dev-rules.py --watch` (omit `--watch` for one run).
This uses cached dependencies offline and a separate host target directory.
It runs Rust library tests including synthetic wheel events. The C adapters,
full radio stacks and hardware still need their own tests.

For firmware iterations use `native/esp32/build-local.sh --dev --homekit-ota`
or put `--dev` before any other profile. This skips only the optional size
report. The full build, SDK size limits and offline flash-plan checks remain
enabled. Omit `--dev` for the regular report. Run one firmware build at a
time since the standard, OTA and HomeKit profiles share a build directory.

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

## Optional OTA build and recovery layout

See [LAN maintenance](ADMIN.md) for private key provisioning, the Node
client, SSH via a trusted host, revision-checked configuration, trial updates,
rollback, radio diagnostics and wheel timing counters. The USB-only factory
profile leaves the LAN maintenance service disabled.

For a wheel with an IPv6 ULA and no matching advertised route, the
controller waits up to 25 seconds for the border router, covering the extra
router solicitation sent after 14 seconds. It continues
as soon as the route arrives. An on-link ULA remains eligible after this
bounded wait. This check is independent for each peer.

On Secure Channel Busy the affected lane waits for the reported minimum
(at least one second), with staggered retries and normal per-peer backoff.
An absent or malformed delay uses the full 16-bit interval. Other lanes
remain active. Short station outages
allow the current subscription to survive for up to five seconds if the
underlying session and subscription are still valid. No commands are replayed.

```sh
native/esp32/build-local.sh --ota
python3 native/esp32/verify-flash-plan.py native/esp32/build/firmware --ota
python3 native/esp32/tests/test_flash_plan.py
```

The local wrapper passes `--ota` to `build.sh`. Both standard and OTA builds
reuse `build/firmware`. The most recent build replaces the previous binaries.
The OTA build uses its own `build/firmware/sdkconfig.ota`. Omit the option
to build the standard bench layout again. Keep each reviewed recovery image
and its hashes outside the build directory. A build never accesses a device.

`partitions-ota.csv` keeps factory, NVS, PHY, both Zigbee partitions,
configuration and vault at their original offsets and sizes. It adds
two sectors of OTA metadata at `0x660000` and two 4.5 MiB application
slots at `0x670000` and `0xaf0000`, within the existing 16 MiB layout.
The verifier requires application rollback in the bootloader and firmware,
checks slot capacity and rejects changed persistent offsets. This profile
does not enable eFuse anti-rollback. Artifact hashes identify a build and
provide no proof of who published it.

**Bootstrap only.** Before migration, confirm the installed layout, check
that the new ranges are unused and secure a verified recovery backup.
The initial USB installation requires a matching rollback bootloader,
partition table and factory image. ESP-IDF's generated flash plan also
initializes two erased metadata sectors. **Never replay this plan for an
update** since it resets the boot selection. Never flash the bench partition
table over an OTA installation. Keep USB recovery available until a healthy
boot, a failed trial returning to a known good image and preservation of
stored pairings have been tested. Subsequent updates must target only the
inactive application slot, retain the previous image and confirm a trial
boot only after the device passes its health checks.

## First board session (only after the build passes)

Use the [first-board acceptance checklist](FIRST_BOARD.md) for staged verification
and migration go/no-go criteria.

Confirm this is the newly purchased C5 with a fresh standard bench build.
The following command flashes the ESP itself. Never use `erase_flash` to update it.

```sh
cd native/esp32
python3 verify-flash-plan.py build/firmware || exit 1
idf.py -B build/firmware -p /dev/cu.usbmodemXXXX flash monitor
```

A fresh board starts a USB serial console without starting the radio.
Expected boot result is `rules_self_test=0`. Use:

1. `status` — report free internal heap, largest block, PSRAM size and free PSRAM
   plus minimum-free heap watermarks. Managed `matter-status` reports its last
   measured task-stack high-water mark.
2. `rules-test` — repeat the synthetic on-device rule test.
3. `zigbee-start` — explicitly create/resume the independent lab network.
4. Wait for the coordinator-ready message. For an isolated board with an
   idle USB prompt, `python3 native/esp32/zigbee-spare.py "$PORT" --console-idle --check-only`
   checks readiness without opening admission. For the first unpaired spare
   only, replace `--check-only` with `--join-spare --stage-role test-light`.
   This opens admission for up to 60 seconds and attempts to close immediately
   after a single resolved announcement. A rejoin also generates an announcement.
   Verify the intended device before applying anything. Ambiguous announcements,
   multiple switchable endpoints, changed network or IEEE identities, and
   unverified attributes abort selection. Descriptor queries expire after
   15 seconds and stale callbacks cannot satisfy later queries.

   Use `--last` to inspect the last window again without opening a new one
   during this boot. The helper never switches a lamp. Without `--stage-role`
   it does not stage a plan. For an existing topology supply
   `--expected-revision REVISION` from the last reviewed `config-show`.
   The default is zero for an empty board. The helper checks the revision,
   available slots, role and pending plans before admission. The board's
   `zigbee-plan REVISION ROLE SHORT ENDPOINT PROFILE` requires one resolved
   announcement from a closed window, repeats the attribute probe and
   appends one device in Rust. It preserves current bindings, disabled
   entries and color settings, rejects bridge ID collisions and leaves
   existing plans intact. The helper checks the full candidate against
   the original configuration plus that device and verifies its digest.
   Review the digest, role, confirmed profile, and effective curve.
   Apply separately with `config-apply REVISION SHA256` within five minutes or
   discard with `config-cancel`. Verify with `config-show` before testing
   `matter-bridge-zigbee-check --all`. No controller activation is implicit.

   When the saved imported automatic controller is running,
   use `--resume-controller --expected-revision REVISION` with `--check-only`
   to verify readiness without opening admission or stopping the worker.
   A temporary wheel trial must be inactive. If a passive wheel is saved,
   its subscription must be live. This mode expects Zigbee resume enabled.
   With `--join-spare`, the worker continues during admission. Only a
   resolved candidate allows a pause after the window closes. With `--last`,
   no new admission window is opened. The helper rechecks identity before
   inspection and attempts to restore the saved worker even on a failed
   probe. It checks fresh samples for every enabled lamp and outlet, all
   mapped wheels and any saved passive subscription after restoring. A USB disconnect or host crash can interrupt
   recovery. If interrupted, inspect `matter-status`, `config-show` and
   `boot-status` before restarting the same saved revision with `boot-start`.
   A staged append is never applied by this helper. Review separately,
   stop the worker and confirm idle before applying. A topology change
   requires a new protected boot plan before automatic operation resumes.

   For manual enrollment, `zigbee-join` opens a 60-second
   window. Pair **only a spare Zigbee lamp**, not a device still on the IKEA hub.
5. `zigbee-close` closes the join window early. Use the short address announced
   in this session with `zigbee-find 0x1234` (synthetic example).
   `zigbee-identify 0x1234` prints the stable IEEE in topology byte order;
   `zigbee-endpoints 0x1234` enumerates active endpoints;
   `zigbee-inspect 0x1234 1` requests the endpoint's input cluster
   descriptor while routing is stopped. Cluster presence alone does not
   prove color-temperature support; verify actual attributes with a watch.
6. Use the reported endpoint with `zigbee-power 0x1234 1 read`,
   `zigbee-power 0x1234 1 on`, and `zigbee-power 0x1234 1 off`.
   Confirm manually and read again; queued commands are not acknowledgements.
   Never store short addresses as durable identities. This manual test does not
   correlate a readback to a prior request; run just one operation at a time.
7. To test the actual rules with this one explicitly selected lamp, enter
   `zigbee-watch 0x1234 1 white` (or `rgb` for a lamp with readable XY color
   and color mode, `level` for brightness only, `outlet` for on/off only).
   The coordinator resolves the short address to
   the device's stable IEEE identity for the session and re-resolves it before
   every request. It polls every two seconds and requires a complete baseline
   before issuing any command. `zigbee-watch-status` shows readiness.
   For white mode the lamp must report valid physical color-temperature limits.
   The `rgb` profile uses the shared sunset curve and transitions to adjustable
   white at brighter levels when the lamp reports temperature support and valid
   limits. It confirms the target CIE XY coordinates in XY mode or the target
   temperature in temperature mode.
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

This bench path uses the ESP as an operational controller over authenticated
CASE. For the separate board-owned PASE commissioning path, see
[experimental on-board commissioning](#board-owned-matter-fabric-and-experimental-on-board-commissioning).
Keep the pinned rs-matter commissioner's test-attestation bypass disabled.
For initial physical tests, use the existing matter.js commissioning path on
your Mac with its unchanged library defaults, then stop that controller
before handing its **new lab identity** to the board. No simultaneous use of
the same fabric identity, and never use the live Pi's fabric. Normal bench requests keep the lab copy only in ESP RAM for the
duration of the request. They never log setup codes or private material.
The opt-in boot vault stores authenticated ciphertext. The separate
[plaintext lab observer](#optional-plaintext-single-lamp-observer-for-an-isolated-test-board)
is a deliberate single-lamp exception requiring its own plan and apply.

1. With the new C5 on USB, start `wifi-start` at its console. SSID and WPA2/WPA3
   password are entered in hidden prompts (disable terminal local echo).
   No values go into a command argument or command history. Hidden entry
   times out after two minutes idle or five minutes total per prompt, rejects
   overlong/control-character input and multiline pastes, and wipes failed
   buffers. Ctrl-C cancels. An ongoing paste is discarded until the input
   becomes quiet; stop sending data or disconnect the terminal. Do not paste
   credentials at the ordinary prompt after cancellation or timeout. Run `wifi-status`
   until `ipv6_linklocal=1`; if idle and disconnected, `wifi-reconnect` retries
   the existing RAM-only configuration. Run `matter-net-test` to check UDP and the
   monotonic timer over IPv6 loopback before importing any fabric. For radio
   comparison use `wifi-start 5g` (or `2g` / `auto`). Thread reachability generally requires a routable
   IPv6 path via the external border router. Start with Zigbee stopped.

   For an explicitly authorized bench network, `wifi-lab-save` saves the
   currently connected Wi-Fi settings in **plaintext NVS**, without eFuse
   provisioning. `wifi-lab-status` reports whether a record is present.
   On subsequent boots the board starts Wi-Fi from that record when no
   valid, armed controller record takes precedence. With saved Wi-Fi and
   an existing ready coordinator, `zigbee-lab-resume on` closes joining and
   saves a single opt-in flag. Automatic coordinator resume gives the station
   up to 45 seconds to acquire link-local IPv6 before starting the Zigbee
   radio. The console remains available during that wait. The board restores
   only an existing SDK network with joining closed. It never forms one.
   Inspect with `zigbee-lab-resume`, disable with `zigbee-lab-resume off`.
   `wifi-lab-forget` removes both records. Radio events `zb_resume` report
   the immediate SDK result and failure stage. `zb_failure` records the
   asynchronous failure stage and whether formation was prohibited.
   A station task retries
   association with backoff and restarts the Wi-Fi driver after repeated
   failures, leaving the station configuration in memory. `wifi-status`
   reports attempts, driver restarts, immediate connect errors and timeouts.
   When set to automatic, successive recovery restarts rotate between
   automatic (0), 2.4 GHz (2), 5 GHz (1) and automatic again. With Zigbee
   active, a timed-out full automatic scan schedules this fallback after
   the retry delay. A failed last-channel hint still gets a full scan.
   The 60-second minimum between restarts remains in force. A healthy link
   stays in place. Explicit band choices remain fixed. `band_policy` shows
   the requested setting and `active_band` the current scan policy. Automatic
   selection favors 5 GHz within an 6 dB signal gap. On disconnect, try the
   last associated channel first using a fast scan. After a failed attempt
   return to full scanning. Neither hint changes the saved record.
   The lab record starts only Wi-Fi. Use
   `wifi-lab-forget` to remove it before the next boot. This does not secure
   old flash bytes against physical recovery. Use the protected boot vault
   for credentials that need flash confidentiality.
   `wifi-lab-band 5g`, `2g` or `auto` lets you try another band with the saved
   lab credentials and leaves the saved boot setting intact.
   While disconnected, `wifi-lab-scan` checks which access points advertise
   the saved network. It reports channels, signal strength and authentication
   modes without printing network names, hardware addresses or credentials.
   `restart` invokes the SDK software restart while controller operations are
   idle. The boot console reports the reset reason for recovery tests. The
   USB console can re-enumerate during the restart, so reconnect the serial
   client if its open port disappears. For standalone power and outage testing,
   power the board independently of the test computer.
   The Wi-Fi profile enables lwIP's Router Advertisement Route Information
   Option (RIO) support for Thread prefixes. `wifi-status` reports the number
   of observed ULA /64 routes. The count can change after association as
   border-router advertisements arrive.
   With Wi-Fi ready, `matter-bridge-test` runs a synthetic bridge and a second
   Matter controller over IPv6 loopback on the ESP. It checks CASE, endpoint
   discovery of one simulated XY/CT light, one white-temperature light,
   two dimmable lights and two outlets with sparse
   endpoint IDs, isolation of their power states, brightness, XY and white temperature changes,
   and reports task-stack margin. Stage -68 flags an XY write accepted by
   a white-only endpoint or an unexpected white-temperature readback.
   Stage -69 flags failure to turn a simulated dimmable light off after
   a level change. The test rejects out-of-range levels
   and mismatched confirmations before verifying the next successful write.
   Before exiting, the test verifies that the bridge has an established
   controller session (-73), the controller queues exactly one CloseSession
   through the normal shutdown path (-74), and the bridge actually removes
   that session within the bounded observation period (-75).
   Before CASE the test uses rs-matter FabricPersist to serialize the
   isolated bridge fabric, drops that Matter instance and runs startup on
   a fresh one. It requires the same node ID, fabric ID and nonempty ACL.
   The unchanged controller discovers the restored bridge by compressed
   fabric ID and node ID before CASE. Two additional private IPv6 UDP sockets
   exchange DNS-SD queries and replies on loopback. The adapter suppresses
   announcements and requires an exact match for the expected loopback
   address and port before using the discovered destination. No multicast
   packets leave the board. Stages -63 through -67 indicate socket allocation,
   mDNS worker failure, resolution failure, timeout or address mismatch.
   Stages -59 through -62 indicate persistence, snapshot decoding,
   startup or identity/ACL mismatch. The default diagnostic keeps its snapshot in RAM.
   With routing stopped and Wi-Fi ready, `matter-bridge-test stage`
   saves both synthetic identities in an isolated encrypted bridge_probe record
   before CASE. After restarting, pause routing again and run
   `matter-bridge-test verify` to require both saved identities and ACLs.
   Use `matter-bridge-test clear` to remove only this test record. Neither
   mode commissions a LAN bridge or changes household pairings.

   The separate protected snapshot adapter targets the bridge_v1 blob
   in lh_vault with a dedicated HMAC domain. It requires an already
   provisioned hardware key. It is not enabled for lab boot or the
   loopback test. The experimental bridge service supports a timed first
   commissioning window and a closed restart with saved state. Its supervisor
   owns separate IPv6 service and multicast sockets. A Wi-Fi disconnect or
   address change discards sessions and sockets. Recovery reloads stored
   fabrics with commissioning closed. An interrupted first window without
   a fabric requires another explicit request.
   On automatic managed startup with enabled direct Zigbee endpoints, the
   controller attempts closed recovery only. Missing identity leaves the
   bridge inactive. An accessory error stops only the bridge task. Lab,
   passive, and gateway-only configurations never attempt recovery.

   The separate create-only `bridge_id_v1` record contains the accessory
   identity and SPAKE2+ verifier. Its hardware key domain differs from the
   controller, mutable bridge fabrics and test snapshots. Factory import
   validates key correspondence, chain, revocation and signed declaration
   before storage. The [admin client](ADMIN.md#provisioning-a-bridge-identity)
   accepts a binary factory stream over authenticated TLS during a physical
   UTC lease. Request the first window separately after resuming control. There
   is no bundled identity. Apple Home commissioning remains untested.
   No eFuse is programmed by this test.
   The controller also subscribes to one lamp's OnOff attribute. Two
   changes made outside Matter must arrive as unsolicited reports with
   the expected path, subscription ID, state and changed data version.
   The bridge samples existing observations every 250 ms, skipping busy
   locks without initiating additional Zigbee requests. A change to power,
   level or color invalidates its cluster. Loss or recovery of a previously
   observed endpoint invalidates the entire endpoint. This diagnostic
   reserves one subscription and creates no advertised accessory or Zigbee write.
   The standard firmware also accepts `matter-bridge-test offline` with
   Wi-Fi stopped and Zigbee inactive. It uses the SDK's non-radio entropy
   source for that isolated test and releases it before returning.
   With Wi-Fi and the Zigbee coordinator ready, and managed routing stopped,
   `matter-bridge-zigbee-check ROLE` reads a configured direct Zigbee endpoint
   through authenticated Matter loopback. Use `matter-bridge-zigbee-check --all`
   to inspect all enabled direct Zigbee endpoints together on one fabric.
   An empty selection or any failed binding fails the test. The probe
   releases the acquired watches on exit. It checks the projected Matter
   endpoint and device ID, reads power and (for lamps) brightness from
   a fresh Zigbee observation, and exposes no write commands. Outlets
   omit LevelControl. White-only lamps also expose ColorControl with
   the measured physical limits and current temperature in mireds.
   The test exercises MoveToColorTemperature at both limits, rejects
   mismatches and invalid targets, and verifies that changing temperature
   while off leaves the lamp off and its temperature unchanged. The Zigbee
   adapter checks that the lamp is still on when verifying the command.
   RGB probes use the current Zigbee snapshot to distinguish XY-only lamps
   from XY lamps with physical color-temperature limits. The probe exposes
   the corresponding ColorControl features alongside a dimmable or
   temperature-light descriptor. It does not claim full Extended Color
   Light support. Hue/saturation mode is not handled by the Zigbee bridge.
   The test passes XY coordinates directly to the adapter without an sRGB
   conversion. A successful write requires fresh confirmation of power,
   mode and the exact coordinates or temperature. In XY mode the inactive
   temperature is represented by zero. The real-device probe is read-only.
   For brightness the bridge prototype supports MoveToLevel and
   MoveToLevelWithOnOff for levels 1–254 with transitions of 0–10 deciseconds.
   Plain MoveToLevel ignores an off light without sending a command or
   issuing a write ticket. An on light receives the Zigbee level command
   without OnOff. Stages -70 through -72 check the off case, rejected
   mismatched confirmation, and successful dimming while on. A null
   transition uses 0.2 s. The bridge rejects longer transitions and
   unsupported option masks. Readback follows the transition and must
   confirm both power and the requested level. Continuous movement and
   Apple Home commissioning are still pending.
   `wifi-udp-probe IPV6 PORT` separately checks three datagrams
   against a local IPv6 echo listener for radio-coexistence diagnosis.
   The coordinator enables Wi-Fi/802.15.4 arbitration at the SDK startup
   signal before starting network initialization. Use `radio-sample` before
   and after `zigbee-start` to compare FreeRTOS idle microseconds over a
   1.5-second interval, available internal memory, largest contiguous block,
   PSRAM and low-water marks. Compare the echo listener's receive count
   with the ESP's confirmed returns to localize any packet loss.
   For a read-only recovery test use the lab transfer action `monitor`
   with one RGB-capable Matter endpoint. It runs the managed lamp lane
   and discovery for up to three minutes with an in-memory topology,
   no wheel subscriptions and no command dispatcher. Wait for
   `matter-status` to show a fresh lamp mask of `0x0001`. On an isolated
   test board, `wifi-lab-drop` disconnects the station once without changing
   the AP or saved credentials. Check that the mask clears and returns
   after IPv6 recovers, and verify `zigbee-status` and the UDP probe again.
   A busy read can briefly clear the mask. Confirm the disconnect with
   `wifi-status` and the increased connect attempt count. Use `matter-stop`
   for early exit. This does not simulate loss of USB power or router reboot.
   Alternatively, use `monitor-bridge` with that same single RGB endpoint.
   After the first verified lamp sample, the same controller task runs
   the six-device synthetic bridge test once on separate loopback sockets
   and an independent temporary fabric. The live lamp remains read-only.
   Inspect `radio-log` for repeated `bridge_sample` entries between
   `bridge_start` and a successful `bridge_result`. A successful bridge
   result alone says nothing about lamp freshness. Wi-Fi loss drops the
   test sockets and a new test starts after controller recovery. The
   three-minute monitor deadline covers all retries. Stop with `matter-stop`.
   For the same read-only test against real Zigbee devices, use
   `monitor-zigbee --bridge-revision REVISION` with the reviewed, applied
   revision from `config-show`. The console syntax adds the revision after
   the vendor ID. The board refuses a missing or stale revision before
   prompting for the lab identity and checks the revision again every time
   the controller acquires its Zigbee watches. All enabled direct Zigbee
   devices must pass the same checks as `matter-bridge-zigbee-check --all`.
   No synthetic fallback is used. A zero bridge result verifies the physical
   reads through local Matter loopback. Check the separate sample count for
   overlapping live Matter reads. The test exposes no LAN accessory.
   The C5 takes one SDK software reset before initialization when the reset
   source is a USB peripheral reset. The power-on and software reset paths
   skip that step. Router solicitations are scheduled 4 and 40 seconds
   after link-local readiness. A missing ULA route at single-lamp startup
   or a CASE timeout without a matching route can request up to three
   extra refreshes per association. All five refreshes share a 10-second
   minimum spacing. A LAN address may precede the Thread route. The
   first address with a live route hint gets priority, with other addresses
   retained for fallback. Every address still requires authenticated CASE.
   Offline Wi-Fi waits and a full 20-second watchdog cycle reset the Matter
   retry delay. Short online failures still back off to 30 seconds.
   On loss of Wi-Fi readiness, the managed controller discards its UDP
   socket and sessions, then reconnects through the current interface.

   `radio-log` reads a volatile ring of 96 events. Each record contains an
   event number, milliseconds since boot, a fixed label and two integers.
   Use the filtered USB collector only at an idle prompt, outside any hidden
   input session. Keep captures outside the repository.

   ```sh
   python3 native/esp32/radio-log.py "$PORT" --console-idle --samples 10 --interval 3
   ```

   | Event | a | b |
   | --- | --- | --- |
   | connect, driver_start | SDK result | scan band policy |
   | cancel, driver_stop | SDK result | attempt or restart count |
   | associated | channel | authentication mode |
   | disconnected | SDK reason | RSSI |
   | channel, authmode | previous | current |
   | scan | scan status | result count |
   | scan_hint | SDK result | last channel or 0 for full scan |
   | heap | free internal bytes | largest internal block |
   | link_local | ready | interface index |
   | global_ip, routes | address present or route count | unused |
   | ip6_request | SDK result | attempt since loss of link-local |
   | ip6_recover | disconnect result | ms without link-local |
   | discovery | usable addresses including fallback | lookup duration in ms |
   | peer_route | 1 matching RIO, 0 unknown, -1 previously lost | wait in ms |
   | case_start | zero-based candidate index | unused |
   | router_refresh | interface index | unused |
   | zb_resume | task start result | immediate failure stage |
   | zb_failure | failure stage | resume only |
   | zigbee_ready | channel | unused |
   | transport | controller return code | unused |
   | auto_sample | level or -1 for off | active mode (HS 0, XY 1, white 2) |
   | auto_value | hue, X or mired | saturation, Y or 0 |
   | auto_color | 1 white, 2 RGB, negative if unconfirmed | command and readback ms |
   | level_probe | 1 accepted, -1 unconfirmed | command duration ms |
   | bridge_start | 0 synthetic, 1 configured Zigbee | unused |
   | bridge_sample | consecutive read count during test | ms since previous sample |
   | bridge_result | loopback result (0 success) or bridge startup error | elapsed ms (0 for startup error) |
   | case_result, lamp_read | result (0 success, -11 timeout) | elapsed ms |
   | wheel_discovery | candidate count | elapsed ms |
   | wheel_case_start | zero-based candidate index | unused |
   | wheel_case_result | CASE result | elapsed ms |
   | wheel_subscribe | 0 success, -3 exchange, -1 subscription, -11 timeout | elapsed ms |
   | wheel_command | trial level 1, power 2, negative on failure | first input to response ms |
   | wheel_readback | trial 1 confirmed, -1 unconfirmed | first input to readback ms |
   | case_close | CloseSession reports queued locally | live CASE sessions selected |

   On an explicit managed stop with the transport running, the controller
   drops its application tasks, then sends a standard CloseSession on each
   active CASE session of its fabric. The entire drain is capped at 750 ms.
   These reports have no acknowledgement. A counter cannot prove delivery.
   Link loss and abrupt power cuts still require normal session recovery.

   The ESP-IDF build runs `prepare-transport.py` to apply a local receive
   fix to the checksum-pinned rs-matter-transport 0.5.1 archive. Upstream
   drops standalone CloseSession with NoExchange before handling the status.
   For an encrypted CASE initiator CloseSession only, after normal packet
   validation and replay checks, pass this status to the library's existing
   close handler. No application exchange is allocated. The Cargo path
   override is confined to this firmware build. Host builds and the global
   cache stay unchanged. Recheck the loopback test before updating the pin
   or removing this compatibility fix.

   The managed wheel lane allows 15 seconds per CASE attempt. Lamp lanes
   keep their independent eight-second deadline. CASE result categories
   include timeout (-11), network (-12), no shared root (-13), authentication
   (-14), busy (-15), invalid response or peer failure status (-16), protocol
   (-17), state (-18), session (-19), exchange (-20), buffers (-21),
   data (-22), time (-23), address (-24) and unclassified (-4). These
   categories do not identify a specific root cause on their own.

   The collector detects reboots using a per-boot random tag and reports
   missing event sequence numbers as `radio_gap`. After 30 seconds without
   link-local IPv6 the station requests reassociation at most once per
   120 seconds. It keeps retrying address creation every five seconds.
   By default, a topology without wheels omits the rules dispatcher and
   runs read-only. The protected `boot-behavior-plan` auto mode below
   explicitly enables color adjustments without wheel input. Both paths
   keep the normal identity checks.

   For 30 seconds after losing a station, the managed controller can wait
   up to 2.5 seconds for the first candidate's previously advertised /64.
   Ordinary LAN addresses and unknown prefixes proceed immediately. This
   hint never selects a gateway or replaces CASE authentication.

   A lamp event records the first read of a session or a failed read.
   A successful connect call means the driver accepted the request. Look
   for association, link-local readiness, CASE and a successful lamp read
   before counting an end-to-end recovery. A cancellation can itself yield
   a disconnect event. Sequence numbers restart on reboot.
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
   the device again. Use the read-only `rgb` action for a color-capable lamp.
   It reports power, level and the active channels. Mode 0 reports hue and
   saturation, mode 1 reports X and Y, and mode 2 reports mireds in the
   first field. The range gives the lamp's physical temperature limits.
   For a BILRESA, use its address, role `living-room-wheel`, endpoint argument
   `1` (ignored for watch), and action `watch`. After the subscription succeeds,
   turn and press the remote for 60 seconds; new authenticated events are
   reported without driving any lamps. Priming/historical data is ignored;
   duplicate event numbers are suppressed. At most 32 events in each report
   exchange are printed, with no automatic reconnect in this bench command.

   For a joint test with an already authorized imported single-lamp automatic
   controller, stop the route and wait for idle. Use `boot-watch REV NODE`
   with the public wheel node ID from that same offline fabric. Leave the
   original wheel controller in service. The ESP starts its existing lamp
   rules and subscribes to this one wheel via operational discovery and CASE.
   The passive receiver counts complete, authenticated, deduplicated events
   and cannot enqueue commands in observation mode. `matter-status` reports
   `passive_wheel_live` and `passive_events` separately from the mapped
   wheel mask. A live subscription alone cannot prove physical wheel input.
   With a live subscription or prior reports, each `passive_position`
   row gives cumulative up/down steps and single presses for one of the
   three positions. Endpoints 1/2/3 are up/down/press for position 1,
   4/5/6 for position 2 and 7/8/9 for position 3. The shared Rust decoder
   counts an initial step immediately and adds only new steps from later
   cumulative reports. A single completed press increments `press` once.
   Compare counter differences before and after each physical gesture.
   These are inputs only. They do not measure actuation or visible latency.
   Reconnection clears unfinished gestures and resubscribes. The counters
   reset on a new worker and never write event history to device storage.
   End with `matter-stop`, wait for idle, then `boot-start REV` to return
   to normal operation and check for a fresh lamp sample. The test writes
   no mappings, boot records, controller keys or peer reservations.

   For persistent observation, start from an imported automatic boot with
   explicit Zigbee resume, a single enabled Matter lamp and no mapped wheels.
   First verify the peer using the temporary test above. Stop the worker and
   stage `boot-watch-plan REV NODE` using that same fabric's public wheel node.
   Inspect the revision, node, Zigbee resume, zero wheel routing and the exact
   plan ID. Use `boot-apply REV PLAN_ID` and check `boot_passive_node` in
   `boot-status` before a separate start or restart. This option is sealed
   inside the existing encrypted record and is revalidated at startup.
   Check for both a fresh lamp and a live passive subscription. To remove it,
   stage `boot-watch-plan REV off`, review and apply as above before changing
   the behavior policy. Rebinding to a new topology drops the passive listener
   so a mapped wheel can take over without duplicate processing.

   **Temporary direct control test.** Check that the selected position on
   the source controller maps both dim and power to the one observed lamp.
   Verify the exact revision and node, fresh lamp, current subscription and
   `wheel_trial_position=0 remaining_ms=0`. Suspend competing wheel actions
   with an independent timed restoration before enabling the trial.
   `matter-wheel-trial REV NODE POS` permits that position only (1–3) for
   75 seconds using the normal Rust rules. The temporary route is RAM-only.
   An invalid binding, wrong position, stale input, lost lamp freshness,
   lost subscription or worker restart prevents further dispatch. Each
   arming has a distinct generation. An active trial cannot be extended.
   `matter-wheel-trial off` cancels it early. Check the inactive status,
   allow in-flight writes to finish, restore the original controller and
   confirm its runtime health. A command acknowledgement is distinct from
   readback and from a physical indication of visible latency.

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

## Offline migration from the existing LightHome

After the replacement passes the physical tests, export the logical configuration
using the existing `lighthome agent config` command, to a private location outside
Git (for example under `.local/`). Use the raw configuration or the full agent
snapshot as input. Create a separate mapping based on confirmed Matter node IDs,
Zigbee IEEE identities, endpoints and verified capabilities. The synthetic
[mapping example](examples/migration-mapping.example.json) and
[public inventory example](examples/migration-inventory.example.json) correspond to
`examples/devices.example.json`. A direct Zigbee lamp mapping may specify an
integer `bridgeEndpoint` from 2 through 65534 to reserve an existing Matter
endpoint ID or resolve a collision. Unspecified bridge IDs are derived from
the Zigbee IEEE address and endpoint. Disabled lamps retain their IDs.

Use the inventory format with the real lab
board only after commissioning the intended spare devices. Copy only the
specified public result lines (not full serial logs) into a private file:

- `fabricPeers`: the complete header and entries from `fabric-peers`.
- `matterInspections`: one array of lines per `fabric-inspect NODE`, including
  the declared endpoint count, every endpoint line and the matching complete
  line. It performs authenticated readbacks for lamp profiles, without writes.
  Both `white` and `rgb` establish `level` and `outlet` support. Each color
  profile needs its own readback. White requires active temperature mode.
  RGB requires both `rgb=yes` and `verified=rgb` for the same endpoint.
  Older records without the RGB field retain their original profiles.
  Switch endpoint presence is checked for wheel groups, but
  the actual physical up/down/press event behavior still needs testing.
- `zigbeeNetwork`: the single result line from `zigbee-network-identity` (or
  `null` if no Zigbee mapping is needed). This is a public network token, not
  a key.
- `zigbeeProbes`: the successful result lines from `zigbee-probe SHORT ENDPOINT
  PROFILE` for each mapped Zigbee lamp. The probe reads the same attributes as
  the managed controller, checks stable IEEE and coordinator/network identity,
  and cannot write or be adopted by a managed writer. Stop routing and watches
  first. No probe result is emitted for incomplete or stale observations.

The inventory is an operator-collected snapshot, not a signed attestation or
proof that the role corresponds to the intended physical lamp. Use fresh output
from the same isolated controller/network and verify the actual lamp identity.

Instead of manually constructing JSON, copy the public result lines in the
order above (ledger, complete Matter inspection blocks, Zigbee network, then
probes) into a private plain-text file. The offline collector accepts CRLF and
blank separators, rejects unknown lines, incomplete/duplicate blocks and mixed
identities, and emits JSON only after validating the whole snapshot. It never
connects to a serial port or the network. Do not copy full logs or setup codes.

```sh
umask 077
mkdir -p .local
node native/esp32/collect-inventory.mjs < .local/public-results.txt > .local/inventory.next.json &&
  mv .local/inventory.next.json .local/inventory.json
```

The collector does not verify physical role assignments or snapshot freshness;
the subsequent converter checks that every mapped role has complete evidence.

```sh
umask 077
mkdir -p .local
node native/esp32/migrate-topology.mjs .local/source.json .local/mapping.json .local/inventory.json > .local/topology.json
```

This offline host utility preserves role IDs, enabled states, dim/power group
assignments and the effective color curve. Names remain in the original host
configuration; the ESP topology uses IDs only. It rejects missing/duplicate
mappings, conflicting peers and incompatible outlet profiles. With the inventory
file it also rejects unconfirmed peers, foreign or incomplete inspections,
missing dim/power Switch endpoints, mismatched Zigbee network tokens and
missing/insufficient readbacks (including for disabled lamps). The legacy
two-input mode remains available for drafting but explicitly warns that no
inventory was checked; do not activate that draft without completing the
verified workflow. It never uses
old gateway IDs as Zigbee IEEE IDs or old fabric node IDs as new identities.
No Node runtime is required on the board. Verify the generated topology through
the board's plan command before applying; nothing is staged or activated by
the converter. Do not copy the existing fabric or network credentials into
the mapping.


### Move one wheel while other lamps are still on the old controller

Use a fresh agent config snapshot, the JSON object from the board's
`config-show`, and a private binding file such as
`{"id":"living-room-wheel","node":"201"}`. Use the confirmed operational
node on the same fabric as the running ESP controller. Verify its role and
all nine Switch endpoints independently. This offline draft cannot check
fabric membership or detect a swapped device.

```sh
umask 077
node native/esp32/migrate-wheel.mjs .local/source.json .local/current.json .local/binding.json > .local/wheel-draft.json
```

The report on stderr lists candidate positions and missing targets. A
position waits for every dim and power target, including switched outlets.
Rerun after adding more lamps. Existing assignments must agree with the
source. A missing color profile uses the default curve. Review the board
plan against the same revision, check the exact echo and unchanged curve,
and use `config-cancel` for a rehearsal. Keep competing control disabled
before activating a mapping. Applying a changed topology requires a new
boot authorization for that revision. Review the removal of the passive
listener during rebind and verify the mapped subscription after startup.

### USB helper synchronization

Both `lab-transfer.py` and `topology-transfer.py` first send Ctrl-C and wait for
an ordinary console prompt; they never submit an unknown pending secret line.
If the ESP-IDF console is in dumb terminal mode, Ctrl-C may be ignored at an
idle ordinary prompt. Only after visually verifying the isolated board has a
**blank `lighthome>` prompt**, close the terminal and retry the helper with
`--console-idle`. This explicitly permits the Enter fallback. Never use that
flag while a hidden prompt, partially typed command, or another user session
is open. The helpers do not automatically apply a topology or restart service.

## Managed multi-remote topology (experimental)

**First flash the new partition table on the unpaired ESP32-C5 test board.**
The existing factory app and Zigbee storage offsets are unchanged; a 64 KiB
NVS partition called `lh_config` stores only the topology and its revision.
Never erase the Pi, TRÅDFRI gateway, or an existing Zigbee network for this
test. No secrets belong in the topology.

The synthetic [topology example](examples/topology.example.json) illustrates
two independent BILRESA wheels, three output positions per wheel, and mixed
Zigbee/Matter lamp groups. Limits are 16 lamp endpoints, eight wheels and 24
distinct Matter nodes (32 SDK session slots), **software limits, not verified
radio/heap capacity**.
A lamp has a unique ID, transport-specific stable identity, endpoint and
`white`, `rgb`, `level` or `outlet` profile. Set `enabled: false` to disable a target.
Zigbee IEEE IDs are 16 hex digits in human-readable MSB-first order. Matter
node IDs are decimal strings. The IPv6 `address` is optional (a fallback
if DNS-SD fails); optional `port` (default 5540) applies to that hint. Each wheel has exactly three positions with independent
`dim` and `power` target lists. Empty lists are ignored; outlets cannot dim.
Each wheel turn reaches ready group members independently. A busy member
can catch up for up to 500 ms without replaying steps on other lamps.
Group power uses one decision across fresh, ready members. If any is on,
turn those members off, otherwise turn them on. Allow up to 350 ms for
pending reads before excluding busy members. Offline members receive no
speculative writes and rejoin on fresh observations for new inputs.
White lamps use the shared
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
   candidate and `plan.sha256`. `config-plan-status` shows the staged revision,
   digest and remaining lifetime; `config-cancel` discards it. If changed, run
   `config-apply EXPECTED_REVISION SHA256` with the displayed base and full digest
   within five minutes. Stale, replaced or expired plans are rejected.
   Read `config-show` to verify the new revision. If a commit reports an error,
   inspect the stored revision before replanning (the write may already have
   succeeded). Updating config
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
   correspond to zero-based JSON array indexes); `zigbee-status` shows
   coordinator startup/readiness and `zigbee-watch-status` shows watches. Use `matter-stop`, wait until stopped, then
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

## Board-owned Matter fabric and experimental on-board commissioning

The board can now generate an independent operational fabric entirely on-device
using the pinned rs-matter certificate generators and ESP hardware entropy.
It creates a random fabric/node ID, IPK, root and intermediate CA certificates,
and a separate controller operational certificate and private key. The root
private key is dropped after signing the intermediate; the intermediate key
can issue future peer NOCs from verified CSRs. The controller identity is
validated with the same library certificate-chain and fabric-import checks as
the existing CASE path.

With the protected vault key already provisioned, lab Wi-Fi active, and the
Matter controller stopped:

- `fabric-status` reports `owned_fabric_record` (0 absent, 1 authenticated,
  -1 unavailable/corrupt), public local node/vendor IDs, and peer-state counts
  if present.
- `fabric-check` runs with Wi-Fi up and the controller stopped. If no
  issuer exists it generates a temporary test fabric in RAM, seals and
  opens its issuer record with the hardware-backed vault and checks the
  issuer key, certificate chain and controller identity. A stored record
  must pass verification directly. A corrupt record never triggers a
  replacement. Check `issuer_check=passed`, the source and each worker's
  remaining stack in bytes. `persisted=0` means the check performed no
  persistent writes. This test never opens commissioning or starts routing.
- `fabric-create VENDOR_ID` creates the independent fabric once. Use the
  intended commissioner vendor ID, not a lamp manufacturer's ID. For an
  isolated prototype, use the Matter test vendor ID 65521. This neither
  commissions a device nor changes the existing boot record. A corrupt or
  existing issuer is never overwritten automatically.
- The LHF2 record in the existing vault uses a distinct hardware
  HMAC derivation domain, random nonce and AES-GCM authentication. Existing
  partition offsets are unchanged. Boot records now authenticate their
  origin separately: imported LHV3 or owned LHO3 (1512 bytes). A SHA-256
  digest of the exact topology JSON is sealed inside the authenticated boot
  record alongside its revision; startup and apply reject a same-revision
  changed record.
  Owned startup refuses missing, corrupt or substituted issuer/controller
  records, rather than treating them as imported. Legacy LHV1 and interim LHV2/LHO2 records remain
  decryptable but auto-start is disarmed: explicitly reauthorize with
  `boot-plan-owned REVISION` for the same owned identity or `boot-plan` with
  the existing imported identity via hidden input, then apply. No peer/fabric
  records are erased, and no devices need to be paired again just to rearm.
  Existing authenticated issuer-only LHF1 records load without writes and upgrade atomically on the
  first peer reservation (LHF1 had no ability to commission peers). `boot-disable` does not
  remove the issuer. Loss of the issuer means no further issuance on that
  fabric, so do not erase the vault or clone it to another board.
- Once devices have actually been commissioned on the owned fabric and
  configured in a tested topology, `boot-plan-owned REVISION` stages the
  controller identity without a Mac-side key import. It validates the
  issuer, topology and controller chain; every referenced Matter peer must
  be confirmed in the board-owned ledger at plan, apply and boot. The boot
  record is authenticated as owned, and must match the issuer's controller
  identity exactly. `boot-status` shows `boot_origin=owned`, `imported` or
  `legacy_reauthorization_required`. It refuses to replace a different
  existing boot fabric. Inspect the plan; `boot-apply REVISION PLAN_ID` remains
  separate and does not restart services. After applying, `boot-start REVISION`
  explicitly starts the saved controller without reboot on the same active
  Wi-Fi; it refuses changed credentials, revision or incomplete peers.
  The boot record contains only the
  operational identity, never the CA signing key.

**Pairing status:** rs-matter-onboard 0.5.1's
`Commissioner::verify_device_attestation` is an unimplemented verification
hook. The only success path requires `allow_test_attestation=true`, which
LightHome does not enable. In particular, a valid operational certificate
chain is not proof of device authenticity. LightHome implements an independent
strict verifier rather than using that incomplete helper.

The Rust `attestation.rs` verifier and internal `commission.rs` transaction
are now cross-compiled. The verifier uses the pinned Matter certificate
type/extension parsers, the DER library's original signed bytes,
and Matter's normal P-256 verifier: it checks exact DAC/PAI/PAA issuer
names, key IDs, signatures, validity, VID/PID constraints and the CSA
certification declaration (test signing keys and non-official declarations
are refused). It requires independently trusted UTC and fresh verified
revocation evidence. Attestation and CSR are bound to their own fresh
nonce and the live PASE challenge; malformed or duplicate TLV fields,
wrong signatures, sessions or nonces are rejected. The CSR's own signature
is checked before certificate issuance. Unknown/vendor-specific attestation
fields are conservatively rejected for now.

The internal on-network transaction uses public cluster client APIs for
PASE, ArmFailSafe, Basic Information, CertificateChainRequest,
AttestationRequest, CSRRequest, AddTrustedRootCertificate, AddNOC and
CASE-authenticated CommissioningComplete. It cannot issue a NOC before
the journal durably reserves the peer ID; before sending
CommissioningComplete it records that the remote commit may have happened.
A rejected pre-completion attempt rolls the fail-safe back best-effort;
uncertain completion must instead be reconciled with CASE. The experimental command below uses this transaction and the production CRL
trust provider. It does not activate routing or mutate topology.

The LHF2 fabric journal reserves up to 64 peer IDs, including failed attempts.
It stores only public node/VID/PID/status, alongside the encrypted CA material
so a successful reservation is one atomic NVS commit. It never reuses IDs,
skips the controller node, refuses other fabrics and reports public status via
`fabric-peers`. Once full, it refuses new enrollment before requesting a setup code; no silent
recycling. Confirmed inventory and pending reconciliation remain available.
Use the existing board security limitations in evaluating raw-flash rollback.

The onboarding parser uses the pinned Matter pairing APIs for standard
11-digit manual codes or standard IP-capable QR payloads. The code is read
through the existing hidden-console input and held in wiped memory.
Commissionable discovery uses the short or full discriminator as appropriate,
requires one matching open window, rejects ambiguous results and filters IPv6
candidates. A completed empty search gets one additional 7.5-second pass
after 500 ms. Ambiguous results never trigger a retry. Within one matching
instance, a known Thread route is preferred over other address hints.
A QR VID/PID must match the attested device before issuance.
The on-network route rejects BLE-only QR codes and non-standard commissioning flows.

### Review Matter assignments before migration

Use `node native/esp32/prepare-matter.mjs SOURCE.json REVIEW.json` with
a private Pi agent snapshot and a private review document containing
`evidence` (the collector output) and `assignments` (a list of role
`id` and decimal-string `node` pairs). An empty assignment list is
valid for planning. The offline worksheet keeps unresolved gateway targets,
both action groups per wheel position and the effective color curve. Each
assigned role requires an inspected confirmed peer. Ambiguous lamp endpoints,
missing Switch endpoints and duplicate nodes are refused. The worksheet
assumes a distinct Matter device per role. It is never a firmware topology.
Keep all inputs and outputs outside Git and use the full migration checks
before applying any configuration.

### USB handoff from an imported single-lamp controller

For an isolated prototype with an armed imported RGB lamp, automatic color,
closed Zigbee resume, no wheels, and a separately verified board-owned issuer,
run a read-only preflight at a blank console prompt. Replace the example revision
with the actual value from `config-show`.

```sh
python3 native/esp32/usb-pairing.py --port "$PORT" --console-idle --expected-revision 1
```

To commission one additional authorized on-network accessory, independently
verify the host UTC clock and open a fresh sharing window on that accessory.
Append `--pair --verified-host-clock` to the same command in a local terminal.
Enter the manual code only at the hidden prompt. Do not pipe it or pass it as
an argument. The helper rechecks the revision and ledger, pauses the running
controller, verifies the stored issuer, sets commissioning time and submits
only at the exact hidden firmware prompt. It requires a newly confirmed peer
before starting a read-only endpoint inventory. It never applies a topology,
replaces the boot identity or retries an ambiguous pairing. Public inventory
lines are household-specific and belong outside Git.

The helper attempts to resume the prior controller even after an operation
failure. If USB is lost or the resume check fails, inspect `matter-status`,
`fabric-operation-status` and `fabric-peers` before any new operation.
After the worker is idle, check `boot-status` and the revision before using
`boot-start REVISION` on a stopped controller. Do not repeat a pending pairing.

### Isolated on-network commissioning (experimental)

Only after the vault and basic radio gates pass, use a spare accessory on a
reachable IP network. Stop the Matter routing task and start lab Wi-Fi. The
board needs Internet access for verified HTTPS to CSA MainNet and its published
CRL endpoints. No Mac-side Matter controller is required for this transaction.
A local serial terminal is still needed for the hidden prompt (disable local echo).
Submit only one field at a time and wait for each hidden prompt. A timeout or
cancellation requires restarting the command, not pasting into the REPL.

1. Use `fabric-status` and `fabric-check`. Only on an empty isolated
   prototype, create the issuer once with `fabric-create 65521`.
   Confirm `fabric-check` reports `source=stored` and verify the peer
   count with `fabric-peers`. A separate imported boot identity remains
   active until an explicit transition. Resume the saved controller
   with `boot-start REVISION` if postponing commissioning.
2. Obtain the correct current UTC epoch from a trusted independent clock and
   run `commission-time-set UNIX_SECONDS`; `commission-time-status` checks
   the 20-minute, current-boot validity window. Do not use an approximate or
   unverified time. This does not start commissioning or change boot settings.
3. Open a commissioning window on the **spare** IP-reachable device. Run
   `fabric-pair` with no arguments, then enter the setup code only in the
   hidden prompt. Do not enter it into an ordinary console command.
4. The hidden prompts finish before the command queues an exclusive worker
   and returns to the console. Check `fabric-operation-status` until it reports
   `succeeded`, `failed` or `cancelled`; a queued command is not confirmation.
   `fabric-cancel` requests cancellation (after the current poll returns).
   The independent remote fail-safe still applies; avoid power-cycling or
   retrying immediately. A result already durably confirmed wins over a late
   cancellation. Check `fabric-peers`. Only `confirmed` is an enrolled peer. If the result
   is `completion_pending`, allow the remote fail-safe to expire (at least
   three minutes from the failed attempt), then run `fabric-reconcile NODE`
   with its public node ID. The board uses fresh CASE, not a new PASE or ID.
   Wait for the reconciliation worker result using the same status command.
   If that fails, leave the entry pending; never reuse an ID or erase the fabric.
5. Run `fabric-inspect NODE` for a confirmed peer to read authenticated
   Descriptor endpoint capabilities (OnOff, Level, Switch, Color Control and
   color-temperature support) and complete actual lamp readbacks, without
   sending writes or changing topology. The output binds every endpoint to
   the local owned controller and includes the completed endpoint count.
   Wait for inventory completion before proceeding. Then explicitly update
   and validate topology before activating the revised configuration.

The console prints the final numeric stage and worker stack high-water mark:
1 identity, 2 setup parsing, 3 fabric, 4 discovery, 5 PASE/fail-safe, 6 public
certificates, 7 DCL evidence, 8 attestation proof, 9 reserve ID, 10 CSR, 11 NOC,
12 fresh-network provisioning, 13 CASE, 14 completion, 15 confirmed, 16
reconciliation, 17–18 read-only inventory. For stages 7–8, the
`trust_step` adds a numeric-only diagnostic: 1 clock/certificate parsing,
2 root request, 3 root identity, 4 PAA point request, 5 PAA signer/schema,
6 PAA CRL request, 7 PAI point request, 8 PAI signer/schema, 9 PAI CRL
request, 10 evidence acquired, 11 DAC revocation verification, 12 PAI
revocation verification, 13 revocation checks passed. The latter is not
proof that the complete attestation or pairing succeeded. It never prints
setup material, payloads or trust URLs.

For transport diagnostics, pause the controller, verify UTC as above and
use `dcl-probe PATH` with a public MainNet certificate or revocation-point
path. It reserves 48 KiB of internal memory to simulate the pairing stack.
It does not enroll a peer or install a trust anchor. Poll `dcl-status` until
`dcl_error` changes from -1. Check both the transport result and HTTP status.
HTTP 404 means the requested resource was unavailable and cannot establish
revocation coverage. A 200 response alone does not establish trust either.
The last lookup's elapsed milliseconds, body length, TLS errors, internal
largest block before HTTPS and remaining worker stack are numeric only.
Resume the saved controller and confirm a fresh read before leaving the lab.
Use the PSRAM-aware mbedTLS default allocator in existing SDK configurations
as well as new builds to avoid forcing large TLS records into internal RAM.

The DCL provider uses the ESP-IDF verified HTTPS CA bundle with certificate
validity checks; it does not follow redirects or accept alternate/testnet
DCL hosts. It fetches an exact approved root and the issuer's revocation
points on a cancellable dedicated worker. It validates both DAC and PAI
against fresh, signed full-scope CRLs, binding the signer DER, SKID,
issuer, certificate serial and PAI vendor/product scope. For a global PAA,
the DCL point identifies the PAA operator rather than the accessory vendor.
Up to three CRL partitions per issuer are supported: labels and URLs
must be unique and each signed critical IssuingDistributionPoint must
contain exactly its DCL HTTPS URI. Every partition must validate.
A one-hop delegated signer must be a non-CA P-256 certificate with CRLSign,
signed by the exact target CA, valid at trusted UTC, and use the matching
signed indirect CRL issuer identifier. A PAI delegate requires its exact
parent certificate in DCL; a PAA delegate can omit that field. Critical
certificateIssuer entry extensions and their inherited scope are checked;
any target or delegated signer serial revoked under the exact CA rejects
the attempt, including revocations in another partition.
Missing or ambiguous data, unavailable clock/Internet, unknown schema,
HTTP-only CRLs, delta CRLs, reason-limited coverage, unsupported certificate
extensions and larger partition sets fail closed.
This strict subset of the Matter revocation algorithm may reject legitimate
devices; no production IKEA device has been verified on the board yet. Existing
paired-device control does not require the Internet or this pairing clock.

### Factory-new Matter over Bluetooth

The optional ESP32-C5 Bluetooth build includes a NimBLE central adapter for
the Matter GATT service and uses the pinned library’s Matter BTP initiator.
The setup parser accepts a standard Bluetooth-capable QR payload or a standard
manual code when Bluetooth is explicitly selected. Advertisements narrow
discovery by discriminator and the driver rejects ambiguous candidates. For
QR onboarding the attested device must still match the QR vendor and product.

The internal commissioning path uses the same production attestation,
fail-safe and durable journal checks as on-network commissioning. It sends
one explicitly supplied Wi-Fi network or Thread operational dataset over
the attested PASE session, waits for the accessory’s network response, and
switches to operational IP for CASE and CommissioningComplete. The board does
not supply a Thread network by itself. A reachable Thread border router is
needed for the operational connection. Neither the network credentials nor
the setup payload belongs in firmware settings, command arguments, or logs.

This is a build option for the bench. It adds no Bluetooth startup to the
default firmware. The optional firmware exposes `fabric-pair-ble wifi` and
`fabric-pair-ble thread` with setup and network material entered only through
hidden prompts. Each uses the same asynchronous status/cancellation and durable
recovery flow as on-network commissioning. Thread requires an existing accessible border router and
a legitimately obtained **full Active Operational Dataset** (all ten required
TLVs, including channel mask and active timestamp). The 2.4 GHz Thread
profile rejects duplicate TLVs, pending datasets and a channel missing from
the mask before network commissioning or peer allocation. The C5 is not
its own Thread border router in this build. To compile both layers
in an isolated directory from the repository root:

```bash
native/esp32/build-local.sh --ble
```

CI also builds both profiles separately and archives their flashable images;
these artifacts are build outputs only, not physically tested releases.

Remaining production gates:

1. Test MainNet TLS, schema, root and direct/delegated CRL evidence against real
   production device declarations; review additional revocation profiles
   if the devices require them. Synthetic roots are host-test-only.
2. Verify interrupted pairing, fresh CASE reconciliation after fail-safe,
   power-loss transitions, restart and subsequent enrollment. No ID reuse.
3. Test on-network multi-admin over an external Thread border router,
   followed by factory-new BLE Wi-Fi/Thread in the optional build. Measure
   free heap/stack, BLE and Wi-Fi/802.15.4 coexistence with Zigbee.
4. Validate topology separately and test actual lamp/remote routing. Do not
   migrate household devices or retire the live Pi/gateway until all
   applicable physical gates pass.

## Optional plaintext single-lamp observer for an isolated test board

This is a lab exception only. Anyone with flash access can copy the
operational private key and IPK and may be able to control the lamp even
though the firmware only reads it. Never use a household controller
identity, an issuer, or a fabric shared with other devices. The board
cannot enumerate what else a controller is entitled to access. Verify
the separate offline test fabric has exactly one commissioned lamp.
No setup code is stored. The protected boot flow below remains separate.

1. With saved lab Wi-Fi, test the isolated identity in RAM. Stop the
   controller and verify a single enabled RGB Matter lamp and no wheels
   in the accepted configuration. Check `matter-lab-status`.
2. Run `matter-lab-plan REV LOCAL PEER VENDOR` with public identifiers.
   Check the plaintext warning, revision, read-only mode and topology
   SHA-256 against the exact saved JSON. No secrets are staged.
3. Only with explicit approval for plaintext storage, use
   `matter-lab-apply REV LOCAL PEER VENDOR TOPOLOGY_HASH` within five
   minutes and enter the isolated operational identity through the hidden
   prompts. Do not pipe secrets through shell arguments, files or logs.
   The command verifies the identity and committed bytes and never
   overwrites an existing record. Recheck status after any interrupted
   transfer. Activation occurs on reboot.
4. Verify `matter-lab-status`, `matter-status`, a successful `lamp_read`
   event and a fresh lamp mask after restart without reimporting anything.
   Stop with `matter-stop` and wait for idle before maintenance. Resume
   without reboot or reimport using `matter-lab-start REV`. Remove the record
   with `matter-lab-forget` and verify status before provisioning a
   protected controller. Logical deletion cannot guarantee physical
   erasure of old flash pages. Revoke the isolated fabric at the lamp
   when retiring this test. Forgetting Wi-Fi alone does not erase it.

### Adding Zigbee endpoints to the running lab setup

Stop the reader before using the spare-device helper. Use the existing
revision even for the first Zigbee device. Review each plan and commit one
verified endpoint at a time. The plan and apply steps never start a task.
The original observer record stays unchanged. Its single Matter peer,
endpoint, address and profile must remain identical. The firmware checks
the digest of the reconstructed original compact JSON, the exact append
format, the number of additions against the revision delta, and the
absence of wheels and other Matter endpoints at startup and reconnect.
A noncanonical original document can still run at its original revision
but cannot be reconstructed after additions. A matching layout alone
does not establish which physical device joined. Check the actual probe
and network evidence before accepting each new configuration.

`matter-lab-status` reports the saved base revision. For a compatible
extension it also reports `lab_reader_topology` and `zigbee_lamps`.
Use the current **topology** revision for the following commands while
the reader is stopped and Wi-Fi is ready.

- `matter-lab-start REV` resumes background readback for all accepted
  endpoints. Bit zero of the fresh mask identifies the original Matter
  lamp. Higher bits follow the appended Zigbee slots.
- `matter-lab-start REV zigbee` additionally runs one local read-only
  bridge contract test for the configured physical Zigbee endpoints.
  It requires at least one such endpoint. Probe cleanup leaves the
  reader's watches active. Check `bridge_result` and the fresh mask.
- `matter-lab-start REV loopback` instead probes synthetic endpoints.
  Both probes use private loopback sockets. Neither advertises on the LAN.
  A transport interruption cancels the one-shot test. Restart the test
  explicitly if no result arrived. Normal boot never requests a probe.

For the isolated reader only, a saved ULA gets up to eight seconds for
an initial route advertisement during the first 45 seconds of uptime.
After that initial wait the controller proceeds with discovery even
without a matching advertisement. Twenty seconds without a lamp sample
recycles the isolated Matter transport via its normal backoff. Other
managed lamps and wheel subscriptions do not use this watchdog.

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
   `boot-apply REVISION PLAN_ID` separately. The opaque `PLAN_ID` is the
   printed hash of the randomized encrypted envelope, not of plaintext
   credentials. `boot-plan-status` shows the staged revision, ID and
   remaining lifetime; `boot-cancel` discards it. After five minutes or
   replacement, the old ID cannot be applied. `boot-status` should report
   `record=1 armed=1`. Applying does not restart the service.

   To change behavior while keeping the authenticated identity and topology,
   stop the controller and use
   `boot-behavior-plan REVISION auto|default resume|topology`. Inspect the
   revision, `auto_color`, `zigbee_resume` and plan ID before a separate
   `boot-apply REVISION PLAN_ID`. Check the flags with `boot-status`.
   `resume` also resumes a previously formed closed coordinator network with
   no Zigbee lamps configured. `topology` uses only topology requirements.
   `default` without wheels observes only. Configured wheels normally
   enable rules. `auto` enables the Rust color rules even without wheels,
   polling 250 ms after each completed read. Assign a single color writer
   to each affected lamp and check the effective curve before starting.
   The first sample after reconnect establishes a baseline. A color change
   alone does not trigger correction. Review the affected lamps again when
   rebinding to an expanded topology.

   For a migration, verify encrypted readback before removing old lab entries
   with `matter-lab-forget` and `wifi-lab-forget`. Check both lab statuses
   before restarting. Logical deletion cannot sanitize old flash pages.

   A single automatic RGB Matter lamp without wheels also supports the USB
   diagnostic `matter-level-test REVISION EXPECTED_LEVEL TARGET_LEVEL`.
   This changes real brightness. Use only on an authorized, already lit lamp.
   A queued request expires within two seconds and needs another matching
   live sample. Only the resulting Matter readback feeds the normal rule.
   Restore the original level and verify the resulting color. In `radio-log`,
   `auto_sample` reports level (-1 if off) and mode (0 HS, 1 XY, 2 mired).
   `auto_value` gives that mode's two components (second zero for mired).
   `auto_color` reports confirmed white (1) or RGB (2) and write plus
   readback duration in ms. Negative values indicate unconfirmed writes.
   The event `level_probe` records the level command response (1 accepted,
   -1 unconfirmed) and duration in ms. Only a separate read confirms a change.

4. Power-cycle the board. It should start Wi-Fi, resume an existing Zigbee
   network without forming or opening joining, reconnect to operational
   Matter nodes, rebuild fresh baselines, and resubscribe to remotes. If
   the AP is still down, the detached controller retries until it returns
   or `matter-stop` is requested. No old wheel input is replayed. Before the
   console starts, temporary driver/task startup errors get three attempts
   per phase, with 1 s and 2 s delays (at most nine seconds of extra backoff).
   Persistent failure returns to the console; if the Zigbee SDK is already
   initialized and fails internally, it is not reinitialized or reset.
   `zigbee-status` reports `startup_failure`: 0 none; 1 endpoint allocation,
   2 registration, 3 channel setup, 4 stack start, 5 stack loop exit,
   6 BDB initialization, 7 formation request, 8 close joining, 9 no saved
   network, 10 failed startup signal, 11 coordinator leave, 12 unexpected
   formation. In failure states, the Zigbee lane remains unavailable;
   a deliberate reboot may be needed. No automatic network formation.
5. Test another power cycle with the AP off, restore it, then test each remote.
   Reboot a test lamp at a different IPv6 address with no address hint in
   the configured topology; it should rediscover the same authenticated node.
   Measure `status`, `matter-status`, and `zigbee-watch-status` before
   and after reconnection; compare peak RAM/latency under load.
6. Changing topology via config-plan/apply deliberately disarms the previous
   boot revision. To retain the same encrypted identity, stop the controller,
   start Wi-Fi if required, run `boot-rebind-plan NEW_REVISION` then
   `boot-apply NEW_REVISION PLAN_ID`. Use a new boot-plan to change Wi-Fi/fabric
   credentials. Switching from an owned boot to an imported boot requires explicit
   `boot-disable` first; this does not remove the issuer. Legacy LHV1 and interim LHV2/LHO2 records need explicit reauthorization as above, not rebind. `boot-disable` removes the encrypted record without altering
   the active controller, topology or Zigbee pairing state (not physical
   flash sanitization). Reboot after disabling to verify inert startup.

On-board Matter commissioning with production attestation is implemented
experimentally; actual accessory/DCL interoperability is unverified. A final
production security profile, authenticated network administration and running
without an external Thread border router remain work items. Do not copy the live Pi's
fabric identity. Physical tests are required before migrating any real lamps.

## Milestones / go-no-go

| Milestone | Status |
| --- | --- |
| Share rules, no_std archive, bounded routing and C ABI | Host tested |
| ESP-IDF C5 cross-build and link | Default and BLE profiles passed on ESP-IDF 5.5.6, including both offline flash-plan checks. |
| Boot and heap/PSRAM measurement | Pending board |
| New lab Zigbee network and OnOff read/write | SDK adapter compiled; hardware tests pending |
| Zigbee stable identity, level/white polling, writes, Rust dispatch | 16 managed slots compiled; bench and managed mock tests passed; physical pending |
| Wi-Fi, IPv6, CASE reads/writes and white-rule commands | Standalone Wi-Fi and IPv6 verified on C5, including a CASE read from a Thread lamp via a HomePod; using a temporary lab fabric. Write, outage recovery and simultaneous Zigbee acceptance remain open. |
| Operational Matter DNS-SD | Built-in resolver linked; host packet/identity and address policy tests pass; hardware pending |
| Device-key-protected boot vault and recovery | Cross-built; host authenticated origin, exact topology digest, plan ID and offline boot tests pass; hardware key provisioning and reboot pending |
| On-board commissioning and production security profile | Experimental on-network and optional BLE implementation; host trust tests; physical production-device, radio and security gates pending |
| Matter wheel subscriptions with urgent events | Shared parser + multi-peer resubscription linked; physical reconnect pending |
| BILRESA → Zigbee and Matter position routing | Managed multi-remote/group dispatch linked; rule and mock tests passed; physical pending |
| Revision- and digest-checked topology config and NVS | Linked; parser, plan expiration and NVS failure tests pass; reboot/power-loss testing pending |
| Authenticated network pairing and registration | Experimental mTLS API and SSH host bridge; mobile app integration and physical acceptance pending |
| Signed update and rollback | Pending |
| Concurrent radio stress, restart and prolonged physical test | C5 with an idle coordinator on 2.4 GHz Wi-Fi: 0/6 local UDP echoes before runtime arbitration, 9/9 after enabling it in place, 15/15 with automatic activation after reboot. Sustained tests with Zigbee traffic and Wi-Fi outage recovery remain open. |
| Migrate devices and retire the Pi/gateway | Not authorized yet |

The [mobile pairing guide](MOBILE_PAIRING.md) covers the API, provisioning and SSH
bridge. The [ESP server readiness plan](SERVER_READINESS.html) tracks release gates.

Use a transport task/queue per protocol, a single rules dispatcher, and stable
slot mappings based on IEEE address + endpoint or Matter node + endpoint.
Do not act on partial observations, historical wheel events, stale state, or
failed command readbacks. Refresh observations and invalidate on disconnect.
The manual bench controls use polling for the watch. Managed mode supports
the shared color curve for RGB and white profiles.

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

**Current software checkpoint (no physical tests):**

- Root Rust: 12 passed; embedded Rust: 20 base / 38 extended passed.
- Host C / Rust ABI: 100 self-tests; Zigbee watch, inventory, startup policy,
  DCL URL, hidden input and topology NVS suites passed.
- AES-GCM vault host suite: passed, including full 64-peer ledger, origin
  and exact topology digest, legacy reauthorization, plan ID, expiration,
  failed/ambiguous record handling and bounded startup retries.
- Python: 15 passed. Offline migration/collector: 10 passed. Synthetic
  inventory and topology accepted by the actual firmware parser.
- Full Node suite: 38 passed, 6 blocked by sandbox `uv_uptime` / local
  socket `EPERM` failures; full integration pass is still outstanding.
- Both ESP-IDF 5.5.1 C5 cross-builds and offline flash-plan guards passed.
  Default: 2,274,848-byte binary, 156,500 bytes static HP SRAM.
  Experimental BLE: 2,620,864-byte binary, 185,064 bytes static HP SRAM.
  Static usage does not establish runtime heap, stack or radio headroom.
- First-board acceptance, hardware HMAC/eFuse provisioning (separate
  approval), production DCL/device interoperability, radio coexistence,
  reboot/rollback and migration are **not tested or authorized**.

Historical checkpoints below (sizes/test counts are not current):

- Existing Rust unit tests: 12 passed.
- Embedded Rust routing tests: 6 passed on macOS ARM64.
- Host C / no_std Rust ABI: 100 boot tests and split group dispatch passed.
- Full Node integration suite: 28 passed, 6 blocked by sandbox restrictions on
  system uptime and local socket operations; no full integration pass here.
- Installed ESP-IDF 5.5.1, the RISC-V Rust target, and pinned Zigbee 1.6.8/ZBOSS
  1.6.4 in `target/esp32-toolchain/`. The initial ESP32-C5 build and the updated
  watch-adapter build both completed. At that checkpoint `lighthome_esp32.bin`: 745,104 bytes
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
- Board-owned commissioning checkpoint: 29 embedded Rust tests with discovery-tests
  (including fabric, attestation, CRL, DCL, journal and discovery policies).
  Default and BLE firmware profiles both linked: ESP-IDF image sizes
  2,246,364 and 2,591,404 bytes respectively; static HP SRAM 156,460 and
  185,024 bytes respectively. Neither is a measured runtime heap/stack result.
  Production DCL compatibility, real device attestation, BLE, Thread dataset
  provisioning, CASE recovery and power interruption tests remain outstanding.
- Migration and inventory checkpoint: 3 offline migration tests, synthetic
  converter output accepted by the actual no_std firmware topology parser,
  17 base embedded Rust tests, 100 ABI self-tests, Zigbee mock and IEEE
  byte-order check, DCL URL policy, AES-GCM vault and 7 Python tests passed.
  Latest full Node suite: 31 passed, 6 blocked by sandbox
  `uv_uptime` / local socket `EPERM` errors. Actual ZDO endpoint descriptors
  and address-table behavior need testing.
- Async commissioning and direct CRL partitions: 34 extended Rust tests
  passed, including cancellation before/after poll, durable completion race,
  exact signed IDP URI, revoked second partition, missing partition and
  restricted scope rejection. Default/BLE cross builds passed at this
  checkpoint; ESP-IDF reported 2,250,684 / 2,595,752 bytes image size and
  156,484 / 185,048 bytes static HP SRAM, respectively. Real console
  concurrency, cancellation cleanup and direct CRL partition compatibility
  remain hardware/network acceptance tests. The base suite now has 20 Rust
  tests, and the full-capacity encrypted ledger test passes.
- Delegated CRL and dataset checkpoint: 38 extended Rust tests, including independently
  signed public synthetic PAA and PAI delegate certificates and CRLs,
  inherited issuer scope, revoked signer across partitions, exact DCL
  delegator, wrong-parent/key-usage rejection, and complete Thread dataset
  validation. Both profiles linked: ESP-IDF image sizes 2,268,184 /
  2,613,984 bytes, static HP SRAM 156,484 / 185,048 bytes. These are
  link-time measurements only. Real DCL delegated records and network
  commissioning remain acceptance tests.
- Offline flash-plan guard: 12 Python tests (including five flash-plan
  tests). Both generated profiles have the expected C5 chip headers, unchanged
  persistent partition offsets and exactly three flash write regions; artifact
  digests are printed by each build. This is not board identification,
  firmware authentication or a physical update/rollback test.
- Startup recovery checkpoint: vault mock tests verify bounded driver/task
  retries and preservation of the boot record; Zigbee startup policy tests
  verify no formation on resume and no unsolicited formation authorization.
  Both C5 firmware profiles linked, and the flash-plan checks passed:
  2,268,816 / 2,614,624 bytes image size and 156,492 / 185,056 bytes
  static HP SRAM. Actual SDK startup failure signaling and recovery require
  the board. Root Rust (12), extended Rust (38), Python (12) and migration
  (3) tests passed again; the Node suite remains 31 passed / 6 sandbox-blocked.
- Hidden input checkpoint: actual transport-independent C reader tests cover
  CRLF, editing, Ctrl-C/EOF, overlong/invalid input, multiline and continuous
  paste, idle/total timeout and wiping. USB helper tests verify cancellation
  before submission (15 Python tests total). Both C5 images compiled and
  passed the flash-plan guard: 2,270,080 / 2,615,888 bytes image size and
  156,492 / 185,056 bytes static HP SRAM. Actual USB driver behavior, terminal
  echo settings, disconnects and reconnects require first-board validation.
- Inventory verification checkpoint: six migration tests including foreign,
  incomplete, unconfirmed and insufficient capability evidence, and a checked
  synthetic candidate accepted by the actual firmware parser. Zigbee mock
  tests verify read-only profile probes, stable identity, no write or writer
  takeover and profile consistency. Both C5 images compiled and passed the
  flash-plan guard: 2,272,028 / 2,618,026 bytes image size and 156,492 /
  185,056 bytes static HP SRAM. Root Rust (12), extended Rust (38), Python
  (15) and vault tests also passed. Real SDK readback, controller/network
  identity tokens and BILRESA event semantics remain physical gates.
- Physical results: none. No board, Pi, gateway or pairings were changed.

Reference documentation:

- [Waveshare C5 kit variants](https://docs.waveshare.com/ESP32-C5-WIFI6-KIT)
- [BerryBase N32R8-U board specifications](https://www.berrybase.de/detail/01a0f32c797a7352b47667c2fc9150e5)
- [ESP32-C5 radio coexistence](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c5/api-guides/coexist.html)
- [ESP Zigbee SDK 1.x on C5](https://docs.espressif.com/projects/esp-zigbee-sdk/en/release-v1.0/esp32c5/developing.html)
- [Zigbee SDK release notes](https://github.com/espressif/esp-zigbee-sdk/blob/main/RELEASE_NOTES.md)
- [Matter Core 1.3 specification (revocation §6.2.4 and §11.23.8)](https://csa-iot.org/wp-content/uploads/2024/05/matter-1-3-core-specification.pdf)
- [ESP Matter controller example](https://github.com/espressif/esp-matter/tree/main/examples/controller)
