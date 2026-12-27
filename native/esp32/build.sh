#!/usr/bin/env bash
# Build only; this script never flashes or accesses a Raspberry Pi.
set -euo pipefail
cd "$(dirname "$0")"
command -v idf.py >/dev/null || { echo "Activate ESP-IDF 5.5.x first (source export.sh)." >&2; exit 1; }
command -v cargo >/dev/null || { echo "Install Rust and add riscv32imac-unknown-none-elf." >&2; exit 1; }
idf.py -B build/firmware -D IDF_TARGET=esp32c5 build
idf.py -B build/firmware size
