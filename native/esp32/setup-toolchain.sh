#!/usr/bin/env bash
# Install official SDK and Rust tools locally, without touching system Rust or Pi.
# Requires internet access; never flashes hardware.
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
tools="$repo/target/esp32-toolchain"
mkdir -p "$tools"
export IDF_TOOLS_PATH="$tools/idf-tools"
export RUSTUP_HOME="$tools/rustup"
export CARGO_HOME="$tools/cargo"
export PATH="$CARGO_HOME/bin:$PATH"

if [[ ! -x "$CARGO_HOME/bin/rustup" ]]; then
    curl --proto '=https' --tlsv1.2 --fail --show-error --location \
        https://sh.rustup.rs --output "$tools/rustup-init.sh"
    sh "$tools/rustup-init.sh" -y --profile minimal --default-toolchain stable --no-modify-path
fi
"$CARGO_HOME/bin/rustup" target add riscv32imac-unknown-none-elf

idf="$tools/esp-idf"
idf_version=v5.5.6
if [[ ! -d "$idf/.git" ]]; then
    git clone --branch "$idf_version" --depth 1 --recurse-submodules --shallow-submodules \
        https://github.com/espressif/esp-idf.git "$idf"
fi
if [[ "$(git -C "$idf" describe --tags --exact-match 2>/dev/null || true)" != "$idf_version" ]]; then
    echo "Expected ESP-IDF $idf_version; leaving the existing checkout at $idf intact." >&2
    exit 1
fi
git -C "$idf" submodule update --init --recursive
"$idf/install.sh" esp32c5

# shellcheck disable=SC1091
. "$idf/export.sh"
"$repo/native/esp32/build.sh"
