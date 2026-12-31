set(lighthome_sources main.c admin.c zigbee_api.c gateway_dtls.c gateway_probe.c gateway_worker.c lab_observer.c radio_log.c zigbee.c zigbee_watch.c wifi.c thread_route.c hidden_input.c hidden_input_reader.c matter.c config.c vault.c dcl.c phone_time.c mobile_https.c mobile_api.c hub_claim.c)
set(lighthome_rust_features matter-firmware)
if(LIGHTHOME_HUB_BOOT_LAB)
    list(APPEND lighthome_sources hub_boot.c hub_clock.c)
endif()
if(CONFIG_LIGHTHOME_EXPERIMENTAL_MATTER_BLE)
    list(APPEND lighthome_sources matter_ble.c)
    set(lighthome_rust_features matter-ble)
endif()
if("$ENV{LIGHTHOME_HAP}" STREQUAL "1")
    set(lighthome_rust_features homekit)
    set(hap_requires esp_hap_core esp_hap_platform esp_hap_apple_profiles mdns)
    list(APPEND lighthome_sources homekit.c homekit_setup.c homekit_store.c)
endif()
if(LIGHTHOME_PHONE_POWER)
    if(NOT hap_requires OR LIGHTHOME_HUB_BOOT_LAB)
        message(FATAL_ERROR "Phone power requires the separate HomeKit power test profile")
    endif()
    list(APPEND lighthome_sources phone_power.c power_route.c)
endif()
idf_component_register(SRCS ${lighthome_sources}
                       INCLUDE_DIRS "."
                       REQUIRES nvs_flash console esp_psram esp_timer esp_wifi esp_netif esp_event lwip efuse mbedtls esp_http_client esp_https_server bootloader_support espressif__esp-zigbee-lib
                       PRIV_REQUIRES ${hap_requires} app_update bt esp_coex)

if(LIGHTHOME_HUB_BOOT_LAB)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LIGHTHOME_HUB_BOOT_LAB=1)
endif()
if(LIGHTHOME_PHONE_POWER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LIGHTHOME_PHONE_POWER=1)
endif()
if(hap_requires)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE LIGHTHOME_HAP=1)
endif()
find_program(CARGO_EXECUTABLE cargo REQUIRED)
find_program(LH_PYTHON python3 REQUIRED)
set(RULES_DIR "${CMAKE_CURRENT_LIST_DIR}/../rules")
set(RUST_TARGET riscv32imac-unknown-none-elf)
set(RUST_BUILD "${CMAKE_BINARY_DIR}/rust")
set(RUST_ARCHIVE "${RUST_BUILD}/${RUST_TARGET}/release/liblighthome_embedded.a")
# Makefile generators do not track feature changes in the command line.
file(GENERATE OUTPUT "${RUST_BUILD}/active-features" CONTENT "${lighthome_rust_features}\n")
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

# Track every Rust module, including future trust/transport modules. A
# stale static archive is otherwise possible after an isolated module edit.
file(GLOB_RECURSE RULES_SOURCES CONFIGURE_DEPENDS "${RULES_DIR}/src/*.rs")
file(GLOB_RECURSE SHARED_SOURCES CONFIGURE_DEPENDS "${REPO_ROOT}/src/*.rs")

add_custom_command(
    OUTPUT "${RUST_ARCHIVE}"
    COMMAND "${LH_PYTHON}" "${RULES_DIR}/../prepare-transport.py" "${RUST_BUILD}/transport" "${CARGO_EXECUTABLE}"
    COMMAND "${CARGO_EXECUTABLE}" --config "paths=[\"${RUST_BUILD}/transport\",\"${RUST_BUILD}/sc-trace\"]" build --manifest-path "${RULES_DIR}/Cargo.toml"
            --target "${RUST_TARGET}" --target-dir "${RUST_BUILD}"
            --release --locked --features "${lighthome_rust_features}"
    DEPENDS "${RUST_BUILD}/active-features" "${REPO_ROOT}/native/tradfri/src/codec.rs" "${RULES_DIR}/../prepare-transport.py" "${RULES_DIR}/Cargo.toml" "${RULES_DIR}/Cargo.lock"
            ${RULES_SOURCES} ${SHARED_SOURCES}
            "${REPO_ROOT}/Cargo.toml" "${REPO_ROOT}/native/src/wheel.rs"
    VERBATIM)
add_custom_target(lighthome_rust_build DEPENDS "${RUST_ARCHIVE}")
add_prebuilt_library(lighthome_rust "${RUST_ARCHIVE}")
add_dependencies(lighthome_rust lighthome_rust_build)
add_dependencies(${COMPONENT_LIB} lighthome_rust_build)
target_link_libraries(${COMPONENT_LIB} PRIVATE lighthome_rust m)
