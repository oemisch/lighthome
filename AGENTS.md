# LightHome

- Keep device rules in Rust. Build native transport replacements under `native/` and retain the deployed Node.js entry points until the native service passes physical tests. Use the supported library APIs for Matter and TRÅDFRI. Keep the libraries' cryptographic and attestation defaults.
- Preserve device pairings while updating the application. Use fresh setup codes only through a hidden terminal prompt. Never put access codes in arguments, files, tests, or logs.
- Validate a candidate with the agent CLI, inspect the plan, and apply against the expected configuration revision. Keep service restart separate.
- Run Rust tests and the Node integration tests before activating a release. Keep automated and physical test results separate.
- Use synthetic examples. Device profiles, Matter fabric state, local credentials, runtime logs, and household-specific instructions stay outside Git.
- For white or RGB tuning, use the optional top-level `colorProfile`. Start from `agent config` and preserve unrelated settings. Check the effective values and `diff.colorProfile` in the plan. Removing the field restores the current factory curve.
