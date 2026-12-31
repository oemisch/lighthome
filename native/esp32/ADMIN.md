# ESP maintenance over the LAN

The maintenance client uses Node.js 22.13+ and a device-specific key. It opens
one TLS 1.2 connection per request to TCP port 8444 on the ESP's IPv4 address.
The only permitted suite is `PSK-AES128-GCM-SHA256`. Both peers prove possession
of the key. Anyone with that key can install firmware. Keep the port local,
disable TLS debug and key logging, and keep the key off shared or synced drives.

The board needs the OTA partition layout, rollback-capable bootloader and
maintenance firmware before the first network update. A factory-only deployment
requires a USB migration. Enroll a fresh random 32-byte key once using the
USB-only `admin-provision` hidden input while Wi-Fi is ready. Feed its lowercase
hex encoding directly to that prompt from a trusted local provisioning tool.
Keep the original **binary** 32 bytes on the maintenance host in a private
directory outside Git. The file must have a single link, be owned by the
invoking account and have mode 0600 or 0400. Never pass the key as a CLI
argument or paste it into a log.

## Local and SSH access

From the repository root on the trusted host, run
`node native/esp32/admin.mjs HOST KEYFILE COMMAND [arguments]`.
For remote administration, use SSH to that host and run the same client there.
The ESP runs without the host between maintenance operations. The board does
not offer an SSH shell. For example, with a preconfigured SSH host alias,
substitute the actual local IPv4 address and paths.

```sh
ssh trusted-mac 'cd ~/Dev/lighthome && node native/esp32/admin.mjs 192.0.2.10 ~/.private/board.key status'
```

Each successful command prints one JSON record. Errors exit nonzero. After any
lost response, read `status` and `config` before deciding whether to retry.
A disconnect during a write can occur after the board committed the change.

## Zigbee admission on a saved coordinator

These commands use the same authenticated client and current configuration
revision. They do not form a replacement network, reset a device, edit a
lamp role or change Matter pairings.

1. Read `zigbee-status REV`. Record the controller masks, stop routing and
   verify `running=false` before resume, inventory, open or probe. If the coordinator has not started, only use
   `zigbee-resume REV` to restore an existing network. Poll status for
   `ready=true`, a channel in 11–26 and zero failure. A successful start
   request alone does not establish readiness. A missing saved network
   needs local investigation.
2. For an authorized migration, run `zigbee-inventory REV`
   to check for pending plans, active watches or ambiguous prior joins.
3. With the spare device ready and admission authorized, run
   `zigbee-open REV` once. The SDK limits admission to 60 seconds. A second
   request cannot extend an open window. Poll `zigbee-status REV` and run
   `zigbee-close REV` as soon as the device announces itself. Check for zero
   remaining milliseconds. If a response is lost, check status before acting.
4. Only `one` indicates one announcement with a consistent address mapping.
   A previously joined device can announce itself again. Treat `none`,
   `empty`, `unresolved` and `ambiguous` as insufficient evidence. No result
   proves physical identity, endpoint support or successful lamp control.
   The result is volatile and tied to the opening revision.
5. Compare the inventory again after closing admission.
   Run `zigbee-probe REV` on the same boot. It accepts a closed window with one resolved device,
   examines all application endpoints and requires one switchable target.
   The SDK reads attributes to verify the profile. No lamp writes, topology
   changes or automatic role assignment occur. The CLI shows the endpoint
   and profile. The authenticated client also returns the network and probe
   evidence in memory for the migration parser. Keep those identifiers private.
6. After success or failure, verify the revision, resume the previously
   running controller with `resume REV` and confirm masks recover. If the
   connection drops, allow the bounded probe to finish and check status
   before retrying. Review the physical mapping before planning a change.

### Migration adapter contract

The Node `administer` API returns `network` (coordinator and extended PAN)
and `previousJoin` (IEEE string or null) from `zigbee-inventory`. Compare the
revision and complete topology with the private session before admission.
After closing, require an unchanged network and a new unique announcement.
`zigbee-probe` returns the same `network` plus `lamp` with its IEEE peer,
endpoint and verified profile. Pass those values to the session validator
only after checking the new announcement matches the probed peer. Neither
command records a mapping. The CLI omits hardware identifiers by default.
The existing USB assistant remains available.

## Provisioning a bridge identity

This one-time maintenance operation requires a manufacturer-provided accessory
identity. The controller's credentials, Apple Home sharing codes and loopback
certificates cannot substitute for it. Never pipe a raw setup code to the
client. Keep factory material out of files, logs, arguments and source control.

1. Check `bridge-identity REV` over the authenticated client. The response
   reports `empty`, `stored` or `unavailable`. Only `empty` permits installation.
   If a record exists or cannot be read, preserve it for diagnosis.
2. With the factory source available, verify the firmware is confirmed and
   stop routing during a maintenance window. Establish the current boot's
   physically verified UTC lease via the USB console as for Matter pairing.
   The lease lasts 20 minutes. Verify Wi-Fi access to the DCL and check
   `bridge-identity REV` again. Require `eligible` to be true.
3. Use the trusted provisioning tool's binary stdout pipe as stdin for
   `bridge-import REV`. The client checks eligibility over a separate TLS
   connection before reading the pipe. The device checks the revision,
   exclusive maintenance lease, empty identity and fabric storage, clock,
   key correspondence, trust chain, revocation and signed declaration.
   Import cannot overwrite an existing identity. The reply confirms encrypted
   storage and readback. A lost reply can follow a successful write, so read
   `bridge-identity REV` before deciding how to proceed.
4. Resume the saved route separately with `resume REV`. Import never starts
   routing, changes the topology or opens a commissioning window. Confirm
   normal controller operation even if provisioning failed.

The binary factory record is at most 3072 bytes. All integer fields and
two-byte length prefixes are little-endian. In order, supply the four ASCII
bytes `LHAI`, version 1 as a 16-bit integer, length-prefixed serial number,
vendor and product (1–32 bytes each), the 32-byte DAC private key, 16-bit
discriminator, 32-bit iteration count, 97-byte SPAKE2+ verifier, then
length-prefixed salt (16–32 bytes), DAC and PAI (DER, up to 600 bytes each)
and certification declaration (up to 1024 bytes). No trailing fields are
accepted. Use only a trusted local network and maintenance host. The TLS
PSK suite does not provide forward secrecy.

## First bridge commissioning

The following commands require the current decimal configuration revision.
They never transmit a setup code. Use the existing authenticated host client.
A board without an accessory identity or enabled direct Zigbee endpoints
stays inactive. A gateway-only topology cannot open a window.

1. Read `status`, then `bridge-status REV`. Wait for confirmed firmware and
   the `ready` phase. This means the identity passed local checks and the
   bridge store is empty. The Zigbee baseline is checked on request.
2. Run `bridge-open REV` once. The response `queued` acknowledges the request.
   Poll `bridge-status REV` until `open` before using the commissioning app.
   Preparation must finish within 15 seconds. The 180-second window starts
   only after the network, store and direct device checks pass.
3. To cancel a queued request, preparation or an unused first window, run
   `bridge-close REV` and check status again. The response `closing` is a
   request. A commissioning transaction already under the Matter fail-safe
   takes precedence. Closing cannot remove a fabric or interrupt a later
   administrator's pairing window.
4. During `joining`, wait for the Matter transaction to settle. `active`
   indicates a running bridge with a fabric, closed window and disarmed
   fail-safe. Verify discovery, control and reports in the commissioning app
   and repeat after a normal restart before accepting the installation.

`starting` includes network recovery. A stopped route loses any pending
request. An unused window that expires requires a new explicit request.
After a lost response check status before retrying. For `failed` inspect
the numeric bridge result in `radio`. Preserve the existing store and
pairings for diagnosis.

## Configuration

1. Read `status`. Record the current revision, slot, lamp freshness mask and
   wheel subscription mask. Bit zero denotes the first configured slot. Wait
   until the running firmware is confirmed before changing configuration.
2. Read `config` privately. Edit only its `topology` object in a local file.
   Preserve unaffected roles, device identities, groups and the color curve.
3. Run `plan REV FILE` with that exact decimal revision. The client compacts
   the JSON and verifies the returned revision and SHA-256 digest. Check
   `changed`, lamp and wheel counts, `diff.colorProfile` and the candidate
   itself. If unchanged, finish here. A fresh plan supersedes the last one.
4. Run `stop` and poll `status` until `running` is false. Within the plan
   window run `apply REV HEX` with the reviewed digest. Read `config` again
   to verify the exact topology and new revision.
5. Run `rebind NEW_REV` to bind the saved boot record. Run `restart`
   separately to reboot. Verify the revision, expected masks and a physical
   wheel interaction after recovery.

## Firmware

1. Run automated tests and review the intended OTA application binary.
   `stage FILE` transfers just that binary to the inactive slot. Compare
   the returned digest with the intended build's SHA-256. Staging leaves
   the current firmware selected.
2. Run `stop`, then wait for `status` to show `running` false. Run
   `activate HEX` using the staged digest. This selects the image and reboots.
   A restart between staging and activation requires staging again.
3. Check `status` for the expected new slot, `pending` true, the original
   configuration revision, running controller and all expected device masks.
   Verify the controls. Run `confirm` only after a healthy boot and check
   that `pending` clears. A pending image is subject to bootloader rollback
   on reset. Keep USB recovery available during initial migration.

The SHA-256 digest binds the reviewed bytes to the operation. It supplies
no independent publisher signature. Only stage trusted local builds.

The confirmation window lasts four minutes from admin startup. If no
authenticated confirmation arrives, the trial reboots and the rollback
bootloader returns to the previous working application. Check the slot
again after an ambiguous response. Do not write to the active slot.

## Wheel responsiveness

Run `timings` to see per-transport counts, latest, mean and maximum
milliseconds since the oldest received event in a merged brightness burst.
Dispatch measures the start of the transport operation. Ack measures its
successful return. Readback measures the confirmed target. Failed counts
unsuccessful commands or confirmations. These RAM counters reset at boot.
They exclude wheel-to-controller radio delay and visible light transitions.

Use `radio` for the latest 96 numeric events. Each row gives boot-relative
milliseconds, event name and two numeric fields. A case_status event
records the received general and secure-channel status codes, which are
diagnostic hints only. A `case_wait` event records the advertised minimum
in milliseconds (-1 when unavailable) and the selected wait before the
lane's ordinary retry backoff. Use `resume REV` to restart the saved, authorized
routes on the current Wi-Fi after a deliberate stop without rebooting.

A burst can contain multiple acknowledged writes and one final readback.
After each acknowledged wheel level, the worker accepts a new level for
up to 350 ms before reading back. It never advances the sample timestamp on
an acknowledgement. A stale baseline, a button press, and a diagnostic
trial cannot use that fast path. Interpret counts accordingly.

## Zigbee steering devices (maintenance preview)

Use the migration assistant after the physical gates. No household migration
or firmware activation is implied. Only the authenticated PSK listener exposes
the following new operations. Existing mobile and PSK Zigbee commands 19–24
are unchanged. Stop routing first and use a confirmed image with a saved,
ready coordinator. All operations require the exact configuration revision,
exclusive maintenance, Wi-Fi and no competing configuration plan.

- `binding-support REV` (28) checks readiness and reports protocol version 1.
  `groupBind=false` means the pinned SDK does not support assigning a new
  group destination to a sender. It still permits adding a lamp to a verified
  existing sender group.
- `zigbee-source REV` (25) inspects the last unique, closed admission on
  this revision. It accepts a single HA/ZLL On/Off client endpoint and
  rejects switchable servers. The slot is volatile. Keep battery devices awake.
  Source mask bits 1, 2 and 4 indicate On/Off, Level and Color clients.
  The probe cannot establish model, actual commands or the sender's group.
- Programmatic `administer` calls `binding-plan` (26) and `binding-apply`
  (27) take the revision and the same structured step in memory. A plan
  performs discovery and validation without writing a binding. Review the
  digest and target. Apply consumes a matching single-use plan within 120 s.
  Both re-probe the source. Rust checks the active direct output and requested
  capabilities before the radio issues a single additive operation. No automatic
  removal of an existing binding, factory reset, topology edit or reboot.
- The 40-byte request body uses network byte order. It contains coordinator,
  extended PAN, source IEEE (8 bytes each), source endpoint (1), target IEEE
  (8), target endpoint (1), group and cluster (2 each), desired mask and
  source kind (1 each, switch 1 or motion 2). Cluster 4 adds the target to a
  confirmed fixed group. Clusters 6, 8 and 768 request direct ZDO binding
  with group zero. The normal header carries the body size and SHA-256 digest.
- An acknowledged command confirms only the SDK response. The binding lives
  on the Zigbee device. Group membership lives on the target. An ambiguous
  write requires independent inspection. Never assume a reset or a topology
  rollback will undo a partial batch. Do not retry blindly. Restore routing,
  verify masks and test intended and unintended devices, timed off, sleep,
  repeated events, controller outage and restart before accepting the result.

## Live Zigbee power check

Use `zigbee-power REV LAMP_ID read` for a fresh managed snapshot. Use
`off` or `on` in place of `read` for a physical test of an enabled direct
output. Keep routing running. This does not open admission, edit wheel
targets or require a Matter accessory identity. Writes require confirmed
firmware. Use a read after an ambiguous response before considering a retry.

The authenticated client resolves the logical ID from the same revision.
Opcode 29 carries an 11-byte hashed payload with slot (1), big-endian
IEEE (8), endpoint (1) and operation (0 off, 1 on, 2 read). The automatic
controller checks its revision and readiness. The existing managed bridge
path checks the exact endpoint and address. A write requires a confirmed
ticket and matching readback. The response includes the request digest.

## Motion diagnostics

The authenticated programmatic command `zigbee-motion` (30) takes the
current revision and an object with the same network, source and target
as a binding step plus a mode. The binary payload uses the first 34 bytes
of a binding frame followed by mode 0 (read), 1 (observe), or 2 (table).
Run with routing active and admission closed.

- `observe` starts a ten-minute RAM observation for that sender. `read`
  returns the accumulated count, group, ambiguity flag and last timed
  command's control byte and duration in tenths of a second. Only matching
  secured commands delivered to the coordinator can be counted. A zero
  count cannot rule out messages sent directly to another device.
- `table` queries the awake sender's binding table across all pages.
  Count covers On/Off entries for that source endpoint. Direct indicates
  the exact requested target. A table entry cannot prove actual delivery.

These commands never change a binding or group. Verify the destination
against repeated real motion events before considering a group operation.

## Native Apple Home bridge

Build with `./build-local.sh --homekit-ota`. This optional ESP32-C5 profile
uses the pinned Espressif HomeKit SDK for personal use. The initial build
needs GitHub and the Espressif component registry. The normal OTA profile
does not run HAP. Use only the application image with the OTA procedure
above. Keep the known-good image and the existing partition table.

After confirming the firmware, run `homekit-status REV`. Only `empty` allows
initial setup. Use `homekit-setup REV` on a trusted interactive terminal.
On the Mac press Return at the hidden prompt. A separate local window
shows a random code and a scannable QR image. Keep the window open until
pairing finishes. The setup code cannot be retrieved from the ESP. The client sends a verifier, salt and setup ID over the authenticated
maintenance channel. Keep the code private and use it in Apple Home.
The USB console also supports `homekit-setup` with hidden input. Neither
interface accepts a code argument. Never send a code to logs or chat.

Wait for `online` and check Bonjour using `python3 homekit/discovery.py`.
The launcher checks the advertised bridge category and pairing flag. In
Apple Home choose Add Accessory and scan the QR code. Manual entry is also
available under More Options. This experimental bridge is uncertified.
Check that `paired` becomes true. A lost response requires another status
check. There is no overwrite or reset command. A storage error disables
HomeKit control. Investigate it before making further changes.

## Apple Home visibility

Open `homekit/Geräte.command` on a configured Mac. The selection applies to
this bridge only. Original accessories in Apple Home keep their existing
pairings. Hiding an accessory can remove its Apple Home room and automation
assignments for the bridged copy.

Only enabled direct Zigbee lights and outlets with `appleHome: true` in the
lamp record are exposed. Omission defaults to false, including new devices.
The controller does not have a reliable Apple Home inventory. All Matter and
TRÅDFRI peers are excluded, even when absent from Apple Home. A device name
never determines eligibility. Lights support power and brightness. Outlets
report power and mirror it for in-use. No sensor exposure is provided.

Use `homekit-list` for the revision and eligibility. Use
`homekit-plan REV DEVICE on|off` to prepare a change for one lamp ID.
Check `diff.appleHome`, the device counts, the digest and `diff.colorProfile`.
Follow configuration steps 4 and 5 above only for a changed plan.
The bridge rebuilds its list on restart and keeps the existing HomeKit
pairing and serial-based accessory IDs. After confirming a trial image with
no selected outputs, the server allows two minutes for migration before
publishing an empty list. Ordinary restarts have no migration delay.
Older firmware that rejects the new field needs a compatible topology before
a downgrade. The HomeKit storage key is independent of the Matter bridge.

The low-priority server consumes observations every 250 ms. Requests may
return busy during an active wheel turn. A successful write means accepted
for dispatch. The device report reconciles actual state. Test on/off, dimming,
external updates and reboot. Compare wheel dispatch, acknowledgement,
readback and failures over equivalent physical runs with and without HomeKit
traffic. Confirm lamp and wheel masks and configuration after each restart.

The status response reports byte counts for total PSRAM, free PSRAM,
free internal 8-bit memory and its largest contiguous block. These are
snapshots during an admin connection. The HomeKit build puts HAP data,
mDNS and the monitoring stack in PSRAM. HAP HTTP and provisioning retain
internal stacks for NVS operations. The startup task releases its stack
after creating the service. Run `./test-homekit-setup.sh` after installing
the SDK to check the verifier and the HAP callbacks on the host.

Unpaired discovery expires after ten minutes. If status shows `expired`,
run `homekit-open REV` to advertise again with the same code. The Mac
launcher `homekit/Einrichten.command` handles this when reopened.

### Router and polling diagnostics

The programmatic `zigbee-motion` mode `router` (3) reads the selected active
lamp's neighbor table with paginated ZDO management requests. Only the
entry count, sender relationship and link quality, and coordinator link
quality are returned. Relationship 1 means child. A value of -1 indicates
absence from a complete table. An unsuccessful read proves nothing about
membership. An entry does not establish a working binding.

Periodic managed observations retry a missing attribute read once per
cycle within the original freshness limit. Probes, commands and write
confirmation are excluded. The `zb_cycles` reports count completed or
failed cycles after any retry, not individual radio attempts.

For a sender listed as a child of the target, `child-table` (4) requests
the sender's binding table through the router-resolved short address.
The router must confirm the same child identity before and after the
request. Local address conflicts, incomplete pages and changed networks
invalidate the evidence. The entire operation shares a 15-second deadline.
A timeout can also mean the sender is asleep. This read path cannot grant
permission to add a binding or change a group.

### Reproduce a motion reception test through a router

Use the same validated network, sender, lamp and revision throughout.
With a confirmed child relationship, run `child-observe` (5) to open
a ten-minute passive window. Run `child-read` (6) to recheck the parent
mapping before returning counters. Missing or changed mappings, conflicting
local identities and expired windows fail closed. Restart observation after
a change. No binding, admission or group changes are made.

1. Read the selected lamp's power and sample the counters. `control`
   counts APS indications attributed to the lamp, including management
   traffic if exposed by the stack. It is not a motion signal.
2. While the sensor is awake, optionally use `child-table` to verify its
   binding separately. Record a fresh baseline after all wake activity.
3. Leave the dark room empty for at least two minutes, then walk past
   the sensor once without pressing a button. Sample again and record
   the actual lamp state. Repeat after the sensor's cooldown.
4. Compare `received` (APS indications attributed to the selected child),
   `onoff` (matching On/Off endpoint and profile) and `hints` (timed-command shapes, including duplicates). The
   `flagged` counter records how many sender indications set the SDK's
   one-bit security flag. These counters are diagnostic only. The
   separate `count` (accepted
   timed commands with consecutive duplicate sequence numbers suppressed) requires explicit security status values. The pinned
   ESP Zigbee 1.6.8 wrapper only supplies a bit, so this stricter count
   stays zero on that version. Do not bind or actuate from hints.
   Counters saturate at 65535. No payloads or addresses are logged.
   Only repeated timed commands with consistent destinations support
   a routing decision. Zero deliveries cannot distinguish an idle sender
   from traffic delivered exclusively to another recipient.

### Additional motion receiver on the coordinator

Gateway endpoint 2 has a local On/Off server. It has no forwarding rule,
so registering the receiver cannot duplicate an existing lamp command.
Keep routing active and joining closed. Use the same reviewed revision,
network, source, lamp and `mode: "child-table"` for both programmatic calls.

1. `motion-sink-plan` (34) queries the awake sender through its parent.
   Inspect the digest and require exactly one On/Off entry for the source
   endpoint, directed to the selected enabled lamp and no gateway entry.
2. `motion-sink-apply` (35) rechecks the parent and consumes the matching
   RAM plan within 12 seconds. It sends one additive Bind_req to the
   sender for cluster 6, using the local IEEE and endpoint 2. Compare the
   returned digest to the plan. Never automatically repeat a write.
3. Even after an acknowledgement or timeout, verify both `direct` and
   `sink` with a separate `zigbee-motion` child-table read. Use the passive
   observation procedure above. No unbind or group change is performed.
   A routing decision still requires confirmed, attributable motion traffic.

### Inspect group traffic before endpoint delivery

Use `zigbee-motion` with `air-observe` (7), then poll `air-read` (8)
using the same sender, parent lamp and revision. This opens a ten-minute
RAM diagnostic on the existing channel with normal radio filtering.
Start only with the child relationship verified. Each read confirms that
relationship again. A new observation resets the window.

The callback passes every packet on to the SDK. It buffers up to eight
candidate frames from the selected short address and one control frame
from the selected lamp. The coordinator uses its current network key
locally with mbedTLS CCM to authenticate standard Zigbee network data.
No key, packet payload or device address goes into the diagnostic reply.
Only short-address, PAN-compressed frames from the selected sender or
its parent are supported. Source-routed or APS-secured payloads are not
interpreted as motion.

Compare the following counters during a quiet interval and a controlled
walk after the cooldown. Poll regularly to avoid dropping candidates.

- `controls` counts lamp frames. `verified` counts authenticated lamp samples.
- `frames` counts sender candidates, `valid` authenticated sender frames
  and `dropped` buffer overflows.
- `count` counts matching timed commands after consecutive duplicate
  suppression. `group` is zero for a non-group destination, absent commands
  or conflicting destinations. `ctrl` and `ontime` are the last control
  byte and requested duration in tenths of a second.

This is diagnostic evidence only. A network key is shared, so the counters
alone cannot authorize actuation. Confirm repeatability, check for conflicts
and verify the target independently before changing group membership.

Use `air-header` (9) after `air-read` to inspect the most recent authenticated
protocol header, preferring On/Off frames during the window. Destination
classes 0, 1 and 2 mean coordinator, other unicast and broadcast. The
group is the little-endian APS group field decoded as a number, including
zero if transmitted. Only group delivery mode identifies a group. No
command arguments or raw addresses are returned.

### Optional local motion for group zero

Only after observing a matching group-addressed On With Timed Off command
to group zero, add a field like `"motionGroupZero":{"ieee":"0000000000000002","endpoint":1,"timeoutSeconds":180}`
to the direct Zigbee lamp in a reviewed topology. Use the sender IEEE and
endpoint. Follow the normal plan, apply, rebind and restart procedure.
Remove the field using the same procedure before reverting to older software.

One rule is supported. It requires the enabled lamp to be the sender's
parent router. The managed bridge refreshes the child mapping and requires
authenticated forwarding by that router after a lamp counter baseline.
Only fresh, unambiguous timed commands with control byte zero qualify.
Network authentication is shared and does not prove individual identity.
No binding or group membership changes. While active, only matching
`air-read` and `air-header` diagnostics are available for this receiver.

The timeout is 30–3600 seconds. Motion extends the local timer. A lamp
already on at first motion stays under manual control. Manual off cancels
the timer when observed. Restart clears timers without switching the lamp.

## Scoped phone power test build

Only `./build-local.sh --dev --phone-power-lab` includes the owner operations
and phone route. It has a separate output directory. No build command
installs it. The regular HomeKit build retains read-only phone access.

The existing authenticated owner channel on 8444 supports these operations
in the test build. The phone listener cannot grant or revoke permissions.

* `phone-power-grant REV ACCESS_ID DEVICE` (36) binds one exact client
  certificate SHA-256 fingerprint, current revision and direct enabled
  Zigbee lamp or outlet already projected by Rust. Verify the public
  access ID with the intended phone through a trusted channel. The ID
  alone does not grant access. The sealed record also binds the phone
  profile, IEEE address, slot, endpoint and profile. An identical request
  is idempotent. Revoke before changing any part of the grant.
* `phone-power-revoke` (37) clears the grant, including when routing is
  stopped. It does not remove a phone identity or change a pairing. On a
  failed revoke, retry and verify success. A failed storage operation
  cannot establish durable revocation across power loss.

Only the persistent 8445 listener in this build registers POST /v1/power.
The mutual TLS connection supplies the client fingerprint. A valid clock,
matching socket, configured owner grant, confirmed firmware, matching
live revision and current Rust projection are required. GET /v1/config
then includes powerTargets with the one eligible role ID. The client
sends text/plain with exactly DEVICE/REV/0 or DEVICE/REV/1. IDs start
with a lowercase letter, followed by lowercase letters, digits or hyphens
up to a total of 40 bytes. Revisions are canonical unsigned decimal.
Bodies are at most 63 bytes and the receive budget is two seconds.

HTTP 202 means the existing managed route accepted the absolute command.
Only an independent observation can confirm physical state. A stale
scope returns 409, malformed input 400, an unverified session 403 or
a TLS failure, and unavailable dispatch 503. Recheck the inventory
after a failure. Do not retry commands automatically. Issuing a new
client certificate does not transfer a grant.

The opt-in worker uses a 16 KiB internal stack to read NVS. Hardware
acceptance must measure internal RAM, command latency, wheel priority
under a slow peer and actual lamp feedback. The owner command is an
operator interface. A consumer owner approval screen is still pending.
