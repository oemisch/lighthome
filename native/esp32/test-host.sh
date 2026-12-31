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

"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
    tests/dcl_path_test.c -o "$target_dir/dcl-path-test"
"$target_dir/dcl-path-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/zigbee_inventory_test.c -o "$target_dir/zigbee-inventory-test"
"$target_dir/zigbee-inventory-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/zigbee_start_policy_test.c -o "$target_dir/zigbee-start-policy-test"
"$target_dir/zigbee-start-policy-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/zigbee_motion_rx_test.c -o "$target_dir/zigbee-motion-rx-test"
"$target_dir/zigbee-motion-rx-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/hidden_input_test.c main/hidden_input_reader.c -o "$target_dir/hidden-input-test"
"$target_dir/hidden-input-test"

"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -I tests/mock_vault_sdk \
    tests/config_test.c main/hidden_input_reader.c "$target_dir/release/liblighthome_embedded.a" -lm -o "$target_dir/config-test"
"$target_dir/config-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I tests/mock_mobile_sdk -I tests/mock_vault_sdk -I main \
    tests/mobile_api_test.c main/mobile_api.c main/zigbee_api.c -o "$target_dir/mobile-api-test"
"$target_dir/mobile-api-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I tests/mock_rio_sdk -I tests/mock_vault_sdk -I main \
    tests/thread_route_test.c main/thread_route.c -o "$target_dir/thread-route-test"
"$target_dir/thread-route-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I main \
    tests/wifi_recovery_test.c -o "$target_dir/wifi-recovery-test"
"$target_dir/wifi-recovery-test"

"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -I tests/mock_vault_sdk \
    tests/lab_observer_test.c -o "$target_dir/lab-observer-test"
"$target_dir/lab-observer-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I main \
    tests/wheel_trial_test.c -o "$target_dir/wheel-trial-test"
"$target_dir/wheel-trial-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/zigbee_binding_test.c -o "$target_dir/zigbee-binding-test"
"$target_dir/zigbee-binding-test"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I tests/mock_vault_sdk -I main \
    tests/binding_admin_test.c "$target_dir/release/liblighthome_embedded.a" -lm -o "$target_dir/binding-admin-test"
"$target_dir/binding-admin-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/motion_sink_test.c -o "$target_dir/motion-sink-test"
"$target_dir/motion-sink-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/motion_frame_test.c -o "$target_dir/motion-frame-test"
"$target_dir/motion-frame-test"

"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/power_lab_test.c main/power_route.c -o "$target_dir/power-route"
"$target_dir/power-route"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/phone_power_test.c main/phone_power.c main/power_route.c -o "$target_dir/phone-power"
"$target_dir/phone-power"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror tests/phone_http_test.c -o "$target_dir/phone-http"
"$target_dir/phone-http"
