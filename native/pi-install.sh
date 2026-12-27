#!/usr/bin/env bash
# Install or upgrade the staged native build using the existing Pi service and pairings.
set -euo pipefail
cd "$(dirname "$0")/.."
action=${1:-}
revision=${2:-}
case "$action" in
    install|upgrade)
        [[ $# == 2 && "$revision" =~ ^([0-9a-f]{64}|missing)$ ]] || {
            echo "Usage: native/pi-install.sh $action EXPECTED_REVISION" >&2
            exit 2
        }
        ;;
    rollback|rollback-native)
        [[ $# == 1 ]] || { echo "Usage: native/pi-install.sh $action" >&2; exit 2; }
        ;;
    *)
        echo "Usage: native/pi-install.sh {install|upgrade} EXPECTED_REVISION | {rollback|rollback-native}" >&2
        exit 2
        ;;
esac
target=${BADLICHT_PI_TARGET:-$(cat .local/pi-target)}
ssh_flags=(
    -o BatchMode=yes -o ConnectTimeout=8 -o IdentitiesOnly=yes
    -i "${BADLICHT_SSH_IDENTITY:-.local/pi-identity}"
    -o "UserKnownHostsFile=${BADLICHT_SSH_KNOWN_HOSTS:-.local/pi-known-hosts}"
    -o StrictHostKeyChecking=yes
)

ssh "${ssh_flags[@]}" -- "$target" bash -se -- "$action" "${revision:-none}" <<'REMOTE'
umask 077
action=$1
revision=$2
trial="$HOME/.cache/lighthome-native-trial"
production="$HOME/.local/share/badlicht"
state="$production/state"
launcher="$production/current/pi/run"
releases="$production/native-releases"
health="$state/runtime-status.json"
unit=badlicht.service
dropdir="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/$unit.d"
dropin="$dropdir/90-lighthome-native.conf"
previous="$dropdir/.lighthome-previous-native"
export PATH="$HOME/.local/bin:$PATH"

install -d -m 700 "$trial"
exec 8>>"$trial/trial.lock"
flock -n 8

read_revision() {
    /usr/bin/python3 -c 'import json,sys; print(json.load(sys.stdin)["revision"])'
}

write_override() {
    local name=$1 expected=$2
    cat <<UNIT
# Managed by LightHome native/pi-install.sh
[Service]
Environment="LD_LIBRARY_PATH=%h/.local/share/badlicht/native-releases/$name/lib"
ExecStart=
ExecStart=/usr/bin/flock --no-fork --nonblock "%h/.local/share/badlicht/state/launcher.lock" "%h/.local/share/badlicht/native-releases/$name/lighthome-native" serve "%h/.local/share/badlicht/native-releases/$name/fabric.json" "%h/.local/share/badlicht/native-releases/$name/config.json" "%h/.local/share/badlicht/state/tradfri-gateway.json" "$expected" "%h/.local/share/badlicht/state/runtime-status.json"
UNIT
}

override_release() {
    local file=$1 name expected
    local pattern='^Environment="LD_LIBRARY_PATH=%h/\.local/share/badlicht/native-releases/(release\.[a-zA-Z0-9]{8})/lib"$'
    [[ -f "$file" && ! -L "$file" ]] || return 1
    [[ "$(sed -n '3p' "$file")" =~ $pattern ]] || return 1
    name=${BASH_REMATCH[1]}
    [[ -x "$releases/$name/lighthome-native" && -f "$releases/$name/fabric.json" ]] || return 1
    expected=$(read_revision < "$releases/$name/config.json") || return 1
    [[ "$expected" =~ ^([0-9a-f]{64}|missing)$ ]] || return 1
    # A managed header alone is insufficient to identify a rollback target.
    cmp -s -- "$file" <(write_override "$name" "$expected") || return 1
    printf '%s\n' "$releases/$name"
}

wait_native_ready() {
    local selected=$1 expected=$2 attempts=${3:-90} attempt active_pid
    for ((attempt=0; attempt<attempts; attempt++)); do
        active_pid=$(systemctl --user show "$unit" --property=MainPID --value) || return 1
        if [[ "$active_pid" =~ ^[1-9][0-9]*$ ]] &&
            [[ "$(readlink -f "/proc/$active_pid/exe" || true)" == "$selected/lighthome-native" ]] &&
            /usr/bin/python3 - "$selected/config.json" "$health" "$expected" "$active_pid" <<'PYHEALTH'
import json
import sys

config, health, revision, pid = sys.argv[1:]
try:
    with open(config) as stream:
        effective = json.load(stream)["effective"]
    expected = {(lamp["id"], "lamp") for lamp in effective["lamps"] if lamp.get("enabled", True)}
    expected.update((wheel["id"], "wheel") for wheel in effective["wheels"])
    with open(health) as stream:
        status = json.load(stream)
    connected = {(row["id"], row["kind"]) for row in status["devices"] if row["status"] == "connected"}
    if status["pid"] == int(pid) and status["configRevision"] == revision and expected <= connected:
        print(f"Native LightHome connected all {len(expected)} enabled devices")
        sys.exit(0)
except (OSError, ValueError, KeyError, TypeError):
    pass
sys.exit(1)
PYHEALTH
        then
            return 0
        fi
        if systemctl --user is-failed --quiet "$unit"; then
            return 1
        fi
        sleep 2
    done
    return 1
}

start_installed_service() {
    # Instant failures may have used up the systemd start limit.
    systemctl --user reset-failed "$unit" 2>/dev/null || true
    systemctl --user start "$unit"
}

if [[ "$action" == rollback ]]; then
    [[ -f "$dropin" && ! -L "$dropin" ]] || {
        echo "No managed native service override is installed" >&2
        exit 1
    }
    [[ "$(head -n 1 "$dropin")" == '# Managed by LightHome native/pi-install.sh' ]]
    saved=$(mktemp "$dropdir/.lighthome-rollback.XXXXXX")
    moved=false
    restored=false
    recover_rollback() {
        local result=$1
        trap - EXIT HUP INT TERM
        set +e
        if "$restored"; then
            rm -f -- "$saved"
            exit "$result"
        fi
        if "$moved" && [[ -s "$saved" ]]; then
            echo "Legacy start failed. Restoring the native service override." >&2
            systemctl --user stop "$unit"
            mv -fT -- "$saved" "$dropin" || exit 1
            systemctl --user daemon-reload || exit 1
        else
            rm -f -- "$saved"
        fi
        systemctl --user start "$unit" || exit 1
        exit "$result"
    }
    trap 'recover_rollback "$?"' EXIT
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
    systemctl --user stop "$unit"
    moved=true
    mv -fT -- "$dropin" "$saved"
    systemctl --user daemon-reload
    systemctl --user start "$unit"
    systemctl --user is-active --quiet "$unit"
    restored=true
    echo "Legacy LightHome service restored"
    exit 0
fi

if [[ "$action" == rollback-native ]]; then
    current_release=$(override_release "$dropin") || {
        echo "No managed native service override is installed" >&2
        exit 1
    }
    prior_release=$(override_release "$previous") || {
        echo "No valid previous native release is available" >&2
        exit 1
    }
    [[ "$prior_release" != "$current_release" ]]
    current_revision=$(read_revision < "$current_release/config.json")
    prior_revision=$(read_revision < "$prior_release/config.json")
    [[ "$prior_revision" == "$current_revision" &&
        "$("$launcher" agent config | read_revision)" == "$current_revision" ]] || {
        echo "The previous native release uses a different configuration revision" >&2
        exit 1
    }
    saved=$(mktemp "$dropdir/.lighthome-rollback.XXXXXX")
    pending=$(mktemp "$dropdir/.lighthome-native.XXXXXX")
    stopped=false
    swapped=false
    committed=false
    recover_native_rollback() {
        local result=$1
        trap - EXIT HUP INT TERM
        set +e
        if ! "$committed" && "$stopped"; then
            if "$swapped"; then
                systemctl --user stop "$unit"
                mv -fT -- "$saved" "$dropin" && systemctl --user daemon-reload || {
                    echo "Could not restore the original native override" >&2
                    exit 1
                }
            fi
            if start_installed_service && wait_native_ready "$current_release" "$current_revision"; then
                echo "Original native LightHome service restored" >&2
            else
                echo "Could not verify the original native service after rollback failed" >&2
                exit 1
            fi
        fi
        rm -f -- "$saved" "$pending"
        exit "$result"
    }
    trap 'recover_native_rollback "$?"' EXIT
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
    cp -- "$dropin" "$saved"
    cp -- "$previous" "$pending"
    stopped=true
    systemctl --user stop "$unit"
    swapped=true
    mv -fT -- "$pending" "$dropin"
    systemctl --user daemon-reload
    start_installed_service
    wait_native_ready "$prior_release" "$prior_revision" || {
        echo "Previous native release failed the device checks" >&2
        exit 1
    }
    # Keep a way back if the new choice is later found to be unsuitable.
    cp -- "$saved" "$pending"
    mv -fT -- "$pending" "$previous"
    committed=true
    echo "Previous native LightHome service restored"
    exit 0
fi

current_release=
if [[ "$action" == upgrade ]]; then
    current_release=$(override_release "$dropin") || {
        echo "No managed native service override is installed" >&2
        exit 1
    }
    [[ "$(read_revision < "$current_release/config.json")" == "$revision" ]] || {
        echo "The installed native configuration revision differs from the requested revision" >&2
        exit 1
    }
    active_pid=$(systemctl --user show "$unit" --property=MainPID --value)
    [[ "$active_pid" =~ ^[1-9][0-9]*$ &&
        "$(readlink -f "/proc/$active_pid/exe")" == "$current_release/lighthome-native" ]]
else
    [[ ! -e "$dropin" && ! -L "$dropin" ]] || {
        echo "A native service override is already installed. Use upgrade for an existing native installation." >&2
        exit 1
    }
    [[ -f "$trial/bin/export-fabric.mjs" ]]
    [[ "$(systemctl --user show "$unit" --property=ExecStart --value)" == *'/pi/run dienst'* ]]
fi
[[ -x "$launcher" && -x "$trial/bin/lighthome-native" ]]
systemctl --user is-active --quiet "$unit"
install -d -m 700 "$releases" "$dropdir"
release=$(mktemp -d "$releases/release.XXXXXXXX")
release_name=${release##*/}
stopped=false
overridden=false
locked=false
committed=false
pending=
saved_override=
previous_pending=
cleanup() {
    local result=$1
    trap - EXIT HUP INT TERM
    set +e
    if "$locked"; then
        flock -u 9
        exec 9>&-
    fi
    if [[ -n "$pending" ]]; then rm -f -- "$pending"; fi
    if [[ -n "$previous_pending" ]]; then rm -f -- "$previous_pending"; fi
    if ! "$committed"; then
        if "$overridden"; then
            systemctl --user stop "$unit"
            if [[ -n "$saved_override" ]]; then
                if ! mv -fT -- "$saved_override" "$dropin"; then
                    echo "Could not restore the previous native override. Both release directories were retained." >&2
                    exit 1
                fi
                saved_override=
            elif ! rm -f -- "$dropin"; then
                echo "Could not remove the native override. Both release directories were retained." >&2
                exit 1
            fi
            if ! systemctl --user daemon-reload; then
                echo "Could not reload the previous service definition. Both release directories were retained." >&2
                exit 1
            fi
        fi
        if "$stopped"; then
            if [[ -n "$current_release" ]]; then
                if start_installed_service && wait_native_ready "$current_release" "$revision"; then
                    echo "Previous native LightHome service restored after failed cutover" >&2
                else
                    echo "Could not verify the previous native service. Both release directories were retained." >&2
                    exit 1
                fi
            elif start_installed_service && systemctl --user is-active --quiet "$unit"; then
                echo "Legacy LightHome service restored after failed cutover" >&2
            else
                echo "Could not restore the legacy service. Both release directories were retained." >&2
                exit 1
            fi
        fi
        rm -r -- "$release"
    fi
    if [[ -n "$saved_override" ]]; then rm -f -- "$saved_override"; fi
    exit "$result"
}
trap 'cleanup "$?"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

install -d -m 700 "$release/lib"
install -m 700 "$trial/bin/lighthome-native" "$release/lighthome-native"
install -m 600 "$trial/deps/usr/lib/aarch64-linux-gnu/libcoap-3-gnutls.so.3" \
    "$release/lib/libcoap-3-gnutls.so.3"
loader_report=$(LD_LIBRARY_PATH="$release/lib" ldd "$release/lighthome-native")
[[ "$loader_report" == *'libcoap-3-gnutls.so.3 => '* && "$loader_report" != *'not found'* ]] || {
    echo "The staged binary is missing a library or does not use the tested GnuTLS backend" >&2
    exit 1
}
export LD_LIBRARY_PATH="$release/lib"

"$launcher" agent config > "$release/config.json"
[[ "$(read_revision < "$release/config.json")" == "$revision" ]] || {
    echo "The configuration revision changed before cutover" >&2
    exit 1
}
extract_candidate() {
    /usr/bin/python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin)["raw"]))' < "$release/config.json"
}
extract_candidate | "$launcher" agent validate | /usr/bin/python3 -c \
    'import json,sys; sys.exit(0 if json.load(sys.stdin).get("valid") is True else 1)'
extract_candidate | "$launcher" agent plan | /usr/bin/python3 -c '
import json,sys
plan=json.load(sys.stdin)
assert plan.get("changed") is False
assert plan.get("expectedRevision") == plan.get("proposedRevision") == sys.argv[1]
print("Existing agent configuration validated. No configuration edits.")
' "$revision"

# Prepare the drop-in before stopping the old controller. It is not loaded until
# renamed to the .conf path. flock keeps the launcher lock across exec.
pending=$(mktemp "$dropdir/.lighthome-native.XXXXXX")
write_override "$release_name" "$revision" > "$pending"

if [[ -n "$current_release" ]]; then
    saved_override=$(mktemp "$dropdir/.lighthome-previous.XXXXXX")
    cp -- "$dropin" "$saved_override"
    # The operational identity is imported only on the initial legacy cutover.
    install -m 600 "$current_release/fabric.json" "$release/fabric.json"
    install -m 600 "$current_release/config.json" "$release/config.json"
    "$release/lighthome-native" validate-fabric < "$release/fabric.json"
else
    install -m 600 "$trial/bin/export-fabric.mjs" "$release/export-fabric.mjs"
    ln -s -- "$production/current/node_modules" "$release/node_modules"
fi
stopped=true
systemctl --user stop "$unit"
exec 9>>"$state/launcher.lock"
flock -n 9
locked=true
if [[ -n "$current_release" ]]; then
    [[ "$("$launcher" agent config | read_revision)" == "$revision" ]] || {
        echo "The configuration revision changed before native cutover" >&2
        exit 1
    }
else
    "$launcher" agent config > "$release/config.json"
    [[ "$(read_revision < "$release/config.json")" == "$revision" ]] || {
        echo "The configuration revision changed before fabric import" >&2
        exit 1
    }
    node "$release/export-fabric.mjs" "$state/badlicht-fabric" | \
        "$release/lighthome-native" import-fabric "$release/fabric.json"
    rm -- "$release/export-fabric.mjs" "$release/node_modules"
fi

overridden=true
mv -T -- "$pending" "$dropin"
pending=
systemctl --user daemon-reload
flock -u 9
exec 9>&-
locked=false
start_installed_service
wait_native_ready "$release" "$revision" || {
    echo "The native service did not confirm all enabled devices" >&2
    exit 1
}
[[ "$("$launcher" agent config | read_revision)" == "$revision" ]] || {
    echo "The configuration revision changed while the native service was starting" >&2
    exit 1
}
if [[ -n "$saved_override" ]]; then
    previous_pending=$(mktemp "$dropdir/.lighthome-previous.XXXXXX")
    cp -- "$saved_override" "$previous_pending"
    mv -fT -- "$previous_pending" "$previous"
    previous_pending=
    committed=true
    echo "Updated native LightHome service is active. The previous native release is retained for rollback."
else
    committed=true
    echo "Native LightHome service is active. The legacy release is retained for rollback."
fi
REMOTE
