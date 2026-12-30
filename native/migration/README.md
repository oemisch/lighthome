# Original TRÅDFRI gateway migration assistant (host preview)

Standalone administration adapter under `native/migration/`, per the
embedded-first ownership and integration boundary in `ARCHITECTURE.md`.
No runtime code, transport SDK, firmware, Rust rules, build path or existing
entry point changes. It delegates to the existing SDK, authenticated ESP
admin client for config, Zigbee admission, inspection and revision-checked
planning. No USB connection is needed on a provisioned Wi-Fi board. The board remains authoritative for topology and color rules.

**Physical acceptance is outstanding. Do not use this on household devices
until the embedded maintainer has passed the spare-device, radio-coexistence,
read/write, power-loss and recovery gates.** This tool does not authorize a
release or a live cutover. Coordinate a single maintenance operator and
exclude concurrent console, mobile and agent operations on the board.

## What moves

- Read-only inventory of every original gateway accessory and group using the
  existing `node-tradfri-client` library. Names, models, capabilities, group
  membership and reachability are recorded in a private local session. No
  Zigbee network keys, setup codes or raw gateway payloads are exported.
- Direct Zigbee bulbs and plugs: replace the old transport on the **existing
  role ID** after one operator-confirmed admission and capability probe. Keep
  wheel assignments, disabled roles, unaffected Matter/Zigbee roles and the
  optional raw `colorProfile` intact. Additional outputs get a unique role
  derived from their name; they are not added to wheel automations silently.
- The current ESP has 16 output slots and eight wheels. Capacity checks refuse
  a reset before enrolling an extra device when there is no free slot.
- IKEA groups are archived for review; the ESP's current topology represents
  group control through wheel target arrays, not hub-native named rooms or
  scenes. Never infer Zigbee bindings from room membership. The assistant
  handles compatible switches, dimmers and motion sensors separately. It
  does not import scenes, repeaters, blinds or unrelated peripherals. Do not shut down the old hub until every needed peripheral,
  group/scene and automation is independently accounted for.

## Usage (synthetic placeholders)

Use Node.js 22.13+ and a board already provisioned with the authenticated
[maintenance client](../esp32/ADMIN.md), saved coordinator and firmware with
`zigbee-inventory` and `zigbee-probe` (cf89b15 or compatible). Initial board
provisioning is separate. Use a
separate gateway client identity created with the existing hidden-terminal
`transport/tradfri-setup.mjs` flow. The credentials file and existing admin key
must already be private; these arguments are **paths**, not secrets. Do not
copy setup codes into documents or shell arguments.

```sh
node native/migration/assistant.mjs begin example 192.0.2.10 ~/.private/board.key ~/.private/tradfri-gateway.json
node native/migration/assistant.mjs status example
```

This queries the board config, reads gateway inventories and confirms the
board revision/topology did not change. It does not stop or change either
controller. Review the saved inventory and verify gateway IDs and names
against actual devices before touching them. Initial session and subsequent
candidates are private files under ignored `.local/tradfri-migration/example/`
(directory 0700, files 0600). The session includes household identities; do
not commit, share or publish it. Do not put credentials in the session.

### Mandatory review before the first reset

`begin` saves a private `review.json` next to the ledger. Do not edit the
ledger itself. With the gateway and all existing pairings untouched, run

```sh
node native/migration/assistant.mjs review example
```

This offline interview shows controls, gateway IDs and model/firmware. Walk
every room. Test each switch, dimmer and motion sensor against its original
targets including timed-off, dimming, color and scenes. Sleeping devices
still count. Check standalone controllers, devices hidden from Apple Home
and off-hub controls. If any are missing, stop. A hub list cannot prove
completeness. A new review replaces the draft only after validation.
For private manual editing, keep file permissions at 0600 and all original
identity fields. The following evidence is required.

- `censusComplete` must be explicitly confirmed, even for zero controls.
  Any unresolved `offHub` entries, unknown steering types, missing model,
  unverified firmware or missing assignments block the whole migration.
- `targets` lists gateway device IDs. Check each original assignment and
  `mappingConfirmed`. Only enabled supported outputs can be targets.
  Preserve disabled roles. Resolve conflicts separately before inventory.
- `direct` uses zero as a placeholder for a unicast destination. This is
  distinct from APS group delivery to address zero. The sender must support a binding per destination
  and cluster. For multiple destinations record measured free entries as
  `directCapacity`. Mask bits 1, 2 and 4 select power, level and color.
  Power is mandatory. Motion requires mask 1 and a sender issuing compatible
  On/Off commands. Occupancy-only devices require different support.
- `fixed` uses an independently observed existing Zigbee sender group.
  Verify its membership, behavior and absence of conflicts. Set
  `groupConfirmed` only with evidence. A TRÅDFRI room ID is never evidence.
  The assistant cannot sniff or assign a sender group. New group bindings
  (`group`) are blocked by the pinned ESP SDK. If the sender group can
  change on reset or cannot be verified, stop before migrating any device.
- `spareTested` attests to real tests on separate hardware matching the
  model, firmware, functions, mode and destination count. Confirm sleep,
  wake, timing, power loss, replay, operation without the controller and
  restored operation after reboot. These attestations are human evidence.
  No automated test or SDK acknowledgement is a substitute.

With the approved firmware installed and routing deliberately stopped
as described below, refresh the inventory and lock the review.

```sh
node native/migration/assistant.mjs approve example 192.0.2.10 ~/.private/board.key ~/.private/tradfri-gateway.json
```

This checks the current gateway, complete topology, revision, saved network
and binding support. It opens no join window. The private ledger stores the
absolute path of the separate gateway credentials file, never its contents.
Before each new admission the assistant rereads the hub and checks the
remaining devices and group memberships against the original snapshot. Changes to `review.json` after
approval do not alter the locked assignments. Stop on any subsequent change
in inventory or physical behavior. Legacy sessions without an approved
census cannot open admission. An unresolved legacy window can be inspected
using `recover`. Reconcile any earlier resets before creating a new session.

### One device at a time (only after the physical gates)

The current low-level inspection requires the managed controller **stopped**
and the already provisioned Zigbee coordinator ready. Stop deliberately using
the existing admin workflow and confirm the worker is idle. Leave the IKEA
hub powered; other hub devices stay paired. Do not pause or restart a live
controller automatically. Have a recovery plan, including re-pairing the
selected accessory to the original hub if necessary. A config rollback alone
cannot restore a physically removed Zigbee pairing.

Before stopping, record the running state, revision, slot and lamp/wheel masks.
Use `zigbee-status REV` to check readiness and the documented `zigbee-resume REV`
only for a saved network if necessary. Use the exact gateway ID from `status`.
Keep the same board and private key throughout the session.

```sh
node native/migration/assistant.mjs pair example 1001 192.0.2.10 ~/.private/board.key --physical-acceptance
```

The assistant checks the unchanged revision, topology and Zigbee identity,
requires typed confirmation, durably records the pending device, then opens a
bounded 60-second window using the existing firmware command. Reset only the
selected device following its model-specific instructions after the assistant explicitly announces the open window. It closes the window, rejects ambiguous, stale/duplicated or already
mapped identities, inspects the actual Zigbee endpoint and probes the profile.
Confirm the physical identity before recording the mapping. A device's hub ID
is *not* its Zigbee IEEE address; a unique announcement is not proof of the
physical identity. The operator must verify it and later test actual controls.
Nothing is applied to configuration yet. After success or failure check admission
is closed and follow ADMIN.md to restore previously running routing and verify
masks when leaving maintenance. A moved accessory may remain unreachable until
its new topology is separately applied. Do one device per batch initially.

If interrupted, do not reset another accessory or open another join window.
Check the board, wait for the bounded admission window to expire, and verify
that the last window belongs to this session. With the same stopped worker and
unchanged board topology, `recover` inspects that existing window only:

```sh
node native/migration/assistant.mjs recover example 192.0.2.10 ~/.private/board.key --physical-acceptance
```

No new admission is opened. On lost replies inspect status and config first.
An attempted open is followed by a close request even after a transport error.
A killed process or disconnected host cannot guarantee delivery. Recovery
requires a closed window. Slot and uptime checks can detect some restarts,
but the admin protocol has no unique boot or window token. Exclusive access
and the operator's same-boot confirmation are essential. An empty, ambiguous, changed or previously
observed result is refused. If the board rebooted, an intervening window was
opened, or the correct physical identity is uncertain, stop and resolve the
pairing manually with the embedded maintainer; do not guess or edit the ledger.
An abandoned `.lock` directory after a process crash can only be removed after
confirming no assistant is still running. A pending session cannot be reused
for a different device.

### Review, stage, then separately apply

```sh
node native/migration/assistant.mjs candidate example
node native/migration/assistant.mjs plan example 192.0.2.10 ~/.private/board.key
```

`candidate` constructs a credential-free draft, preserving untouched entries
and showing the outstanding count. Partial migration is supported: remaining
hub roles are unchanged; the old hub must stay on. For Wi-Fi planning stop the
worker again if necessary and ensure the saved coordinator is ready. The assistant
checks baseline, network, exact compact candidate digest, revision, counts,
`changed=true` and `diff.colorProfile=false`. The wireless plan response does
not include effective color values. Verify them independently before apply.
Never infer defaults or approve an uncertain plan. Staging never applies,
rebinds the boot record or restarts anything.

After explicit review and approval, use the existing ESP configuration apply
procedure with that exact revision and digest, verify the new revision, follow
the documented protected boot rebind procedure, and restart separately. Test
actual power/dimming/color, wheel/group control and unattended restart. Check
that joining stays closed. Do not retire the hub while any required original
roles or standalone devices remain. After each successful partial apply and physical acceptance, advance the
**same session**. This refreshes the gateway inventory, requires the exact
candidate at the next revision, preserves the original groups and coordinator,
and excludes migrated IDs even when the hub retains stale entries. Missing
or changed outstanding devices require reconciliation. A reused ID must be
reviewed manually. The ledger records applied mappings, not physical proof.

```sh
node native/migration/assistant.mjs advance example 192.0.2.10 ~/.private/board.key ~/.private/tradfri-gateway.json
node native/migration/assistant.mjs status example
```

### Restore steering before moving on

Migrate the reviewed targets of one control together when practical. Its
old link stops working when an output changes networks. Arrange temporary
manual operation first. After applying and advancing all its targets, the
assistant blocks additional outputs until the ready controls are verified.
Stop routing again for admission and binding. For a synthetic control ID 1003
use the following sequence.

```sh
node native/migration/assistant.mjs control example 1003 192.0.2.10 ~/.private/board.key --physical-acceptance
node native/migration/assistant.mjs bind example 192.0.2.10 ~/.private/board.key
```

Only reset the selected control when prompted. Keep it awake during
inspection and before each plan and write. Check the unique source and
identity on the same boot. For a fixed group independently verify the
actual sender group on this network again before `bind`. Never use the
old proximity pairing procedure on a migrated lamp. For each additive
operation the assistant shows the role, cluster, group and digest. A plan
expires after two minutes. Cancelling before a write leaves acknowledged
steps intact. Resume with `bind` on the same boot. An uncertain write is
locked for independent reconciliation. Never repeat admission, assume a
partial batch rolled back, or edit the ledger to bypass the lock.

When all steps have acknowledgements, restore routing separately. Check
every assigned and unrelated device, motion timing, wake from sleep,
controller outage, restart, routing masks and automations. With routing
running and admission closed, record the physical result.

```sh
node native/migration/assistant.mjs verify example 192.0.2.10 ~/.private/board.key
node native/migration/assistant.mjs status example
```

No command retires the hub. The review applies to this assistant, not to
separate low-level firmware maintenance tools. For legacy USB recovery
or reviewed inventories with no steering devices, substitute `SERIAL_PORT --console-idle` for
`ESP_IP ADMIN_KEYFILE` in pair, recover or plan. Use an idle serial prompt
and ESP-IDF Python with pyserial (`LIGHTHOME_PYTHON`). Recover over the same
transport used to open. Never run two clients in parallel.

## Validation / handoff

`node --test native/migration/*.test.mjs native/esp32/admin.test.mjs` exercises synthetic SDK
inventory, supported and unsupported devices, preservation of existing roles,
wheel groups and color profile, new slots, duplicate/stale identity and
capacity checks. It is not hardware evidence. The embedded maintainer owns
all `native/esp32/` consumers and may evolve the APIs; recheck the adapter
against their next agreed checkpoint before physical use. No tests here access
the real household or require credentials.

The USB adapter's synthetic contract tests can be run with
`PYTHONDONTWRITEBYTECODE=1 python3 native/migration/test_esp_usb.py`.
The Wi-Fi tests simulate lost replies, mismatched identities and stale
sessions. The admin suite separately exercises the authenticated transport.
Neither replaces spare-device testing.

### Investigate a failed motion test without opening admission

Start with the [device investigation guide](DEVICE_TESTS.md). The following
read-only check covers **lamp reachability only** while the controller runs.

```sh
node native/migration/assistant.mjs diagnose 192.0.2.10 ~/.private/board.key
```

It samples 35 seconds of ESP radio history. Slots are zero-based positions in
the current lamp configuration. Each summary counts complete and failed
observation cycles and reports the last failure and phase. A white lamp
must provide power, level and color to complete a cycle. The first interval
is discarded because it may predate the check. Missing telemetry, including
on older firmware, yields `insufficient`. The current freshness flag is
separate. Neither successful reads nor a binding acknowledgement prove
that a motion event reached a lamp. Keep physical acceptance separate.

### Observe an existing motion receiver

Use a private, owner-only JSON selection (0600, outside Git) from the
reviewed network and binding step. Synthetic example below. The revision
is the current decimal string returned by the controller.

```json
{
  "revision":"5",
  "network":["0000000000000001","0000000000000002"],
  "source":{"ieee":"0000000000000003","endpoint":1},
  "target":{"ieee":"0000000000000004","endpoint":1}
}
```

For an active `motionGroupZero` rule use the existing receiver. Otherwise
first verify the selected lamp is the parent and arm `air-observe` once
through the [authenticated admin interface](../esp32/ADMIN.md#inspect-group-traffic-before-endpoint-delivery).
The command below never arms, resets, pairs, configures or switches anything.

```sh
node native/migration/assistant.mjs observe-motion 192.0.2.10 ~/.private/board.key ~/.private/selection.json
```

It samples for about five minutes (up to 60 intervals, allowing for request
latency). Each JSON line reports ESP uptime, observed power and counter
changes since the last read. A `ready` baseline means the lamp is off,
verified lamp traffic increased and the sender was quiet for this sample.
Check cooldown independently. An inconclusive baseline ends the run.
For a new authenticated sender frame, `lastHeader` reports the SDK-independent
header retained by the firmware. It favors On/Off and can be stale.
`sameCount:false` means the frame count changed between reads.
`group:null` means no group addressing in that header. `lastTimed` is the
last accepted command metadata when the command counter increases.
These are separate observations. Never infer causality, an exact packet
match or migration acceptance from a sample. Stop with Ctrl-C when done.
