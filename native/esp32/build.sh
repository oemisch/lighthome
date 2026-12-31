#!/usr/bin/env bash
# Build only; this script never flashes or accesses a Raspberry Pi.
set -euo pipefail
cd "$(dirname "$0")"
command -v idf.py >/dev/null || { echo "Activate ESP-IDF 5.5.x first (source export.sh)." >&2; exit 1; }
command -v cargo >/dev/null || { echo "Install Rust and add riscv32imac-unknown-none-elf." >&2; exit 1; }
verify=
report_size=1
if [[ "${1:-}" == --dev ]]; then
    report_size=0
    shift
fi
export LIGHTHOME_HAP=0
lab=OFF
power=OFF
if [[ "${1:-}" == --phone-power-lab ]]; then
    [[ $# -eq 1 ]] || exit 2
    power=ON
    set -- --homekit-ota
fi
if [[ "${1:-}" == --hub-lab ]]; then
    [[ $# -eq 1 ]] || exit 2
    lab=ON
    set -- --homekit-ota
fi
if [[ "${1:-}" == --homekit-ota ]]; then
    [[ $# -eq 1 ]] || exit 2
    ./prepare-homekit.sh
    export LIGHTHOME_HAP=1
    set -- --ota
fi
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
        if [[ "$lab" == ON ]]; then build=build/hub-lab; fi
        if [[ "$power" == ON ]]; then build=build/power-lab; fi
        verify=--ota
        profile=ota
        extra=
        if [[ "$LIGHTHOME_HAP" == 1 ]]; then
            profile=homekit-v1
            extra=";$PWD/sdkconfig.homekit.defaults"
        fi
        idf.py -B "$build" -D IDF_TARGET=esp32c5 -D "LIGHTHOME_HUB_BOOT_LAB=$lab" -D "LIGHTHOME_PHONE_POWER=$power" \
            -D "SDKCONFIG=$PWD/$build/sdkconfig.$profile" \
            -D "SDKCONFIG_DEFAULTS=$PWD/sdkconfig.defaults;$PWD/sdkconfig.ota.defaults$extra" build ;;
    --ble)
        [[ $# -eq 1 ]] || exit 2
        build=build/firmware-ble
        idf.py -B "$build" -D IDF_TARGET=esp32c5 \
            -D "SDKCONFIG=$PWD/$build/sdkconfig" \
            -D "SDKCONFIG_DEFAULTS=$PWD/sdkconfig.defaults;$PWD/sdkconfig.matter-ble.defaults" build ;;
    *) echo "Usage: $0 [--dev] [--ble|--ota|--homekit-ota|--hub-lab|--phone-power-lab]" >&2; exit 2 ;;
esac
if (( report_size )); then
    idf.py -B "$build" size
fi
python3 verify-flash-plan.py "$build" ${verify:+"$verify"}
