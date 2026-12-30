# LightHome

- Keep device rules in Rust. Build native transport replacements under `native/` and retain the deployed Node.js entry points until the native service passes physical tests. Use the supported library APIs for Matter and TRÅDFRI. Keep the libraries' cryptographic and attestation defaults.
- Preserve device pairings while updating the application. Use fresh setup codes only through a hidden terminal prompt. Never put access codes in arguments, files, tests, or logs.
- Validate a candidate with the agent CLI, inspect the plan, and apply against the expected configuration revision. Keep service restart separate.
- Run Rust tests and the Node integration tests before activating a release. Keep automated and physical test results separate.
- Use synthetic examples. Device profiles, Matter fabric state, local credentials, runtime logs, and household-specific instructions stay outside Git.
- For white or RGB tuning, use the optional top-level `colorProfile`. Start from `agent config` and preserve unrelated settings. Check the effective values and `diff.colorProfile` in the plan. Removing the field restores the current factory curve.

## Device onboarding and field tests

- Before asking for physical actions, read [the device investigation guide](native/migration/DEVICE_TESTS.md). Coordinate one live test owner. Reuse earlier evidence and check model, firmware, network, power, parent, cooldown and measurement readiness first.
- State what one action will distinguish. Capture sender traffic, command decoding and target state together when possible. After an inconclusive trial, fix the missing observation or change one justified variable before asking for another. Never use a reset as a diagnostic shortcut.
- Record verified behavior, unresolved assumptions and the next discriminating check privately for handoff. Keep reusable synthetic regression cases and protocol findings in the repository.
