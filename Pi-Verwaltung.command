#!/bin/bash
set -euo pipefail

project=$(cd -- "$(dirname -- "$0")" && pwd -P)
local_setup="$project/.local"
configured_target=''
if [[ -f "$local_setup/pi-target" ]]; then
    IFS= read -r configured_target < "$local_setup/pi-target" || true
fi
target=${BADLICHT_PI_TARGET:-${configured_target:-$(id -un)@lighthome.local}}
if [[ ! "$target" =~ ^[a-zA-Z0-9_][a-zA-Z0-9_.-]*@[a-zA-Z0-9][a-zA-Z0-9.-]*$ ]]; then
    echo "BADLICHT_PI_TARGET muss Benutzer und Host enthalten." >&2
    exit 2
fi
identity=${BADLICHT_SSH_IDENTITY:-$local_setup/pi-identity}
known=${BADLICHT_SSH_KNOWN_HOSTS:-$local_setup/pi-known-hosts}
flags=(-o ConnectTimeout=8)
case "${1:-menu}" in
    menu) [[ $# -le 1 ]] || exit 2; flags+=(-t) ;;
    paaren) [[ $# -eq 2 ]] || exit 2; flags+=(-t) ;;
    agent) flags+=(-T -o BatchMode=yes) ;;
    *) echo "Aufruf: Pi-Verwaltung.command [menu | paaren ID | agent BEFEHL]" >&2; exit 2 ;;
esac
for argument in "$@"; do
    [[ "$argument" =~ ^[a-z0-9-]+$ ]] || { echo "Ungültiges Argument." >&2; exit 2; }
done
if [[ -f "$identity" ]]; then flags+=(-i "$identity" -o IdentitiesOnly=yes); fi
if [[ -f "$known" ]]; then flags+=(-o "UserKnownHostsFile=$known" -o StrictHostKeyChecking=yes); fi
remote='~/.local/share/badlicht/current/pi/run'
if [[ $# -eq 0 ]]; then set -- menu; fi
exec ssh "${flags[@]}" -- "$target" "$remote $*"
