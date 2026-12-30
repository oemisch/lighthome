#!/bin/zsh
set -eu
cd "${0:A:h}/.."
if ! command -v node >/dev/null; then
    export NVM_DIR="${NVM_DIR:-$HOME/.nvm}"
    [[ -s "$NVM_DIR/nvm.sh" ]] && source "$NVM_DIR/nvm.sh"
fi
d="$HOME/Library/Application Support/LightHome/esp32-admin"
admin_homekit() { node admin.mjs "$(cat "$d/ipv4")" "$d/admin.key" "$@"; }
rev=$(admin_homekit status | node -pe 'const s=JSON.parse(require("fs").readFileSync(0)); if (!s.running || s.pending) throw Error("Controller noch nicht bereit"); s.revision')
phase_homekit() { admin_homekit homekit-status "$rev" | node -pe 'const s=JSON.parse(require("fs").readFileSync(0)); s.paired?"paired":s.phase'; }
phase=$(phase_homekit)
if [[ "$phase" == expired ]]; then
    admin_homekit homekit-open "$rev" >/dev/null
elif [[ "$phase" == empty ]]; then
    echo "Der Mac erzeugt den Code und zeigt ihn in einem eigenen Fenster an."
    admin_homekit homekit-setup "$rev" >/dev/null
fi
for i in {1..20}; do
    case "$(phase_homekit)" in
        paired) echo "LightHome ist bereits gekoppelt."; exit 0 ;;
        online)
            if /usr/bin/python3 homekit/discovery.py; then
                echo "LightHome ist sichtbar. In Apple Home unter + → Gerät hinzufügen den QR-Code scannen."
                exit 0
            fi
            echo "Der ESP läuft, aber die Bridge ist über Bonjour noch nicht sichtbar. Bitte WLAN und Netzwerk prüfen."
            exit 1 ;;
        failed|empty) break ;;
    esac
    sleep 2
done
echo "Einrichtung noch nicht abgeschlossen. Bitte den HomeKit-Status prüfen."
exit 1
