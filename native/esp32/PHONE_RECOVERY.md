# Read-only phone access

## Certificate renewal readiness

`phone_renewal.py` is an offline policy check for public certificates. It never
loads keys, issues certificates, changes pins or writes to the ESP. Pass the
already trusted server leaf, phone leaf and client CA to `schedule` with
trusted, timezone-aware UTC. The proposed reminder is 30 days before the
earliest expiry. A missing validity overlap blocks the schedule. The current
issuer gives each leaf 365 days and the client CA 3,650 days, plus five minutes
of backdating.

For a proposed leaf, `eligible` requires a valid signature, the same P-256
public key and identity, unchanged extensions, a new serial and a later
expiry while both certificates are valid. Supply the original trusted
`client_ca` for a phone leaf. Omit it for a self-signed server leaf. A changed
address, compromised key, expired identity or CA change needs a separate
physical recovery process.

The ESP currently stores a create-only profile. The app pins the server
certificate, so a renewed certificate with the same key still changes the
pin. **Renewal is not deployed.** A future update must authenticate the
owner and both existing keys, check revocation and trusted time, then stage
the new identity and pin alongside the existing ones. Confirm mutual TLS
on the phone and after a reboot before retiring the old records. Preserve
the old valid path on interruption. Never clear the vault to renew access.

## Cold boot without internet

Automatic restoration requires Wi-Fi, active routing, confirmed firmware
and two verified HTTPS dates within ten seconds of each other and at or
above the sealed UTC floor. That floor cannot measure time spent without
power. Without fresh time the read-only phone service stays unavailable
after cold boot. Once synchronized, the firmware normally refreshes every
six hours and allows up to 48 hours within the same boot, subject to clock
consistency and certificate validity.

For temporary local recovery, use the existing authorized USB workflow with
verified UTC and the original matching profile. Its manual time lease lasts
20 minutes. Keep credentials private. For unattended offline recovery a
future design could use a provisioned local authenticated time source with
a fresh challenge, rollback checks and bounded response age. Keep this
separate from Matter commissioning and reject unverifiable time.

Run the synthetic checks from the repository root with the ESP toolchain
Python and `native/esp32/tests/test_phone_renewal.py`. No board or network
is required.
