#!/usr/bin/env bash
# Build an isolated integration test using the pinned crate's own test fixtures.
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../.. && pwd)
export CARGO_TARGET_DIR="$root/target/matter-probe"
target=aarch64-unknown-linux-musl
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER=rust-lld
version=0.5.1
cargo info "rs-matter@$version" >/dev/null
sources=("${CARGO_HOME:-$HOME/.cargo}"/registry/src/index.crates.io-*/rs-matter-"$version")
[[ -f "${sources[0]}/tests/case.rs" ]]
mkdir -p "$CARGO_TARGET_DIR"
tmp=$(mktemp -d "$CARGO_TARGET_DIR/source.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cp -R "${sources[0]}"/{Cargo.toml,Cargo.lock,src,tests} "$tmp/"
cp "$root/src/lib.rs" "$tmp/tests/lighting.rs"
cp probe.rs "$tmp/tests/probe.rs"
# Access the private loopback handshake fixture from its integration test.
sed 's/^name = "case"$/name = "lighthome_memory"/' "${sources[0]}/Cargo.toml" > "$tmp/Cargo.toml"
printf '\nmod lighting;\nmod probe;\n' >> "$tmp/tests/case.rs"
cargo test --manifest-path "$tmp/Cargo.toml" --locked --target "$target" \
    --release --test lighthome_memory --no-run --config 'profile.release.opt-level="s"' \
    --config 'profile.release.strip=true' --message-format=json-render-diagnostics |
    python3 -c 'import json, sys, shutil
paths = [r["executable"] for r in map(json.loads, sys.stdin) if r.get("executable")]
assert len(paths) == 1, paths
shutil.copy(paths[0], sys.argv[1])' "$CARGO_TARGET_DIR/probe"
echo "$CARGO_TARGET_DIR/probe"
