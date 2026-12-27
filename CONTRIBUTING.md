# Contributing to LightHome

Open an issue for a device compatibility gap or a reproducible behavior problem. Include OS and Node versions, device model, transport, expected result, and a short redacted trace. Discuss wide-ranging protocol or architecture changes before opening a large PR.

## Set up and test

Use Node.js 22.13 or newer, npm, Rust with Edition 2024 support, and a C linker.

```sh
npm ci
cargo test --locked
cargo build --locked
BADLICHT_BINARY="$PWD/target/debug/badlicht" npm test
bash pi/test-install
```

The tests work without a home network, paired devices, or an account. GitHub Actions runs the Rust, Node, and simulated Pi deployment suites on pushes and pull requests. Add a focused regression test when changing device routing, color profiles, connection handling, or configuration validation.

## Architecture

- **Rust** computes wheel steps, group power actions, and dim-to-warm from lamp state.
- **Node.js** manages Matter and TRÅDFRI connections, applies protocol commands, and hosts the on-demand administration commands and terminal menu.
- **Raspberry Pi OS and systemd** run the service and its bounded logs. SSH delivers new releases. Device credentials and versioned configuration remain in the local state directory.

A good PR explains the behavior change and how it was verified. For a live hardware check, begin with a read-only observation and use a known test accessory. Report simulated and hardware results separately. Do not include live configuration, identifiers, private IPs, setup codes, logs with sensitive details, or credential files.

Read [OPERATIONS.md](OPERATIONS.md) for the operator and agent interfaces and [pi/README.md](pi/README.md) for deployment. Contributions are licensed under the [MIT license](LICENSE).
