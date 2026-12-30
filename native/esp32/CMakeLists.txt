cmake_minimum_required(VERSION 3.16)
# The installed local component cache is usable without resolving dependencies
# again. Normal first-time builds still use the ESP-IDF component manager.
if("$ENV{IDF_COMPONENT_MANAGER}" STREQUAL "0")
    set(EXTRA_COMPONENT_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/managed_components/espressif__esp-zigbee-lib"
        "${CMAKE_CURRENT_LIST_DIR}/managed_components/espressif__esp-zboss-lib")
endif()
if("$ENV{LIGHTHOME_HAP}" STREQUAL "1")
    set(hap_dir "${CMAKE_CURRENT_LIST_DIR}/build/homekit")
    list(APPEND EXTRA_COMPONENT_DIRS "${hap_dir}/sdk/components/homekit" "${hap_dir}/offline")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(lighthome_esp32)
if("$ENV{LIGHTHOME_HAP}" STREQUAL "1")
    # The SDK default backend can erase NVS. Exclude it from this firmware.
    idf_component_get_property(platform esp_hap_platform COMPONENT_LIB)
    get_target_property(platform_sources ${platform} SOURCES)
    list(FILTER platform_sources EXCLUDE REGEX "hap_platform_(keystore|httpd|memory)[.]c$")
    set_property(TARGET ${platform} PROPERTY SOURCES "${platform_sources};${hap_dir}/httpd.c;${CMAKE_CURRENT_LIST_DIR}/main/homekit_memory.c")
    if(NOT CONFIG_LWIP_SO_REUSE OR NOT CONFIG_LWIP_SO_REUSE_RXTOALL OR CONFIG_MDNS_NETWORKING_SOCKET)
        message(FATAL_ERROR "HomeKit requires shared lwIP multicast delivery with Matter")
    endif()
    idf_component_get_property(responder mdns COMPONENT_LIB)
    get_target_property(mdns_sources ${responder} SOURCES)
    list(FILTER mdns_sources EXCLUDE REGEX "mdns_networking_lwip[.]c$")
    set_property(TARGET ${responder} PROPERTY SOURCES "${mdns_sources};${hap_dir}/homekit_mdns.c")
endif()
