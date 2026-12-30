#!/usr/bin/env bash
# Host test against ESP-IDF's pinned Mbed TLS sources, with no board or radio.
set -euo pipefail
cd "$(dirname "$0")"
mbed="${IDF_PATH:-../../target/esp32-toolchain/esp-idf}/components/mbedtls/mbedtls"
mkdir -p build/host-rules
"${CC:-cc}" -std=c11 -O1 -Wall -Wextra -Werror -I "$mbed/include" -I tests/mock_vault_sdk \
    tests/homekit_setup_test.c main/hidden_input_reader.c \
    "$mbed"/library/{platform_util,constant_time,bignum,bignum_core,bignum_mod,bignum_mod_raw,sha512}.c \
    -o build/host-rules/homekit-setup-test
build/host-rules/homekit-setup-test

sdk=build/homekit/sdk/components/homekit/esp_hap_core/include
[[ -f "$sdk/hap.h" ]] || { echo "Run the HomeKit build to install the pinned SDK first" >&2; exit 1; }
"${CC:-cc}" -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter \
    -I "$sdk" -I tests/mock_sdk -I tests/mock_homekit tests/homekit_values_test.c \
    -o build/host-rules/homekit-values-test
build/host-rules/homekit-values-test
