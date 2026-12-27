# Matter target feasibility probe

This is **not a controller or commissioning implementation**. It compiles the
same rs-matter 0.5.1 library as LightHome's Linux controller, without its OS
feature, retaining its RustCrypto backend. No fabric data, access codes,
attestation overrides, or network activity are involved.

With the Rust toolchain installed by the ESP setup script:

```sh
export CARGO_HOME="$PWD/target/esp32-toolchain/cargo"
export RUSTUP_HOME="$PWD/target/esp32-toolchain/rustup"
export PATH="$CARGO_HOME/bin:$PATH"
cargo build --locked --release --target riscv32imac-unknown-none-elf \
    --target-dir target/esp32-matter-probe \
    --manifest-path native/esp32/matter-probe/Cargo.toml
```

The `LH_MATTER_LAYOUT_BYTES` symbol in the resulting rlib contains two
little-endian uint32 values: the sizes of `Matter<'static>` and `Transport`.
The latter is already included within the former. It does not measure total
runtime memory, firmware size, task stacks, networking, credentials, or
session/subscription allocations. The probe does not link to ESP-IDF and cannot
be flashed. The main firmware now links the ESP-IDF UDP/IPv6, timer, critical-section,
entropy and outbound CASE adapter; see the parent README for test instructions
and remaining mDNS, persistence and commissioning work.


## Measured target layout

Built successfully for `riscv32imac-unknown-none-elf` with the installed stable
Rust toolchain and rs-matter 0.5.1. The RISC-V object contains
`28680000 582c0000`: 26,664 bytes (26.0 KiB) for `Matter<'static>`, including
11,352 bytes (11.1 KiB) for its `Transport`. This is promising for the C5's
memory budget, but a full system with the Wi-Fi and Zigbee stacks active
requires separate measurements.
