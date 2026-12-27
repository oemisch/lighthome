cmake_minimum_required(VERSION 3.16)
# The installed local component cache is usable without resolving dependencies
# again. Normal first-time builds still use the ESP-IDF component manager.
if("$ENV{IDF_COMPONENT_MANAGER}" STREQUAL "0")
    set(EXTRA_COMPONENT_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/managed_components/espressif__esp-zigbee-lib"
        "${CMAKE_CURRENT_LIST_DIR}/managed_components/espressif__esp-zboss-lib")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(lighthome_esp32)
