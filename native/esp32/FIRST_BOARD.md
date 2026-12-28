# First ESP32-C5 board acceptance plan

**Scope:** the new Waveshare board and isolated test devices only. Leave the
running Raspberry Pi, TRÅDFRI gateway, existing Matter fabrics and household
pairings unchanged. The external lab controller is a fallback for first-time commissioning, not
for ordinary operation of the candidate. Keep the existing Thread border
router running; this firmware uses Wi-Fi/IPv6 plus native Zigbee, not a second
native Thread network on the single C5 radio.

Record actual outcomes locally outside Git. A compiled binary or simulated
test is not a hardware result. Do not record setup codes, Wi-Fi passwords,
fabric keys, serial logs with secrets or household-specific identifiers in Git.

## 1. Flash and identify the board

- [ ] Confirm the Waveshare ESP32-C5-WIFI6-KIT-N32R8-U (SKU 34455) and fit its
  external dual-band antenna before radio tests. With a USB data cable on
  the native USB port, identify the serial device and check for 32 MiB flash
  using the SDK's read-only board/flash identification. Disconnect unrelated
  USB serial boards. The firmware console uses native USB Serial/JTAG.
- [ ] Build at the repository root with `native/esp32/build-local.sh`.
  Verify the firmware binary, ELF and partition table in
  `native/esp32/build/firmware/`. The build runs `verify-flash-plan.py` to
  confirm the expected C5 image headers, exact storage partition offsets,
  write regions and artifact SHA-256 digests. You can repeat this check offline:
  `python3 native/esp32/verify-flash-plan.py native/esp32/build/firmware`.
  This is not an authenticity check or live board inspection. No flash
  command is part of the build.
- [ ] Activate the project ESP-IDF environment
  (`IDF_TOOLS_PATH="$PWD/target/esp32-toolchain/idf-tools"`, export it,
  then source `target/esp32-toolchain/esp-idf/export.sh`).
  In `native/esp32`, use the **verified new board's** port:

  ```sh
  idf.py -B build/firmware -p /dev/cu.usbmodemXXXX flash monitor
  ```

  This writes the current partition table and firmware to the ESP only.
  Do not use `erase_flash`; do not run it against an existing controller.
- [ ] Confirm `rules_self_test=0`, `status` reports 8 MiB of PSRAM, and
  `boot-status` shows no armed record. `matter-status` should show stopped;
  `zigbee-status` should report `zigbee_started=0 network_ready=0`.
  Fresh boards must not create a network or open joining on boot.
  ESP-IDF may warn that the physical flash is larger than the image header
  and continue using the bench image's configured 16 MiB capacity.
- [ ] Note initial internal free heap and largest contiguous block, total/free
  PSRAM, and firmware version. Observe for unexpected boot loops or watchdogs.

**Gate:** correct target/flash/PSRAM, clean boot, no unsolicited network start.

## 2. Direct Zigbee (no TRÅDFRI hub)

- [ ] Run `zigbee-start`; wait for coordinator ready with joining closed.
  `zigbee-status` should report `stack_running=1 network_ready=1 startup_failure=0`.
- [ ] Open `zigbee-join` only for a spare, deliberately unpaired test lamp,
  close after pairing with `zigbee-close`; identify its endpoint and IEEE ID.
- [ ] Follow the read/on/off/white-level watch tests in README. Confirm safe
  readback on an intentionally mismatched or disconnected lamp.
- [ ] Stop watch, reboot board, explicitly `zigbee-start`; verify network
  identity and the lamp persist without re-pairing. Check joining remains closed.

**Gate:** complete reads and confirmed writes, no automatic re-pairing.

## 3. Matter via the external Thread border router

- [ ] Using a spare already-networked test Matter lamp/remote or an explicitly
  opened lab multi-admin window, commission a separate lab fabric on the
  Mac according to README. Do not copy the live Pi identity.
- [ ] `wifi-start 5g` (hidden prompts); verify link-local/routable IPv6 using
  `wifi-status` and `matter-net-test`. If the AP cannot offer 5 GHz, record
  which band is used. Keep the Mac lab controller offline when handing off
  that identity via the USB helper.
- [ ] Read and control one test lamp using the bench CASE commands, confirm
  actual lamp state. Watch BILRESA events for each of the three positions;
  check that priming history does not actuate any device.
- [ ] With `config-plan` / `config-apply EXPECTED_REVISION SHA256`, install a
  synthetic-to-lab mapping using real test IDs. Verify an expired plan and a
  replaced plan's digest cannot apply; inspect the unchanged revision before
  replanning. First include optional IPv6
  hints. Start managed mode separately; verify fresh lamp and subscribed
  wheel masks in `matter-status`, `mDNS socket_joined=1` and Zigbee status.
- [ ] Repeat using a topology without the Matter address hints. Reconnect
  and test control. If discovered addresses are wrong or no response arrives,
  check multicast, Thread border-router service proxying and IPv6 routing;
  retain explicit address hints until automatic discovery is verified.
- [ ] Disconnect/reconnect Wi-Fi at the test AP. Power-cycle a test lamp
  (and wake a battery remote when appropriate). Observe a fresh subscription
  and no historical input replay. Verify correct CASE identity and new
  commands after reconnection.

**Gate:** operational discovery and CASE authenticated control, not just
a socket join or a successful DNS answer.

## 4. Cross-protocol load and groups

- [ ] Two distinct BILRESA remotes with independent positions, a shared lamp
  group, a power-only outlet, and a mixed Zigbee/Matter group.
- [ ] Confirm group toggles: any member on means all off; all off means all
  on; missing/unknown members must not be blindly toggled.
- [ ] Exercise bursts/rapid direction changes, overlapping remotes, and
  external lamp dimming. Verify no wrong-target commands or stale replay.
  Mixed-protocol groups cannot be transactional; record any partial delivery.
- [ ] Compare 5 GHz vs 2.4 GHz Wi-Fi with Zigbee active. Record responsiveness,
  packet/command failures, actual status and heap before/after repeated
  turns and re-subscriptions.
- [ ] Repeat for at least an hour; check minimum free/contiguous internal heap,
  free PSRAM, reported task stack watermark on stop, and unexpected resets.
  Increase device count gradually: 16 lamps, eight wheels and 24 Matter nodes
  are software bounds, not a demonstrated capacity.

**Gate:** household-acceptable response and no unintended commands, regressions
or unexplained resets. If one C5 is unstable, retain the Pi/gateway rather
than forcing a migration; evaluate an independent 802.15.4 radio.

## 5. Protected persistence and recovery (separate authorization)

- [ ] Review the actual board eFuse configuration and production threat model.
  The firmware never writes an eFuse. A permanent dedicated read/write
  protected HMAC_UP root requires separate explicit approval after the
  unarmed lab tests. Do not use a household or generic shared key.
- [ ] After a dedicated permitted key exists, connect lab Wi-Fi and run
  `vault-self-test` (synthetic hardware HMAC/AES-GCM round-trip, tamper
  rejection and nonce check, no persistent writes).
- [ ] Stop controller; run `boot-plan` via the secret-safe helper, inspect
  candidate, and `boot-apply REVISION PLAN_ID` separately. Confirm
  `boot-status` reports `record=1 armed=1`. No radio state should change
  when applying. Verify a replaced plan ID and an expired plan are refused;
  use the fresh revision and ID to reauthorize. Verify `boot_origin=imported` or `owned` as appropriate.
  Legacy boot records require an explicit plan and apply without changing
  any paired devices. Missing/damaged owned ledger and wrong-controller
  cases and same-revision topology replacement are tested in the host vault
  suite; do not corrupt real flash or
  erase the issuer to simulate these faults.
- [ ] Cut and restore board power. Confirm same topology revision, no
  pairing window, no new Zigbee formation, no Mac controller running,
  automatic Wi-Fi/CASE, fresh readbacks and wheel subscriptions.
- [ ] Repeat power loss with AP switched off; restore AP later. Test wake
  of remotes or lamps and successful fresh control, no old events.
  Check that bounded startup retries never form a new Zigbee network, and
  that a Zigbee failure leaves the Matter lane/console available rather than
  triggering application-level abort/reboot loops. No factory reset.
- [ ] Apply a changed topology; verify previous boot record is disarmed,
  then explicitly rebind and apply the new revision. Power-cycle once
  more. Test `boot-disable`, reboot, and verify inert startup.
- [ ] Test persistence under repeated power cuts (avoid deliberately cutting
  power while provisioning eFuses). The SDK's NVS blob commit is relied on
  for old-or-new storage; confirm no surprise startup from invalid state.
- [ ] Evaluate actual secure boot, flash encryption, debug restrictions
  and Zigbee SDK key storage before claiming a production physical-access
  security profile. The HMAC vault alone cannot defeat arbitrary firmware
  or raw-flash rollback, and does not encrypt vendor Zigbee storage.

**Gate:** successful recovery in tested outages; protection limitations
accepted explicitly. No permanent security changes are made automatically.

## 6. Owned-fabric bootstrap and isolated commissioning (experimental)

After vault authorization and the preceding synthetic tests, on the isolated
board with Wi-Fi active and controller stopped:

- [ ] Confirm `fabric-status` reports no owned fabric; run
  `fabric-create 65521` once for the separate lab fabric.
- [ ] Confirm status reports the new public node ID; repeat create and verify
  it refuses. Verify existing boot status and routing configuration unchanged.
- [ ] Power-cycle, connect lab Wi-Fi if needed, confirm same owned node ID.
  Do not erase the issuer record or try to adopt a different fabric silently.
- [ ] With spare IP-reachable accessory, verified clock and Internet access,
  follow README’s experimental `fabric-pair` steps. Enter the code only at
  the hidden prompt; ensure terminal local echo is disabled. Observe the
  `fabric-operation-status` and public peer ledger: queued is not confirmed.
- [ ] Before any genuine setup code, use `config-plan` with deliberately
  invalid non-secret input to check USB hidden-prompt behavior: Ctrl-C,
  disconnect/time-out, CRLF, overlong and multiline input. Confirm that
  rejected input is not echoed or placed in command history, the console
  returns to idle after the input quiets, and no plan is staged. For
  `fabric-pair`, cancel at the hidden prompt and verify no job or reservation
  is created. Exercise USB helper Ctrl-C synchronization;
  use the `--console-idle` fallback only after inspecting a blank ordinary
  prompt.
  A failed/uncertain result must not alter topology.
- [ ] While a spare enrollment is running, verify the console stays responsive,
  refuses conflicting controller/configuration operations and accepts
  `fabric-cancel`. Test cancellation during discovery, trust lookup and after
  the durable reservation; verify cleanup and no ID reuse. If completion won
  the race, the confirmed ledger result remains authoritative.
  Verify `fabric-inspect NODE` completes asynchronously and reports confirmed
  endpoint capabilities and actual readable lamp profiles, bound to the local
  controller ID, without changing lamp state. Check a mismatched profile does
  not report a verified readback.
- [ ] Attempt with unavailable clock/Internet, wrong setup material and
  ambiguous discovery: no confirmed peer or untrusted issuance. No test
  attestation override. Capture public failure stage and heap/stack only.
- [ ] On a successful spare enrollment, verify CASE access, then test
  interrupted enrollment/reboot and `fabric-reconcile NODE` after the
  remote fail-safe expires. Confirm IDs are never recycled.
- [ ] Optional BLE firmware: repeat with a factory-new Wi-Fi accessory and
  Thread accessory using an authorized full Active Operational Dataset and
  reachable border router. Include all required TLVs and use a 2.4 GHz
  channel present in the channel mask.
  Check BLE/Wi-Fi/Zigbee coexistence and heap margin. No on-board Thread
  border router is provided by this build.
- [ ] Independently verify the production device chain, DCL source and
  fresh CRL coverage; test URI-bound partitions and delegated signers if
  published by the issuer, and verify missing, stale or unsupported revocation
  profiles fail closed.
  Use external lab commissioning as fallback for baseline control tests.

**Gate:** real production-device attestation, pairing, restart and recovery
confirmed with spare devices; existing Pi/TRÅDFRI and pairings unchanged.

### Mobile API and SSH bridge

- [ ] Follow the [mobile pairing guide](MOBILE_PAIRING.md) on an isolated LAN.
  Verify that the board refuses a missing or unauthorized client certificate
  and that the client rejects an incorrect server identity. Check that the
  API refuses requests after the trusted time lease expires and that
  `mobile-stop` closes the listener.
- [ ] Submit a spare Matter QR from a client, poll progress and inspect the
  confirmed peer. Exercise the same path through the SSH bridge. Verify that
  setup payloads are absent from command history, logs and public API results.
  Drop the connection after submission and verify that the same recent ID
  retrieves the prior operation. Test cancellation on another spare accessory.
- [ ] Preview and apply a confirmed endpoint registration. Verify stale revisions,
  expired inspection, unsupported profiles, and a mismatched digest are
  rejected. Inspect the new topology revision before authorizing service start.
  Check free heap and stack margin with both TLS and commissioning active.

## 7. Migration go/no-go (only after all applicable gates pass)

Prepare a new topology from the existing setup without changing its live
configuration. Use the offline migration helper and preserve the original
source, mapping and the inventory snapshot outside Git. Verify Zigbee identity
with `zigbee-identify` and endpoint descriptor with `zigbee-inspect`; verify
actual attributes using `zigbee-probe SHORT ENDPOINT PROFILE` and bind the
result to `zigbee-network-identity`. Confirm no probe changes lamp state and
that disconnected/incorrect devices do not yield verified evidence. Verify
Matter capabilities with `fabric-inspect` and the confirmed `fabric-peers`
ledger. Test the offline collector with only the documented public result
lines (reject full logs and incomplete sequences). Test the inventory-checked
offline converter with current evidence
from the same controller, then inspect the revision-checked plan before applying. Gateway numeric IDs are not Zigbee IEEE IDs; inventory/pair
one lamp at a time with a deliberate rollback plan. Matter devices can
join the new isolated fabric using their supported multi-admin flow where
available; do not clone a controller identity. Start with one nonessential
room, test all controls and outages, then expand. Keep the Pi/old gateway
available until the household has verified reliability, responsiveness and
recovery over multiple days.

