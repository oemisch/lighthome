#!/usr/bin/env bash
# Build only; this script never flashes or accesses a Raspberry Pi.
set -euo pipefail
cd "$(dirname "$0")"
command -v idf.py >/dev/null || { echo "Activate ESP-IDF 5.5.x first (source export.sh)." >&2; exit 1; }
command -v cargo >/dev/null || { echo "Install Rust and add riscv32imac-unknown-none-elf." >&2; exit 1; }
verify=
case "${1:-}" in
    "")
        [[ $# -eq 0 ]] || exit 2
        build=build/firmware
        # Explicitly restore the standard profile after a shared-directory OTA build.
        idf.py -B "$build" -D IDF_TARGET=esp32c5 \
            -D "SDKCONFIG=$PWD/sdkconfig" \
            -D "SDKCONFIG_DEFAULTS=$PWD/sdkconfig.defaults" build ;;
    --ota)
        [[ $# -eq 1 ]] || exit 2
        build=build/firmware
        verify=--ota
        idf.py -B "$build" -D IDF_TARGET=esp32c5 \
            -D "SDKCONFIG=$PWD/$build/sdkconfig.ota" \
            -D "SDKCONFIG_DEFAULTS=$PWD/sdkconfig.defaults;$PWD/sdkconfig.ota.defaults" build ;;
    --ble)
        [[ $# -eq 1 ]] || exit 2
        build=build/firmware-ble
        idf.py -B "$build" -D IDF_TARGET=esp32c5 \
            -D "SDKCONFIG=$PWD/$build/sdkconfig" \
            -D "SDKCONFIG_DEFAULTS=$PWD/sdkconfig.defaults;$PWD/sdkconfig.matter-ble.defaults" build ;;
    *) echo "Usage: $0 [--ble|--ota]" >&2; exit 2 ;;
esac
idf.py -B "$build" size
python3 verify-flash-plan.py "$build" ${verify:+"$verify"}
