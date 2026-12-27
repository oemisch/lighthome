#!/usr/bin/env bash
# Run only the synthetic test. Never invoke the service launcher.
set -euo pipefail
cd "$(dirname "$0")/../.."
target=${BADLICHT_PI_TARGET:-$(cat .local/pi-target)}
ssh -o BatchMode=yes -o ConnectTimeout=8 -o IdentitiesOnly=yes \
    -i "${BADLICHT_SSH_IDENTITY:-.local/pi-identity}" \
    -o "UserKnownHostsFile=${BADLICHT_SSH_KNOWN_HOSTS:-.local/pi-known-hosts}" \
    -o StrictHostKeyChecking=yes -- "$target" '
    set -eu
    dir=$(mktemp -d)
    trap '\''rm -rf "$dir"'\'' EXIT
    cd "$dir"
    cat > probe
    chmod 700 probe
    ./probe --list | grep -Fx "probe::memory: test"
    for pairs in 1 7 7 7; do
        echo "Pairs $pairs"
        RUST_LOG=error PAIRS=$pairs RUST_MIN_STACK=8388608 timeout 30 ./probe --exact probe::memory --nocapture
    done
' < target/matter-probe/probe
