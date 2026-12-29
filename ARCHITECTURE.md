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

Start the architecture worktree at local commit
`00654eb34066b556c391ecc37fd4aedce3ca4d43` on `esp32-embedded`. This includes
bridge network recovery and protected accessory storage. At handoff all
source changes were committed. The embedded maintainer owned the pending
edit to this document. The checkpoint passed 68 embedded Rust tests, C host
tests, the vault suite and the C5 OTA cross-build. Physical bridge acceptance
is still open. Keep the two worktrees and build outputs separate.

| Owner | Current scope | Integration responsibility |
| --- | --- | --- |
| Embedded maintainer | All of `native/esp32/`, including Rust, SDK, Wi-Fi, OTA, mobile pairing, Matter bridge, Zigbee, credentials and hardware tests | Continue current milestones independently. Review shared behavior and switch the ESP consumer only after the Linux comparison and hardware baseline. |
| Architecture maintainer | Inventory, synthetic characterization tests and a new isolated Rust module outside `native/esp32/` | Propose the shared interface and present the comparison. Adapt Linux first after joint review. |
| Both maintainers | Review differences and agree on the integration commit before editing existing consumers | Resolve overlap in favor of ongoing embedded work. Recheck intervening changes against the agreed baseline. |

Keep existing files, root exports, manifests, build paths and release scripts
unchanged during the first isolated experiment. Leave the wheel event path,
radio scheduling, platform storage and provisioning with their current owners.
Avoid parallel firmware implementations and directory moves.

## First extraction and review

1. The architecture maintainer records how each target decides whether a
   lamp supports power or dimming. Compare `native/esp32/rules/src/config.rs`
   and `native/esp32/rules/src/lib.rs` with `native/src/service.rs`,
   `native/src/matter_service.rs`, `native/src/gateway_service.rs` and
   `transport/configuration.mjs`. Preserve each input format's defaults.
2. Characterize those paths with synthetic cases before proposing a pure
   `no_std` capability function. Cover power and dim for outlets
   (`Profile::Outlet` and `on_off_only`), level, white and RGB lamps, enabled
   and disabled targets, and mixed groups. Check configuration acceptance
   separately from runtime eligibility. Disabling a lamp leaves its physical
   capabilities unchanged. Keep IDs, bitsets and group scheduling in adapters.
3. Both maintainers review the comparison, unresolved differences and proposed
   API before changing any existing consumer. The architecture maintainer then
   integrates Linux in a separate commit and demonstrates parity. The embedded
   maintainer chooses the ESP integration commit after measuring the unchanged
   hardware baseline. Retain the old paths until both consumers pass regression
   and equivalence checks.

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
