# First ESP32-C5 board acceptance plan

**Scope:** the new Waveshare board and isolated test devices only. Leave the
running Raspberry Pi, TRÅDFRI gateway, existing Matter fabrics and household
pairings unchanged. The Mac is needed for first-time lab commissioning, not
for ordinary operation of the candidate. Keep the existing Thread border
router running; this firmware uses Wi-Fi/IPv6 plus native Zigbee, not a second
native Thread network on the single C5 radio.

Record actual outcomes locally outside Git. A compiled binary or simulated
test is not a hardware result. Do not record setup codes, Wi-Fi passwords,
fabric keys, serial logs with secrets or household-specific identifiers in Git.

## 1. Flash and identify the board

- [ ] Verify the actual ESP32-C5 module, flash capacity (build assumes 16 MiB),
  PSRAM (board listing says 8 MiB), USB data cable and serial device. Use the
  SDK's read-only board/flash identification before flashing. Disconnect
  unrelated USB serial boards.
- [ ] Build at the repository root with `native/esp32/build-local.sh`.
  Verify the firmware binary, ELF and partition table in
  `native/esp32/build/firmware/`. No flash command is part of the build.
- [ ] Activate the project ESP-IDF environment
  (`IDF_TOOLS_PATH="$PWD/target/esp32-toolchain/idf-tools"`, export it,
  then source `target/esp32-toolchain/esp-idf/export.sh`).
  In `native/esp32`, use the **verified new board's** port:

  ```sh
  idf.py -B build/firmware -p /dev/cu.usbmodemXXXX flash monitor
  ```

  This writes the current partition table and firmware to the ESP only.
  Do not use `erase_flash`; do not run it against an existing controller.
- [ ] Confirm `rules_self_test=0`, `status` reports the correct PSRAM, and
  `boot-status` shows no armed record. `matter-status` should show stopped.
  Fresh boards must not create a network or open joining on boot.
- [ ] Note initial internal free heap and largest contiguous block, total/free
  PSRAM, and firmware version. Observe for unexpected boot loops or watchdogs.

**Gate:** correct target/flash/PSRAM, clean boot, no unsolicited network start.

## 2. Direct Zigbee (no TRÅDFRI hub)

- [ ] Run `zigbee-start`; wait for coordinator ready with joining closed.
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
- [ ] With `config-plan` / `config-apply EXPECTED_REVISION`, install a
  synthetic-to-lab mapping using real test IDs. First include optional IPv6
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
  Increase device count gradually: 16 lamps, eight wheels and 12 Matter nodes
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
  candidate, and `boot-apply REVISION` separately. Confirm
  `boot-status` reports `record=1 armed=1`. No radio state should change
  when applying.
- [ ] Cut and restore board power. Confirm same topology revision, no
  pairing window, no new Zigbee formation, no Mac controller running,
  automatic Wi-Fi/CASE, fresh readbacks and wheel subscriptions.
- [ ] Repeat power loss with AP switched off; restore AP later. Test wake
  of remotes or lamps and successful fresh control, no old events.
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

## 6. Migration go/no-go (only after all applicable gates pass)

Prepare a new topology from the existing setup without changing its live
configuration. Gateway numeric IDs are not Zigbee IEEE IDs; inventory/pair
one lamp at a time with a deliberate rollback plan. Matter devices can
join the new isolated fabric using their supported multi-admin flow where
available; do not clone a controller identity. Start with one nonessential
room, test all controls and outages, then expand. Keep the Pi/old gateway
available until the household has verified reliability, responsiveness and
recovery over multiple days.

