#!/usr/bin/env bash
# Resolve dependencies in isolation, leaving the deployed Zigbee lock untouched.
set -euo pipefail
cd "$(dirname "$0")"
dir="$PWD/build/homekit"
sdk="$dir/sdk"
pin=7aba0cf7804daf427142bc9be2f8285dc8f6491a
mkdir -p "$dir/main"
if [[ ! -d "$sdk/.git" ]]; then
    git init "$sdk"
    git -C "$sdk" fetch --depth=1 https://github.com/espressif/esp-homekit-sdk.git "$pin"
    git -C "$sdk" checkout --detach "$pin"
fi
[[ "$(git -C "$sdk" rev-parse HEAD)" == "$pin" ]]
git -C "$sdk" diff --exit-code HEAD -- components
if ! cmp -s homekit/dependencies.lock "$dir/dependencies.lock" || [[ ! -f "$dir/.resolved" ]]; then
    cp homekit/{CMakeLists.txt,dependencies.lock} "$dir/"
    cp homekit/main/CMakeLists.txt "$dir/main/"
    (cd "$dir" && IDF_COMPONENT_MANAGER=1 idf.py -D IDF_TARGET=esp32c5 reconfigure)
    cmp homekit/dependencies.lock "$dir/dependencies.lock"
    touch "$dir/.resolved"
fi
# Avoid touching generated sources when the SDK input has not changed.
tmp=$(mktemp "$dir/.generated.XXXXXX")
trap 'rm -f "$tmp"' EXIT
update_source() {
    if ! cmp -s "$tmp" "$1"; then
        cp "$tmp" "$1"
    fi
}
# The C5 is single core. HTTP callbacks must yield to the priority-5 router.
http="$sdk/components/homekit/esp_hap_platform/src/hap_platform_httpd.c"
grep -q 'tskIDLE_PRIORITY+5' "$http"
sed 's/tskIDLE_PRIORITY+5/tskIDLE_PRIORITY+2/' "$http" > "$tmp"
update_source "$dir/httpd.c"
# The offline IDF build resolves dependencies by their short component names.
mkdir -p "$dir/offline"
for name in jsmn json_generator json_parser libsodium mdns; do
    target="../managed_components/espressif__$name"
    if [[ "$(readlink "$dir/offline/$name" || true)" != "$target" ]]; then
        ln -sfn "$target" "$dir/offline/$name"
    fi
done
# Matter already binds IPv6 UDP 5353 with SO_REUSEADDR. lwIP requires
# every participant to opt in, including Espressif's dual-stack raw PCB.
mdns="$dir/offline/mdns/mdns_networking_lwip.c"
[[ "$(grep -c 'if (udp_bind(s_pcb_main, IP_ANY_TYPE, MDNS_SERVICE_PORT)' "$mdns")" == 1 ]]
sed '/if (udp_bind(s_pcb_main, IP_ANY_TYPE, MDNS_SERVICE_PORT)/i\
    ip_set_option(s_pcb_main, SOF_REUSEADDR);
' "$mdns" > "$tmp"
update_source "$dir/homekit_mdns.c"
