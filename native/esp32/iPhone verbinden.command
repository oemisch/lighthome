#!/bin/bash
set -euo pipefail
umask 077
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
cd "$(dirname "$0")/../.."
home="$HOME/Library/Application Support/LightHome/esp32-admin"
py=target/esp32-toolchain/idf-tools/python_env/idf5.5_py3.9_env/bin/python
ports=(/dev/cu.usbmodem*)
if [[ ${#ports[@]} != 1 || ! -c "${ports[0]}" ]]; then
    echo 'Bitte nur den LightHome ESP per USB anschließen.'
    exit 1
fi
render="$(mktemp -d)"
trap 'rm -f "$render/PhoneCode"; rmdir "$render"' EXIT
swiftc native/esp32/PhoneCode.swift -o "$render/PhoneCode"
"$render/PhoneCode" --ready || exit 0
echo 'Verbinde mit dem ESP …'
ip="$(cat "$home/ipv4")"
node native/esp32/admin.mjs "$ip" "$home/admin.key" status >/dev/null
"$py" native/esp32/phone_setup.py "${ports[0]}" "$ip" "$home/phone-readonly" "$render/PhoneCode"
