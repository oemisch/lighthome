# Shared target capability — review checkpoint 1

Baseline: `00654eb34066b556c391ecc37fd4aedce3ca4d43`.
Agreement: `713f6b3:ARCHITECTURE.md`. This is an isolated proposal; no
existing consumer, manifest, firmware, or platform API has been changed.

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
