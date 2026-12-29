# Original TRÅDFRI gateway migration assistant (host preview)

Standalone administration adapter under `native/migration/`, per the
embedded-first ownership and integration boundary in `ARCHITECTURE.md`.
No runtime code, transport SDK, firmware, Rust rules, build path or existing
entry point changes. It delegates to the existing SDK, authenticated ESP
admin `config`, serial preflight/admission/probe and revision-checked config
plan helpers. The board remains authoritative for topology and color rules.

**Physical acceptance is outstanding. Do not use this on household devices
until the embedded maintainer has passed the spare-device, radio-coexistence,
read/write, power-loss and recovery gates.** This tool does not authorize a
release or a live cutover. Coordinate a single maintenance operator and
reserve the USB console; do not run it while another agent uses the board.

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
  scenes. This tool does not invent wheel bindings, import scenes, or promise
  automatic direct support for Zigbee remotes, motion sensors, repeaters,
  blinds or other unsupported peripherals. These remain visible as outstanding
  in the report. Do not shut down the old hub until every needed peripheral,
  group/scene and automation is independently accounted for.

## Usage (synthetic placeholders)

Use Node.js 22.13+ and the ESP-IDF Python environment with pyserial. Set
`LIGHTHOME_PYTHON` to that environment's Python executable if needed. Use a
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

### One device at a time (only after the physical gates)

The current low-level inspection requires the managed controller **stopped**
and the already provisioned Zigbee coordinator ready. Stop deliberately using
the existing admin workflow and confirm the worker is idle. Leave the IKEA
hub powered; other hub devices stay paired. Do not pause or restart a live
controller automatically. Have a recovery plan, including re-pairing the
selected accessory to the original hub if necessary. A config rollback alone
cannot restore a physically removed Zigbee pairing.

Inspect an idle ordinary USB console prompt, release the serial terminal, and
use the exact gateway ID in `status` (example 1001):

```sh
node native/migration/assistant.mjs pair example 1001 /dev/cu.usbmodemEXAMPLE --console-idle --physical-acceptance
```

The assistant checks the unchanged revision, topology and Zigbee identity,
requires typed confirmation, durably records the pending device, then opens a
bounded 60-second window using the existing firmware command. Reset only the
selected device following its model-specific instructions after the window
opens. It closes the window, rejects ambiguous, stale/duplicated or already
mapped identities, inspects the actual Zigbee endpoint and probes the profile.
Confirm the physical identity before recording the mapping. A device's hub ID
is *not* its Zigbee IEEE address; a unique announcement is not proof of the
physical identity. The operator must verify it and later test actual controls.
Nothing is applied to configuration yet. Repeat per selected bulb/plug.

If interrupted, do not reset another accessory or open another join window.
Check the board, wait for the bounded admission window to expire, and verify
that the last window belongs to this session. With the same stopped worker and
unchanged board topology, `recover` inspects that existing window only:

```sh
node native/migration/assistant.mjs recover example /dev/cu.usbmodemEXAMPLE --console-idle --physical-acceptance
```

No new admission is opened. An empty, ambiguous, changed or previously
observed result is refused. If the board rebooted, an intervening window was
opened, or the correct physical identity is uncertain, stop and resolve the
pairing manually with the embedded maintainer; do not guess or edit the ledger.
An abandoned `.lock` directory after a process crash can only be removed after
confirming no assistant is still running. A pending session cannot be reused
for a different device.

### Review, stage, then separately apply

```sh
node native/migration/assistant.mjs candidate example
node native/migration/assistant.mjs plan example /dev/cu.usbmodemEXAMPLE --console-idle
```

`candidate` constructs a credential-free draft, preserving untouched entries
and showing the outstanding count. Partial migration is supported: remaining
hub roles are unchanged; the old hub must stay on. The `plan` command checks
that the board still has the expected baseline and network, stages through the
existing firmware plan path, checks the exact candidate echo/digest and
`diff.colorProfile=0`, and prints effective color values and revision. It
never applies, rebinds the boot record or restarts anything. If a plan response
is ambiguous or differs, inspect/cancel it before retrying. Do not blindly
reuse a printed digest.

After explicit review and approval, use the existing ESP configuration apply
procedure with that exact revision and digest, verify the new revision, follow
the documented protected boot rebind procedure, and restart separately. Test
actual power/dimming/color, wheel/group control and unattended restart. Check
that joining stays closed. Do not retire the hub while any required original
roles or standalone devices remain. After a partial apply, begin a **new**
session from the new revision; the previous session intentionally refuses
further plans against a changed topology. Review remaining gateway records for
stale entries from the already migrated devices; do not reset them again.

## Validation / handoff

`node --test native/migration/assistant.test.mjs` exercises synthetic SDK
inventory, supported and unsupported devices, preservation of existing roles,
wheel groups and color profile, new slots, duplicate/stale identity and
capacity checks. It is not hardware evidence. The embedded maintainer owns
all `native/esp32/` consumers and may evolve the APIs; recheck the adapter
against their next agreed checkpoint before physical use. No tests here access
the real household or require credentials.

The USB adapter's synthetic contract tests can be run with
`PYTHONDONTWRITEBYTECODE=1 python3 native/migration/test_esp_usb.py`.
The ongoing authenticated Zigbee administration work remains with the
embedded maintainer. A future remote adapter can replace the USB maintenance
boundary only after it exposes equivalent revision-bound, unambiguous,
verified endpoint evidence; no new opcodes are defined here.
