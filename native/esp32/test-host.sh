#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
target_dir="$(pwd)/build/host-rules"
cargo test --manifest-path rules/Cargo.toml --locked --target-dir "$target_dir"
cargo build --manifest-path rules/Cargo.toml --locked --target-dir "$target_dir" --release --features firmware
"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror tests/host_abi.c \
    "$target_dir/release/liblighthome_embedded.a" -lm -o "$target_dir/host-abi"
"$target_dir/host-abi"

"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
    -I tests/mock_sdk tests/zigbee_watch_test.c main/zigbee_watch.c \
    "$target_dir/release/liblighthome_embedded.a" -lm -o "$target_dir/zigbee-watch-test"
"$target_dir/zigbee-watch-test"
