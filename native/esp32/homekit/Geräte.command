#!/bin/zsh
set -eu
cd "${0:A:h}"
if ! command -v node >/dev/null; then
    export NVM_DIR="${NVM_DIR:-$HOME/.nvm}"
    [[ -s "$NVM_DIR/nvm.sh" ]] && source "$NVM_DIR/nvm.sh"
fi
if ! command -v node >/dev/null; then
    echo "Für die Geräteauswahl wird Node.js benötigt."
    exit 1
fi
exec node devices.mjs
