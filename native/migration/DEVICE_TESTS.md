# Investigating a device without repeated physical trials

Start with [architecture](../../ARCHITECTURE.md), [migration gates](README.md)
and [ESP admin operations](../esp32/ADMIN.md). This guide grants no live permissions.

## Before asking anyone to move or press a button

1. Name one owner of the board and observation window. Check for other OTA,
   pairing or measurement work. Reuse the last known facts and existing
   logs. Record build, revision, uptime, model and firmware, endpoints,
   intended behavior and physical mode. Keep household data private.
2. Draw the expected path from input through transport, rule and output.
   Verify each independently. For a direct binding the controller may be
   outside the path. Separate a stale app tile from the lamp's actual power.
   Check mains, radio reachability, active subscriptions and the correct
   target before changing distance, power or settings.
3. For sleepy Zigbee sources check the verified router's child table.
   Absence from the coordinator's neighbors alone says little. A table
   timeout can mean sleep. A binding ACK or table entry proves neither
   where commands go nor whether the lamp acts. Preserve existing links.
4. Choose an observation point that sees the expected traffic. Prove it
   works with a known control. Test decoders with synthetic fixtures first.
   Check for stale counters, dropped frames, concurrent observers and
   expired windows. Re-arm only deliberately. Keep raw traffic, credentials
   and identifiers out of reports.
5. Specify one action, the two outcomes it distinguishes and the stop
   condition. Wait out the device cooldown yourself. Collect timestamps,
   input, destination, command, output and automatic expiry in one window.
   A chat reply is an approximate marker. Never mix a button wake, manual
   switch and walk in one trial.

## What went wrong in the E1745 investigation

| Observation or mistake | Better next step |
| --- | --- |
| Lamp polling worked but motion appeared absent | `diagnose` measures lamp reads only. Verify the parent and use [observe-motion](README.md#observe-an-existing-motion-receiver) for an armed receiver. |
| Binding reads, resets and wake attempts were used to investigate event delivery | Separate admission, association, binding and actual transmission. Inspect the on-air destination before another binding write. A child can remain attached to its lamp across a controller reboot. |
| Empty APS counters were treated as silence | Endpoint filtering can hide group traffic. SDK 1.6.8 exposes only one security bit on this path. Strict APS counts can remain zero. Compare pre-endpoint authenticated frames on the existing channel (`9870155`). |
| The first parser rejected group zero before exposing the header | Inspect addressing independently of command recognition (`b89fba5`). APS group mode with group 0 differs from unicast with a zero placeholder and from missing data. Test all three. Never add a lamp to group zero or infer a group from a room. |
| Repeated walks gave different outcomes | The [model notes](https://www.zigbee2mqtt.io/devices/E1525_E1745.html) describe around 90 seconds of dead time. Allow at least two quiet minutes for a controlled trial. This may explain some misses. The cause of each missed walk is unknown. |

The decisive observation was a group-addressed On/Off (0x0006)
On With Timed Off (0x42) command to 0x0000. A duration of 1800 is 180
seconds in tenths, independent of the sensor's cooldown. Do not generalize
this destination to other units. The opt-in [local rule](../esp32/ADMIN.md#optional-local-motion-for-group-zero)
(`f22af0d`) requires the selected lamp to forward the child's traffic.
It supports one such lamp and depends on a running ESP. It does not repair
direct operation with the controller offline. Never mark it as a tested
direct binding. A reboot clears its timer. Avoid interrupting an active lease.

## Decide from the first controlled observation

| Evidence during the window | Next check before another user action |
| --- | --- |
| No fresh verified lamp traffic | Inspect revision, power, parent, radio and receiver. Do not request movement. |
| Lamp verified, no sender candidates | Check mapping, observation coverage, mode, cooldown and placement. Silence here cannot prove a dead battery. |
| Candidates but no authenticated sender frames | Inspect supported frame format and identity. Keep authentication intact. |
| Verified frames but no decoded commands | Inspect addressing, cluster, profile, endpoint and parser rejection using synthetic tests. A retained header alone can be stale. |
| Commands but no power change | Compare direct destination or rule eligibility, forwarding, manual override, freshness and send result. Check actual power separately from ACK. |
| Lamp changes but UI disagrees | Inspect projection, subscription and duplicate accessories separately. Leave Zigbee pairing alone. |

For remotes, capture each input and each intended output independently.
Simulate an unreachable first, middle and last group member, rapid turns
and recovery without replay before requesting a live outage (`c0e96af`).
For motion, simulate duplicates, timer extension, manual on/off and stale
events. Keep device policies in Rust. Use synthetic cases in
`native/esp32/tests/motion_frame_test.c`, `native/esp32/rules/src/motion.rs`
and `native/migration/diagnose.test.mjs`.

## Stop and hand off

After an inconclusive trial, identify the missing measurement first.
Repeat only for a named new hypothesis or a defined acceptance check.
A reset, new binding, group change, restart or firmware update is a
separate intervention requiring scope, safeguards and a recovery path.
Record privately the build and revision, baseline, action and time,
counter deltas, target transition, unrelated-device checks, automated
versus physical results, remaining uncertainty and next step. Include
what the user already confirmed so the next agent can resume directly.
