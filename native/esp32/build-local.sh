#!/usr/bin/env bash
set -eo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
tools="$repo/target/esp32-toolchain"
export IDF_TOOLS_PATH="$tools/idf-tools"
export RUSTUP_HOME="$tools/rustup"
export CARGO_HOME="$tools/cargo"
export PATH="$CARGO_HOME/bin:$PATH"
if [[ ! -f "$repo/native/esp32/dependencies.lock" ||
      ! -f "$repo/native/esp32/managed_components/espressif__esp-zigbee-lib/idf_component.yml" ||
      ! -f "$repo/native/esp32/managed_components/espressif__esp-zboss-lib/idf_component.yml" ]]; then
    echo "Install the pinned dependencies with setup-toolchain.sh first." >&2
    exit 1
fi
# Ensure the installed component versions still match this project's pins.
for spec in espressif__esp-zigbee-lib:1.6.8 espressif__esp-zboss-lib:1.6.4; do
    component="${spec%:*}"
    version="${spec#*:}"
    manifest="$repo/native/esp32/managed_components/$component/idf_component.yml"
    grep -Eq "^version: ['\"]?${version//./\.}['\"]?[[:space:]]*$" "$manifest" || {
        echo "Unexpected cached version for $component (expected $version)." >&2
        exit 1
    }
done
# Use already installed, lockfile-pinned libraries. No registry discovery here.
export IDF_COMPONENT_MANAGER=0
. "$tools/esp-idf/export.sh"
exec "$repo/native/esp32/build.sh" "$@"
