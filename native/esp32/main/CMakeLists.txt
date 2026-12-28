idf_component_register(SRCS "main.c" "zigbee.c" "zigbee_watch.c" "wifi.c" "matter.c" "config.c" "vault.c"
                       INCLUDE_DIRS "."
                       REQUIRES nvs_flash console esp_psram esp_timer esp_wifi esp_netif esp_event lwip efuse mbedtls bootloader_support espressif__esp-zigbee-lib)

find_program(CARGO_EXECUTABLE cargo REQUIRED)
set(RULES_DIR "${CMAKE_CURRENT_LIST_DIR}/../rules")
set(RUST_TARGET riscv32imac-unknown-none-elf)
set(RUST_BUILD "${CMAKE_BINARY_DIR}/rust")
set(RUST_ARCHIVE "${RUST_BUILD}/${RUST_TARGET}/release/liblighthome_embedded.a")
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

add_custom_command(
    OUTPUT "${RUST_ARCHIVE}"
    COMMAND "${CARGO_EXECUTABLE}" build --manifest-path "${RULES_DIR}/Cargo.toml"
            --target "${RUST_TARGET}" --target-dir "${RUST_BUILD}"
            --release --locked --features matter-firmware
    DEPENDS "${RULES_DIR}/Cargo.toml" "${RULES_DIR}/Cargo.lock"
            "${RULES_DIR}/src/lib.rs" "${RULES_DIR}/src/ffi.rs" "${RULES_DIR}/src/matter.rs" "${RULES_DIR}/src/config.rs" "${RULES_DIR}/src/managed.rs" "${RULES_DIR}/src/discovery.rs" "${RULES_DIR}/src/discovery_policy.rs" "${REPO_ROOT}/src/lib.rs"
            "${REPO_ROOT}/Cargo.toml" "${REPO_ROOT}/native/src/wheel.rs"
    VERBATIM)
add_custom_target(lighthome_rust_build DEPENDS "${RUST_ARCHIVE}")
add_prebuilt_library(lighthome_rust "${RUST_ARCHIVE}")
add_dependencies(lighthome_rust lighthome_rust_build)
add_dependencies(${COMPONENT_LIB} lighthome_rust_build)
target_link_libraries(${COMPONENT_LIB} PRIVATE lighthome_rust m)
