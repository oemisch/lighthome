# Shared target capability — review checkpoint 1

Baseline: `00654eb34066b556c391ecc37fd4aedce3ca4d43`.
Agreement: `713f6b3:ARCHITECTURE.md`. This section documents the first isolated
proposal before consumer integration. See checkpoint 2 below for the reviewed
native service changes.

## What the candidate represents

`Capability::{PowerOnly, Dimmable}` describes configured power/dimming
capability, not discovery or a physical device guarantee. `supports(action)`
answers assignment validity; `eligible(action, enabled)` answers the first
runtime eligibility check only. Neither implies successful transport access,
fresh observation, a valid endpoint, or permission to write. A disabled lamp
retains its capability. The library uses no allocator, dependencies or platform
API, and does not contain IDs, masks, group scheduling, or color policy.

## Inventory at the agreed checkpoint

| Concern | ESP topology / engine | Pi raw configuration / native runtime |
| --- | --- | --- |
| Capability representation | `Profile::{White, Level, Rgb}` are dimmable; `Outlet` is power only (`config.rs`, `engine()`) | `onOffOnly` flag, default false (`transport/configuration.mjs`, `native/src/service.rs`) |
| Enabled defaults | omitted `enabled` is true in `RawLamp` | raw explicitly configured lamp defaults false; native deserialized effective snapshot uses true if absent (also preserves historical built-ins) |
| Assignment validity | `Config::parse` resolves IDs, checks duplicates and rejects outlet dim even if disabled; `Engine::configure_wheel` verifies slots again | Node `targetsValid` rejects unknown/duplicate IDs, outlet dim and groups over 16; enabled is not checked. `Position::Both` applies a legacy assignment to both actions |
| Runtime disabled targets | `Engine::targets` filters enabled and capability; `event_at` also rejects stale observations | native `service::run` filters disabled lamps before transport setup; gateway filters again; targets in `WheelConfig` are not filtered there |
| Mixed power group | `event_at` computes group width from eligible slots, requires a fresh observation for each eligible target | `matter_service::route_event` uses original assigned ID count and requires every ID in shared `PowerStates`, including disabled IDs which do not get workers. An assigned disabled member can therefore suppress the full group |
| Matter capability enforcement | Engine filters outlet dim; transport and observation are separate | endpoint discovery checks OnOff and Level unless configured power-only. Matter write guards level/temp; RGB uses discovered cluster capabilities. Do not equate configuration with discovered support |
| TRADFRI capability enforcement | managed engine uses configured profile; transport responsible for actual state | `gateway_service` handles actual Plug/Light state, uses configured `on_off_only`, rejects non-power commands for configured outlets |

Source inspection of Linux native routing is not a dynamic Linux service test.
The disabled-group difference is a known review item, not silently corrected
here. Do not change `route_event` or the wheel fast path until an explicit
behavior decision and tests. Recommended eventual semantics: disabled targets
remain assignable but are excluded from runtime group membership; enabled
unavailable targets must retain safe readiness handling. Verify one eligible
member, zero eligible members, mixed transports and unavailable members before
making that behavioral change. Keep raw Pi/ESP defaults untouched.

## Synthetic characterization

- Unit test exhausts all action/capability/enablement combinations.
- Host-only characterization crate calls the actual ESP `Config::parse`,
  `Config::engine`, `Engine::configure_wheel`, and `Engine::targets` without
  requiring firmware. It tests all four profiles, omitted/false/true enabled,
  both actions, mixed groups, unknown slots and disabled outlets.
- Node test calls the actual legacy `parseConfiguration` with synthetic
  explicit lamps and both actions, defaults, mixed groups and invalid targets.
- No code from either consumer is copied to simulate its behavior.

Run from the repository root (existing Rust toolchain, Node 22.13+):

```sh
cargo test --locked --manifest-path native/capabilities/Cargo.toml
cargo check --locked --manifest-path native/capabilities/Cargo.toml --target riscv32imac-unknown-none-elf
cargo test --locked --manifest-path native/capabilities/characterization/Cargo.toml
node --test native/capabilities/characterization/configuration.test.mjs transport/configuration.test.mjs
cargo test --locked
```

Checkpoint results (host / synthetic only): shared unit 1 passed; ESP host
characterization 3 passed; Node configuration 9 passed (2 new and 7 existing);
root Rust 13 passed; RISC-V no_std check succeeded. No real device, Linux
native integration, full Node integration suite, or physical test performed.

## Review decisions requested

1. Confirm this two-action API and independent enablement are sufficient for
   the first extraction; keep color/discovery/readiness outside it.
2. Confirm defaults stay in adapters and no configuration migration is needed.
3. Review the mixed-group difference before changing runtime behavior. Initial
   Linux integration should preserve current semantics unless a separately
   reviewed fix is explicitly approved. Add actual native Linux service tests
   before that change. ESP integration remains the embedded maintainer's work.
4. Agree a new integration baseline, given ongoing embedded changes. Until
   then, do not edit existing consumers or manifests or activate anything.

## Checkpoint 2 — native Linux service integration

The embedded maintainer approved the first API and isolated native integration
on the new baseline `11032bd9745f2660d54611dee79b0338a67a2a68`. The rebased
capability module is `1bbcd6e`. Characterization commit `0877044` was compiled
and passed before the production guard replacements in `375deef`.

The native `service` feature now depends on `lighthome-capabilities`. The
changes are limited to equivalent configured-capability guards:

- `LampConfig::capability` projects existing `on_off_only`. External color
  delegation still requires the matching ID, enabled dimmable target and no
  gateway ID (`eligible(Dim, enabled)`).
- Matter Level and Temperature command guards exclude configured outlets,
  as before. Discovery, observation, RGB capability handling and write/readback
  behavior are unchanged. Configured dim capability does not prove color support.
- Gateway command guard continues to allow Power for every configured target,
  and non-power commands only for configured dimmable targets. This is not a
  new color capability determination.
- No root, ESP, Node runtime, configuration, migration, deployment or device
  changes. `route_event` is byte-for-byte identical to `11032bd`. The added test
  code calls that function and drains its real synthetic Matter/gateway queues.

Native characterization (before and after guard changes):

| Scenario | Observed unchanged routing |
| --- | --- |
| No assigned target | No queued jobs |
| Single active target | Queued gesture; no group state required by router |
| Two active mixed Matter/gateway targets | All off -> on; any on -> off |
| Zero/one active member in multi-target group containing disabled members | Group suppressed because state for disabled ID is absent |
| Enabled member missing its state | Group suppressed |
| Disabled singleton | Falls through to gateway queue; not a successful command, no corresponding worker |
| Split power/dim assignment | Correct targets for dim gesture |
| Invalid outlet dim assignment injected directly into native snapshot | Router queues it; Node validation normally rejects it and downstream command guards are unchanged |

Tests run in an isolated checkout on macOS using the native service build with
local libcoap, not on a physical Raspberry Pi:

- Baseline native router characterization: 3 passed.
- Integrated native service: 10 passed, including all 3 characterization tests.
- Native without service feature: build/test successful (0 tests).
- Shared no_std library: 1 passed; RISC-V target check successful.
- Embedded host-only characterization: 3 passed (unchanged embedded consumer).
- Root Rust: 13 passed; Node configuration: 9 passed on new baseline.

Commands use `cargo test --locked --manifest-path native/Cargo.toml --features
service` (with existing libcoap development library) and the checkpoint 1
commands above. Builds were offline; the only dependency lock change in the
native service is the new local crate. No physical or full Node integration
suite was run. No deployment took place.

Review required before integrating on main embedded checkout: confirm these
minimal equivalent guards and the next integration checkpoint. The embedded
maintainer owns the ESP adaptation. The disabled-group behavior remains a
separate, intentionally unfixed issue pending explicit joint review. Do not
apply this series on top of a checkout with unreviewed overlapping changes.

## Checkpoint 3 — power groups

The preceding tables describe historical behavior. The native router tests
in `cf882b4` reproduced the disabled-member bug on both transports. The Linux
adapter now captures explicitly disabled IDs before splitting the snapshot
into transport workers. For power, it uses the same filtered assignment
for the group threshold, state lookup and dispatch. A missing route or state
does not identify a disabled device.

| Eligible power targets | Native routing |
| --- | --- |
| None | No queue entries, even with cached states |
| One | Forward the gesture to the existing worker, including its readiness checks |
| Two or more | Require a single press and a state for every member. Turn all on only when all are off |

`group_power` accepts one optional observation per eligible member. It does
not allocate or impose a slot limit. An unavailable observation anywhere
blocks the decision, even after an observed on state. The adapter owns
freshness, deduplication and scheduling. A valid decision does not guarantee
atomic writes across transports.

The host comparison runs the unchanged ESP engine for all nine pairs of
on, off and missing observations with a disabled third assignment. Firmware
adoption remains with the embedded maintainer after hardware acceptance.

Run the checkpoint 1 commands and the native service command above. For the
full Node suite, install the locked dependencies and run `cargo build --locked`
before `node --test` so the transport tests can spawn the Rust worker.

## Checkpoint 4 — dim queue capacity

The isolated test in `d1bcf45` reproduced a dropped dim gesture when a
disabled assignment consumed the last available gateway queue slot before
an enabled lamp. The native router now excludes explicitly disabled IDs
before dispatch for both actions. A one-slot channel tests both target
orders, both dim directions and legacy and split assignments. The host
comparison exercises the ESP engine with either slot disabled. These
tests establish routing behavior only. A full queue can still reject work.

Outlet validation, unknown ID handling, worker readiness and the wheel
event decoder are unchanged. Keep device IDs and queue limits in the
adapters. The next consumer decision is whether to use the shared group
rule inside the ESP freshness and event checks after hardware acceptance.
