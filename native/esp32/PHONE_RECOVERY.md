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

## Simulator-only phone leaf renewal

This experiment covers only the client leaf. It is absent from device builds
and the C5 component list. The server leaf and pinned CA never change.
The loopback fixture uses its own ephemeral issuer and the firmware CSR
signer. A real enrolled Mac currently holds the issuing key. The household
hub has no signing service and cannot run this experiment.

1. An existing, unrevoked mutual TLS peer sends its original signed CSR.
   The firmware checks the exact authorized certificate and CSR digest.
   Reusing the signed CSR is safe here because a fresh authenticated TLS
   connection proves possession. A CSR alone cannot authorize renewal.
2. With trusted time and at most 30 days remaining, validate both chains,
   key, identity, scope, validity and new serial. Save the offer in the
   encrypted fixture record before replying. Retries return identical DER.
3. The app adds the certificate for the existing key and stores the pending
   DER in the same Keychain item as its active selection. General requests
   still select the old leaf. Only the confirmation uses the candidate.
4. For less than 600 seconds from staging, the hub accepts confirmation by
   that candidate over mutual TLS. It replaces its owner record in a single
   file rename before acknowledging. The old leaf immediately loses access.
   Only the exact active leaf can repeat a successful confirmation.
5. The phone retries from the pending Keychain item if the reply was lost.
   One Keychain update selects the new certificate and clears pending state.
   Deleting the obsolete public certificate is separate from selecting it.

Run with a booted simulator, the toolchain Python, and LH_MBED_BUILD set
to the existing host Mbed TLS build directory.

```sh
python native/esp32/tests/renewal_checks.py
LH_TEST_RENEW=1 python native/esp32/tests/run_hub_simulator.py "$SIMULATOR_ID"
```

These tests serialize writers. Each request gets a fresh hub process. The
phone reloads Keychain records in one app process. Faults are injected
before writes and missing acknowledgements are represented by HTTP 503.
The simulator uses a software key. It does not test Secure Enclave,
flash power loss, or app termination.

Before production, provide a protected per-hub issuer and a migration for
existing enrollments without the CSR digest. Implement a versioned sealed
transaction with rollback protection, single-writer synchronization, safe
expiration and abandonment of pending offers, and orphan cleanup. A timed-out
offer fails closed in this experiment. Implement separate authenticated
server pin rollover before the earliest expiry and schedule both renewals.
Do not enable these routes on deployed hubs.
