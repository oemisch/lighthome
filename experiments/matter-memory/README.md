# Native Matter memory experiment

This benchmark leaves the production Node transport and Pi service alone.
It uses the test fixtures from the published rs-matter 0.5.1 crate, including
its synthetic identities and test-only session setup. Never deploy this test
binary as a controller or use these fixtures with real devices.

From the repository root, with stable Rust, Python 3 and the existing Pi SSH setup, run

```sh
rustup target add aarch64-unknown-linux-musl
experiments/matter-memory/build.sh
experiments/matter-memory/run.sh
```

The build copies the upstream test source and LightHome rules into a temporary
directory under target, retains the upstream lockfile and builds a static ARM64
Linux test executable. The runner sends only that executable to a temporary
directory on the Pi. It runs one pair once and seven pairs three times.

Each process first runs the upstream CASE handshake test on IPv6 loopback.
Each worker then uses a **separate pre-established session** over an in-memory
transport with both a client and a simulated server. It subscribes to an echo
attribute, feeds its low byte to the real LightHome dim-to-warm logic, checks
for a temperature command, and sends 50 independent On/Off toggle commands
to the simulated server. It does not send the computed color temperature.

The active sample holds all workers together after the exchanges. Pss is a
snapshot of proportional resident memory. VmHWM is Linux's peak resident
set estimate for this process, including the test harness. Both are in KiB.
The thread stack setting reserves virtual address space, only touched pages
count towards these measurements.

This does not measure a persistent controller, actual lamp or BILRESA support,
discovery, commissioning, reconnections, storage, TRÅDFRI, or the admin CLI.
Seven independent client/server pairs are a stress case, not a model of seven
physical devices sharing a controller.

## Pi results

With error-level logging the active sample was 3036 KiB PSS for one pair
and 4552 KiB PSS for seven pairs in three consecutive runs (350 toggles per
seven-pair run). The largest observed VmHWM was 4560 KiB. VmHWM readings
dropped after thread exit on this kernel, so use the largest observed value
as an estimate, not a hard bound.
