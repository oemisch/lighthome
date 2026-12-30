# ESP mobile and SSH pairing

The board exposes the same API to a mobile client and to the SSH bridge. The
ESP owns the Matter fabric and talks directly to the accessory. Registration
adds a verified Matter lamp or outlet endpoint to the saved topology. It
preserves existing assignments and `colorProfile`. Service start and boot
authorization are separate operations.

## Enable a bench session

1. Follow [first-board acceptance](FIRST_BOARD.md) through Wi-Fi and protected
   vault provisioning. Create the board-owned fabric. Stop Matter routing.
   The BLE firmware is required for factory-new Wi-Fi and Thread accessories.
2. Prepare a server certificate with a DNS or IP SAN matching the board address
   that clients will use. Use a server leaf issued directly by the CA loaded on
   the clients, or a pinned self-signed server leaf. Use a separate, dedicated
   client CA and one clientAuth certificate per authorized app or SSH host.
   Protect private keys and keep the CA keys offline. For mobile clients, store
   the client private key in the platform key store and require server trust
   and hostname verification. A device's Matter QR carries no admin authority.
3. Set verified current UTC with `commission-time-set`. Run `mobile-start` on
   the board's native USB console. Enter the server certificate, client CA
   certificate, and server private key as separate compact DER-hex lines at
   the hidden prompts, with terminal local echo disabled. Each DER input is
   capped at 1536 bytes. The listener uses port 8443, stays in RAM, and serves
   requests during the trusted clock's 20-minute validity window. Renew time
   from the console as needed. Check `mobile-status` and use `mobile-stop`
   to close access when finished.

The server authenticates every connection with mutual TLS. Setup material
goes in the HTTPS body, is copied into the existing commissioning job, and
is wiped from application buffers. Client software should discard it after
submission and omit it from arguments, logs, telemetry, and saved state.
The listener is an explicitly enabled local administration service for the
bench. Automatic provisioning, unattended clock, and client revocation
beyond changing the dedicated client CA are outside this checkpoint.

## API for the mobile client

Use HTTPS on port 8443. POST bodies are flat UTF-8 JSON with
`Content-Type: application/json`. Send printable characters as UTF-8 literals
with normal quote, backslash, and slash escapes. UIDs and config revisions
are decimal strings so they round-trip without JSON number precision loss.
Generate a random 32-character lowercase hex operation ID for each start.

| Method and path | Request or result |
| --- | --- |
| POST `/v1/pair` | `id`, `mode`, `qr`. Modes are `network`, `wifi` (also `ssid`, `password`), or `thread` (also `dataset`, the full Active Operational Dataset in hex). |
| GET `/v1/operation?id=ID` | Operation state, mode, numeric commissioning stage and trust step, cancellation state, and peer node when available. |
| POST `/v1/cancel` | `id`. Cancellation is cooperative. A durable success wins a late cancellation. |
| GET `/v1/peers` | Board-owned public peer ledger with confirmed and pending node IDs. |
| POST `/v1/reconcile` | `id`, `node`. For completion pending, wait at least three minutes from the failed attempt before using the existing node ID. |
| POST `/v1/inspect` | `id`, `node`. Poll until an authenticated inventory succeeds. The result lists endpoint number, capability flags and strongest verified profile. |
| GET `/v1/config` | Current `revision` and saved `topology`, or null for an empty board. |
| POST `/v1/register/plan` | `revision`, `node`, integer `endpoint`, verified `profile`, role ID `name`, and the `inspection` operation ID. The response includes the planned role and digest. |
| POST `/v1/register/apply` | Planned `revision`, `digest`. Returns the saved revision. |

Show `running`, `succeeded`, `failed` and `cancelled` as distinct states.
A queued response uses HTTP 202. A repeat with a recently seen operation ID
returns the existing result. The eight latest operations are held in RAM.
After a lost response, poll by ID and consult the durable peer ledger before
resubmitting. For stage meanings, see [commissioning diagnostics](README.md#isolated-on-network-commissioning-experimental).
Thread commissioning requires a reachable external border router.

Register only an endpoint with a verified `white`, `rgb`, `level` or `outlet`
profile. The RGB capability flag (64) describes advertised color support.
Registration requires a successful readback with the matching profile.
The inspection is valid for five minutes. Review the proposed role
and apply the returned digest and revision explicitly. The current workflow
uses the board-owned fabric and rejects imported boot identities. After
registration, retain the saved peer and configure groups and boot separately.

## Agent access over SSH

Install the project's Python bridge on a trusted host with network access to
the board. Use normal SSH host-key verification. Keep that host's dedicated
client certificate and owner-only private key outside Git. The bridge
validates the ESP certificate and DNS or IP SAN.

```sh
ssh -t trusted-host 'python3 /path/to/ssh-pairing.py --host esp.example --trust /path/to/board-ca.pem --cert /path/to/admin.pem --key /path/to/admin.key pair wifi'
```

Provide the scanned QR and network material only at the hidden terminal
prompts. The bridge prints the public operation ID before prompting. Use
`status ID`, `inspect NODE`, `config`, `plan REV NODE ENDPOINT PROFILE NAME INSPECTION`
and `apply REV DIGEST` with the same connection options. These public commands
also work over noninteractive SSH. The board does not run SSH. Both the app
and bridge use the board's authenticated HTTPS API.

## Zigbee admission on an existing coordinator

The app can offer a separate Zigbee action alongside the Matter camera.
These six HTTPS operations share the [agent maintenance policy](ADMIN.md#migration-adapter-contract)
and firmware implementation with the binary admin client. Each uses POST
with just the current decimal revision string, for example `{"revision":"1"}`.
A successful response contains `ok=true` and the matching revision. Keep
network and device identifiers private. Never submit a Matter QR here.

| Path under `/v1/zigbee/` | Response |
| --- | --- |
| `status` | `started`, `ready`, `channel`, `failure`, `remaining_ms`, `result` |
| `resume` | Same fields. Restore only an existing coordinator and poll until ready. |
| `inventory` | `coordinator`, `pan`, `previous` (16-digit lowercase hex strings, empty previous if none) |
| `open` | Status with a single bounded window of up to 60 seconds |
| `close` | Status with zero remaining time |
| `probe` | `coordinator`, `pan`, `ieee`, `endpoint`, `profile` (1 white, 2 level, 3 outlet, 4 RGB) |

Use one operator across app, agent and USB. Arrange a maintenance pause
before resume, inventory, open or probe. A conflict (409) requires checking
the controller and current revision. Never automatically repeat open after
a timeout. Record the initial inventory, open once, prompt for the device's
physical pairing mode and poll status. Close on announcement or cancellation.
Results 0 through 4 mean none, empty, one, ambiguous and unresolved respectively.
Only continue on 2 after closing. Compare the second inventory and probe on
the same boot. Require the same network and a new address matching the probe.
Allow up to 80 seconds for probe. Confirm the physical device before assigning
a role. A probe cannot save a role or migrate a hub device.

These operations require the bench listener described above. They do not
provide initial network formation, install-code entry, automatic controller
pause/restart or a Zigbee registration screen. Use the existing migration
review process for role changes. Matter registration remains Matter-only.

### Optional manual entry for devices already on the network

An authenticated GET /v1/config may advertise the boolean manual11. Only
when true, POST /v1/pair can carry exactly id, mode "network", and manual
instead of qr. The manual field is a string of 11 ASCII digits preserving
leading zeros. Never put it in a URL, log, command line or durable store.
The Rust parser validates the checksum, passcode and standard commissioning
flow before discovery using a short discriminator. No QR conversion.
Long codes, mixed fields, Wi-Fi and Thread provisioning are excluded from
this extension. An accepted operation still requires status confirmation.
After a lost response check the existing operation ID before any new attempt.

## USB-authorized phone invitation for an existing controller (internal builds 4 and 5)

On the provisioning Mac, use **iPhone verbinden.command** with the trusted
C5 on USB, its console idle, an active saved route and the existing private
admin key and IPv4 record. The local toolchain needs pyserial, cryptography,
Swift and Node. Keep the Mac, phone and ESP on the same trusted private LAN.
Allow the temporary incoming connection on the Mac. Scan only from the
trusted Mac screen in **Settings → ESP Connection → Scan Hub QR Code**.
Keep the QR private. Closing the window stops issuance.

The Mac provisions a separate read-only CA and a pinned TLS server identity
via hidden USB prompts. It stores keys under the user-only phone-readonly
directory beside the existing admin key. This development tool relies on
the security of that local account and USB connection. No private client
key leaves the phone. One 120-second window admits one distinct signed
request, up to five attempts. A new window authorizes another phone.
An issued certificate survives ESP reboots with the build 5 firmware. Closing
the QR does not revoke a certificate. There is no per-phone revocation yet.

The ESP authenticates the phone on TCP 8445 and accepts only empty
POST /setup/confirm and GET /v1/config for the current route snapshot.
It does not expose accessory commissioning or change saved ownership.
The full admin listener on 8443 and this inventory listener are mutually
exclusive. TCP 8444 stays reserved for existing authenticated maintenance.

The provisioning launcher now uses mobile-remember with USB UTC and three
hidden inputs. The ESP creates a separate authenticated, encrypted vault
record for the server certificate, its key and the phone CA public certificate.
Only an identical record can be reused. The CA signing key stays on the Mac.
The original mobile-phone command remains a transient 20-minute bench tool.
The phone service never arms the commissioning lease. Only use this flow
on a trusted network and a controller with the protected vault key.

After boot the C5 waits for the saved route, Wi-Fi and confirmed firmware.
It uses the sealed UTC minimum as a provisional date for normal certificate
verification, then requires two independent verified HTTPS Date headers
within ten seconds (Google, Apple, Cloudflare). Only a random cache buster
is sent, with no home, device or phone data. Failed time checks retry.
The listener uses a six-hour refresh interval and stops serving after
48 hours without a valid refresh. A power loss requires fresh network time
before serving. Long offline periods can invalidate the saved provisional
date for current web certificates. Use the original provisioning Mac and
identity to re-establish verified time if necessary.

Keep the ESP IPv4 address stable. The server and phone certificates expire
after one year. Address migration, certificate rotation and individual
revocation are not automatic. Preserve previous credentials.
