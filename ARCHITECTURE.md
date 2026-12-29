# LightHome embedded-first architecture

Both maintainers agreed to the work split and first checkpoint on 2026-12-29.
Embedded development takes priority. The longer-term layering and capacity
targets remain proposals. This agreement authorizes no live changes.

## Product direction

Make the ESP32-C5 the default LightHome installation after physical acceptance.
Keep native Linux (including Raspberry Pi) a supported deployment target and
host test environment. Keep the existing Node.js admin and deployed fallback
until the native replacements pass their respective release gates. This is one
product and one rule engine, not two competing implementations.

## Agreed ownership and checkpoint

The first architecture experiment used local commit
`00654eb34066b556c391ecc37fd4aedce3ca4d43` on `esp32-embedded`. This includes
bridge network recovery and protected accessory storage. At handoff all
source changes were committed. The embedded maintainer owned the pending
edit to this document. The checkpoint passed 68 embedded Rust tests, C host
tests, the vault suite and the C5 OTA cross-build. Physical bridge acceptance
is still open. Keep the two worktrees and build outputs separate.

| Owner | Current scope | Integration responsibility |
| --- | --- | --- |
| Embedded maintainer | All of `native/esp32/`, including Rust, SDK, Wi-Fi, OTA, mobile pairing, Matter bridge, Zigbee, credentials and hardware tests | Continue current milestones independently. Review shared behavior and switch the ESP consumer only after the Linux comparison and hardware baseline. |
| Architecture maintainer | Shared capabilities, native Linux adapters and synthetic tests within the phase 2 scope | Demonstrate Linux parity and submit the changes for joint review. |
| Both maintainers | Review differences and agree on the integration commit before editing existing consumers | Resolve overlap in favor of ongoing embedded work. Recheck intervening changes against the agreed baseline. |

Keep root exports, build paths and release scripts unchanged. Leave the wheel event path,
radio scheduling, platform storage and provisioning with their current owners.
Avoid parallel firmware implementations and directory moves.

## Phase 2 approval for native Linux

The embedded maintainer reviewed the isolated patch from
`e433707a034dca492b5b6b6f7325968b94c90e13` on 2026-12-30 and approved
the proposed API for Linux integration. The new code baseline is
`11032bd9745f2660d54611dee79b0338a67a2a68`. Apply the reviewed patch in
the architecture checkout on that baseline. Keep the embedded checkout
independent. The isolated review passed the capability unit test, three ESP
host comparisons, nine Node configuration tests, thirteen root Rust tests
and the RISC-V `no_std` check. Native Linux runtime parity and hardware
acceptance remain open.

- Use `Capability::{PowerOnly, Dimmable}` and `Action::{Power, Dim}`.
  `from_on_off_only` maps the configured flag. `supports` checks capability
  for assignment. `eligible` also requires enablement. Adapters still check
  identity, duplicates, discovery, readiness, freshness and color support.
  Preserve the disabled default for explicit Node lamps and the enabled
  default for the native effective snapshot and ESP. No schema migration.
- The architecture maintainer may change `native/capabilities/`, the native
  Cargo manifest and lockfile, tests and equivalent capability checks in
  `native/src/service.rs`, `matter_service.rs` and `gateway_service.rs`.
  Keep production `route_event`, wheel handling, Node, root rules, migration
  work and all ESP files unchanged during this phase.
- Before replacing checks, characterize actual native routing for zero, one
  and multiple enabled targets, disabled members, missing states, mixed
  transports and attempts to dim outlets. Linux currently counts assigned
  IDs for group power and requires every state. A disabled member can block
  the group. ESP counts eligible members. Preserve this difference during
  extraction and review any behavior fix separately.
- Return a reviewable patch against the new baseline with before/after test
  results and remaining differences. Both maintainers review the Linux
  result before merging. ESP adoption still requires the embedded maintainer's
  separate integration decision and hardware baseline.

## Cross-platform invariants

Keep IDs, bitsets and group scheduling in the adapters. Retain the old paths
until both consumers pass regression and equivalence checks.
Preserve endpoint IDs, dimmer assignments, dim-to-warm behavior, revision
checks and pairings. A network change must keep commissioning closed on
recovery. A missing bridge identity must leave the controller operational.
Keep attestation, key handling, OTA rollback and Wi-Fi recovery intact.

## Target layering (logical, not a file-move mandate)

| Layer | Responsibility | Location today / eventual boundary |
| --- | --- | --- |
| Rules | dimming, color curves, routing decisions | root `src/lib.rs`; shared no_std + alloc Rust |
| Model and policy | logical device identity and capability, groups, topology validation, scheduling policy | currently split between native Linux and embedded configuration / routing; extract tested common subsets |
| Protocol | Matter application operations and event decoding; TRADFRI codec and transport-neutral parts | existing `rs-matter` integration, shared `wheel.rs`, existing gateway codec; reuse supported APIs |
| Platform | network I/O, radio and SDK, time, persistence, execution, provisioning | ESP-IDF/FreeRTOS vs. Linux adapters |
| Administration | status, config, plan, apply, explicit restart | consistent semantics; platform-specific transport and credential storage allowed |

Retain current crate and executable names, build paths and release scripts while
extracting. A later directory reorganization is optional and should be purely
mechanical once both targets use the common modules.

## Initial integration sequence

1. Inventory matching behaviors and differences using the agreed checkpoint.
   Begin with a pure policy shared by both targets, distinct from active firmware
   work. Existing examples include logical capabilities, group target selection,
   and configuration validation. Do not copy the full embedded config or Linux
   snapshot format into a new canonical schema prematurely.
2. Add characterization tests against each existing behavior; introduce one
   shared no_std-compatible module with synthetic test fixtures. Keep target
   limits injectable (bounded on ESP, Linux can be larger). Preserve separate
   device identity and protocol session state.
3. Adapt Linux first where that avoids contention; only switch the embedded
   consumer at the agreed checkpoint with its maintainer. Run equivalence and
   regression tests for both targets before deleting any old path.
4. Align configuration validation and agent CLI semantics while retaining stable
   IDs, optional `colorProfile`, revisions and existing pairings. Platform-specific
   projections may differ. Never transfer live credentials via topology files.
5. Share protocol policy where practical, keeping SDK backends, cryptography,
   attestation and key handling intact. Do not unify runtimes or storage merely
   for visual symmetry.
6. Promote embedded installation in product documentation only after release gates
   pass. Linux remains supported; legacy Node runtime retirement is separate.

## Capacity and release gate

The current embedded topology uses 16 lamp/output slots, eight wheel slots and
32 Matter session slots; these are code limits, not performance results. A 50
active-device target is aspirational. Changing a single constant is insufficient:
review target bitsets and ABI, topology size, session limits, queues, radio tables,
flash persistence and provisioning capacity together.

Benchmark the unchanged firmware baseline first: representative mixed transports
with 8, 16 and up to 24 configured roles, then cautiously raise capacity in
separate changes. Capture wheel-to-ack p50/p95/p99, command failure and event loss,
minimum internal heap / largest block, PSRAM, task stack high-water marks, group
bursts, commissioning and network recovery. Distinguish idle from concurrent
activity. Proposed interactive objective: p95 wheel-to-ack under 150 ms in the
normal test scenario, without lost events or progressive memory degradation;
validate or revise this objective with hardware evidence. Report synthetic and
physical runs separately. Do not infer capacity from PSRAM or paired-peer count.

Before activation: Rust and Node integration tests, embedded host suites and
cross-builds, explicit physical acceptance, preservation of pairings, revision-
checked configuration plan/apply and separate authorized restart. No live service
cutover, flash, migration, or credential changes are part of this proposal.
