# Host Matter bridge probe

An isolated loopback test for the Matter server side of an eventual LightHome
bridge. The bridge exposes a root, an aggregator and one synthetic bridged
On/Off light. A second `rs-matter` node resolves the operational service via DNS-SD,
connects over IPv6 UDP to the discovered loopback address and port, establishes
CASE, reads the aggregator's parts list and the light's bridge attributes,
then reads, toggles and reads back the light's state.

Two built-in mDNS instances exchange packets through in-memory queues. The
test drops unsolicited announcements to require a query and response. It checks
that no service is published before fabric installation, that a different
fabric ID cannot resolve this instance, and that restarting the responder with
a new IPv6 address updates the result. The initial documentation address is
never contacted. Only the verified loopback endpoint can receive CASE packets.

The two nodes have independent operational identities on a synthetic test
fabric installed in memory. The test does not perform PASE commissioning or
change attestation validation. It uses no household addresses or credentials.

Run from the repository root with the project's installed Rust toolchain:

```sh
CARGO_TARGET_DIR="$PWD/target/esp32-bridge-probe" \
  cargo test --locked --manifest-path native/esp32/bridge-probe/Cargo.toml
```

This test does not exercise Apple Home, physical radios, robust Zigbee command
readback, LAN multicast or persistence. It is separate from the ESP firmware build.
