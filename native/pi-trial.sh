#!/usr/bin/env bash
# Stage a trial privately on the configured Pi, with no system package changes.
set -euo pipefail
cd "$(dirname "$0")/.."
target=${BADLICHT_PI_TARGET:-$(cat .local/pi-target)}
ssh_flags=(
    -o BatchMode=yes -o ConnectTimeout=8 -o IdentitiesOnly=yes
    -i "${BADLICHT_SSH_IDENTITY:-.local/pi-identity}"
    -o "UserKnownHostsFile=${BADLICHT_SSH_KNOWN_HOSTS:-.local/pi-known-hosts}"
    -o StrictHostKeyChecking=yes
)

case "${1:-}" in
    stage)
        ssh "${ssh_flags[@]}" -- "$target" 'bash -se' <<'REMOTE'
umask 077
trial="$HOME/.cache/lighthome-native-trial"
install -d -m 700 "$trial" "$trial/debs" "$trial/deps"
export CARGO_HOME="$trial/cargo" RUSTUP_HOME="$trial/rustup"
toolchain=1.101.0
if [[ ! -x "$CARGO_HOME/bin/rustup" ]]; then
    cd "$trial"
    rustup_url=https://static.rust-lang.org/rustup/dist/aarch64-unknown-linux-gnu/rustup-init
    # Compare digests without assuming a filename format in the checksum response.
    curl -fsSL --retry 3 "$rustup_url" -o rustup-init
    expected=$(curl -fsSL --retry 3 "$rustup_url.sha256" | awk 'NR == 1 { print $1 }')
    actual=$(sha256sum rustup-init | awk '{ print $1 }')
    [[ "$expected" == "$actual" ]]
    chmod 700 rustup-init
    ./rustup-init -y --profile minimal --default-toolchain "$toolchain" --no-modify-path
    unlink rustup-init
else
    "$CARGO_HOME/bin/rustup" toolchain install "$toolchain" --profile minimal --no-self-update
fi
cd "$trial/debs"
apt-get download libcoap3-dev libcoap3t64 libssl-dev
for package in ./*.deb; do
    dpkg-deb --extract "$package" "$trial/deps"
done
"$CARGO_HOME/bin/rustc" --version
PKG_CONFIG_PATH="$trial/deps/usr/lib/aarch64-linux-gnu/pkgconfig" \
    pkg-config --modversion libcoap-3-openssl
REMOTE
        ;;
    build)
        backend=${2:-openssl}
        case "$backend" in openssl|gnutls) ;; *) exit 2 ;; esac
        # Explicit source list keeps local state and previous build output off the Pi.
        COPYFILE_DISABLE=1 tar -cf - Cargo.toml Cargo.lock src native/Cargo.toml \
            native/Cargo.lock native/src native/export-fabric.mjs native/tradfri/Cargo.toml native/tradfri/Cargo.lock \
            native/tradfri/build.rs native/tradfri/src \
            native/capabilities/Cargo.toml native/capabilities/src |
            ssh "${ssh_flags[@]}" -- "$target" "export LIGHTHOME_LIBCOAP_BACKEND=$backend"';' '
set -eu
umask 077
trial="$HOME/.cache/lighthome-native-trial"
install -d -m 700 "$trial/source"
tar -xf - -C "$trial/source"
export CARGO_HOME="$trial/cargo" RUSTUP_HOME="$trial/rustup"
export PATH="$CARGO_HOME/bin:$PATH"
export CARGO_TARGET_DIR="$trial/target"
export PKG_CONFIG_PATH="$trial/deps/usr/lib/aarch64-linux-gnu/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR="$trial/deps"
nice -n 10 cargo +1.101.0 build --manifest-path "$trial/source/native/Cargo.toml" --locked --release --features service -j 1
export LD_LIBRARY_PATH="$trial/deps/usr/lib/aarch64-linux-gnu"
ldd "$trial/target/release/lighthome-native"
install -d -m 700 "$trial/bin"
install -m 700 "$trial/target/release/lighthome-native" "$trial/bin/lighthome-native"
install -m 600 "$trial/source/native/export-fabric.mjs" "$trial/bin/export-fabric.mjs"
'
        ;;
    upload)
        [[ $# == 2 && -f "$2" ]]
        bundle=$(mktemp -d)
        trap 'rm -r -- "$bundle"' EXIT
        install -m 700 "$2" "$bundle/lighthome-native"
        install -m 600 native/export-fabric.mjs "$bundle/export-fabric.mjs"
        COPYFILE_DISABLE=1 tar -cf - -C "$bundle" lighthome-native export-fabric.mjs |
            ssh "${ssh_flags[@]}" -- "$target" '
set -eu
umask 077
trial="$HOME/.cache/lighthome-native-trial"
install -d -m 700 "$trial/bin"
tar -xf - -C "$trial/bin"
export LD_LIBRARY_PATH="$trial/deps/usr/lib/aarch64-linux-gnu"
ldd "$trial/bin/lighthome-native"
'
        ;;
    trial)
        revision=${2:-}
        seconds=${3:-}
        mode=${4:-}
        if [[ ! "$revision" =~ ^[0-9a-f]{64}$ || ! "$seconds" =~ ^[1-9][0-9]{0,3}$ ]] ||
           (( seconds > 3600 )) || [[ "$mode" != observe && "$mode" != active ]]; then
            echo "Usage: native/pi-trial.sh trial REVISION SECONDS observe|active" >&2
            exit 2
        fi
        ssh "${ssh_flags[@]}" -- "$target" bash -se -- "$revision" "$seconds" "$mode" <<'REMOTE'
umask 077
revision=$1
seconds=$2
mode=$3
trial="$HOME/.cache/lighthome-native-trial"
production="$HOME/.local/share/badlicht"
native="$trial/bin/lighthome-native"
launcher="$production/current/pi/run"
export PATH="$HOME/.local/bin:$PATH"
export LD_LIBRARY_PATH="$trial/deps/usr/lib/aarch64-linux-gnu"
[[ -x "$native" && -x "$launcher" && -d "$production/current/node_modules/@matter/main" ]]
exec 8>>"$trial/trial.lock"
flock -n 8
run=$(mktemp -d "$trial/run.XXXXXX")
restore=false
locked=false
pid=
cleanup() {
    local result=$1
    trap - EXIT HUP INT TERM
    if [[ -n "$pid" ]]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    if "$locked"; then
        flock -u 9 || result=1
        exec 9>&-
    fi
    if "$restore"; then
        if systemctl --user start badlicht.service && systemctl --user is-active --quiet badlicht.service; then
            echo "Legacy service active after trial"
        else
            echo "Legacy service did not return to active" >&2
            result=1
        fi
    fi
    if ! rm -r -- "$run"; then
        echo "Could not remove the private trial directory" >&2
        result=1
    fi
    exit "$result"
}
trap 'cleanup "$?"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
"$launcher" agent config > "$run/config.json"
read_revision() {
    node -e 'const {revision}=JSON.parse(require("node:fs").readFileSync(0,"utf8")); if (typeof revision !== "string") process.exit(1); console.log(revision)'
}
[[ "$(read_revision < "$run/config.json")" == "$revision" ]] || {
    echo "The configuration revision changed before the trial" >&2
    exit 1
}
install -m 600 "$trial/bin/export-fabric.mjs" "$run/export-fabric.mjs"
ln -s "$production/current/node_modules" "$run/node_modules"
if systemctl --user is-active --quiet badlicht.service; then
    cgroup=$(systemctl --user show badlicht.service --property=ControlGroup --value)
    {
        while IFS= read -r process; do
            cat "/proc/$process/smaps_rollup" 2>/dev/null || true
        done < "/sys/fs/cgroup$cgroup/cgroup.procs"
    } | awk '
        $1 == "Pss:" { pss += $2 }
        $1 == "SwapPss:" { swap += $2 }
        END { printf "Legacy service PSS: %d KiB, SwapPss: %d KiB\n", pss, swap }
    '
    restore=true
    systemctl --user stop badlicht.service
fi
exec 9>>"$production/state/launcher.lock"
flock -n 9
locked=true
"$launcher" agent config > "$run/config.json"
[[ "$(read_revision < "$run/config.json")" == "$revision" ]] || {
    echo "The configuration revision changed before the trial" >&2
    exit 1
}
set -o pipefail
node "$run/export-fabric.mjs" "$production/state/badlicht-fabric" |
    "$native" import-fabric "$run/fabric.json"
LIGHTHOME_TRACE_WHEELS=1 "$native" service-trial "$run/fabric.json" "$run/config.json" \
    "$production/state/tradfri-gateway.json" "$revision" "$seconds" "$mode" \
    >"$run/native.stdout" 2>"$run/native.stderr" &
pid=$!
deadline=$((SECONDS + seconds + 35))
peak=0
peak_swap=0
peak_tree=0
peak_tree_swap=0
ready_announced=false
collect_children() {
    local process=$1 file ids child
    local -a children=()
    for file in /proc/"$process"/task/*/children; do
        ids=$(cat "$file" 2>/dev/null || true)
        read -r -a children <<< "$ids"
        for child in "${children[@]}"; do
            cat "/proc/$child/smaps_rollup" 2>/dev/null || true
            collect_children "$child"
        done
    done
}
while kill -0 "$pid" 2>/dev/null; do
    if ! "$ready_announced" && grep -qx "Native trial devices ready" "$run/native.stdout"; then
        printf '%s\n' 'Native trial devices ready'
        ready_announced=true
    fi
    memory_report=$(cat "/proc/$pid/smaps_rollup" 2>/dev/null || true)
    memory=$(awk '
        $1 == "Pss:" { pss = $2 }
        $1 == "SwapPss:" { swap = $2 }
        END { printf "%d %d\n", pss, swap }
    ' <<< "$memory_report")
    read -r pss swap <<< "$memory"
    if [[ "$pss" =~ ^[0-9]+$ ]] && (( pss > peak )); then peak=$pss; fi
    if [[ "$swap" =~ ^[0-9]+$ ]] && (( swap > peak_swap )); then peak_swap=$swap; fi
    read -r tree_pss tree_swap <<< "$( { printf '%s\n' "$memory_report"; collect_children "$pid"; } | awk '
        $1 == "Pss:" { pss += $2 }
        $1 == "SwapPss:" { swap += $2 }
        END { printf "%d %d\n", pss, swap }
    ')"
    if (( tree_pss > peak_tree )); then peak_tree=$tree_pss; fi
    if (( tree_swap > peak_tree_swap )); then peak_tree_swap=$tree_swap; fi
    if (( SECONDS >= deadline )); then
        kill -KILL "$pid" 2>/dev/null || true
        break
    fi
    sleep 1
done
native_status=0
wait "$pid" || native_status=$?
pid=
awk '
    /^Lamp states confirmed: [0-9]+\/[0-9]+$/ ||
    /^Wheel subscriptions established: [0-9]+\/[0-9]+$/ { print }
    /^Wheel report received$/ { wheel_reports++ }
    /^Wheel event matched assigned targets$/ { matched++ }
    /^Wheel command acknowledged$/ { acknowledged++ }
    /^Wheel command failed$/ { failed++ }
    /^Wheel timing (Matter|TRADFRI): [0-9]+ [0-9]+ ms$/ { print }
    /^Matter wheel (priming events discarded|report rejected|report events):/ { print }
    /DTLS:.*handshake failure/ { dtls_failures++ }
    END {
        printf "Wheel reports received: %d, targeted: %d, commands acknowledged: %d, failed: %d\n", wheel_reports, matched, acknowledged, failed
        if (dtls_failures) printf "TRADFRI DTLS handshake alerts: %d\n", dtls_failures
    }
' "$run/native.stdout" "$run/native.stderr"
if [[ -s "$run/native.stderr" ]]; then
    printf 'Native diagnostics: %s stderr lines\n' "$(wc -l < "$run/native.stderr")"
fi
printf 'Native process peak PSS: %s KiB, SwapPss: %s KiB (1s samples)\n' "$peak" "$peak_swap"
printf 'Native process tree peak PSS: %s KiB, SwapPss: %s KiB (1s samples)\n' "$peak_tree" "$peak_tree_swap"
printf 'Native trial exit status: %s\n' "$native_status"
exit "$native_status"
REMOTE
        ;;
    *)
        echo "Usage: native/pi-trial.sh stage | build [openssl|gnutls] | upload BINARY | trial REVISION SECONDS observe|active" >&2
        exit 2
        ;;
esac
