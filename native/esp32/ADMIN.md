# ESP maintenance over the LAN

The maintenance client uses Node.js 22.13+ and a device-specific key. It opens
one TLS 1.2 connection per command to TCP port 8444 on the ESP's IPv4 address.
The only permitted suite is `PSK-AES128-GCM-SHA256`. Both peers prove possession
of the key. Anyone with that key can install firmware. Keep the port local,
disable TLS debug and key logging, and keep the key off shared or synced drives.

The board needs the OTA partition layout, rollback-capable bootloader and
maintenance firmware before the first network update. A factory-only deployment
requires a USB migration. Enroll a fresh random 32-byte key once using the
USB-only `admin-provision` hidden input while Wi-Fi is ready. Feed its lowercase
hex encoding directly to that prompt from a trusted local provisioning tool.
Keep the original **binary** 32 bytes on the maintenance host in a private
directory outside Git. The file must have a single link, be owned by the
invoking account and have mode 0600 or 0400. Never pass the key as a CLI
argument or paste it into a log.

## Local and SSH access

From the repository root on the trusted host, run
`node native/esp32/admin.mjs HOST KEYFILE COMMAND [arguments]`.
For remote administration, use SSH to that host and run the same client there.
The ESP runs without the host between maintenance operations. The board does
not offer an SSH shell. For example, with a preconfigured SSH host alias,
substitute the actual local IPv4 address and paths.

```sh
ssh trusted-mac 'cd ~/Dev/lighthome && node native/esp32/admin.mjs 192.0.2.10 ~/.private/board.key status'
```

Each successful command prints one JSON record. Errors exit nonzero. After any
lost response, read `status` and `config` before deciding whether to retry.
A disconnect during a write can occur after the board committed the change.

## Configuration

1. Read `status`. Record the current revision, slot, lamp freshness mask and
   wheel subscription mask. Bit zero denotes the first configured slot. Wait
   until the running firmware is confirmed before changing configuration.
2. Read `config` privately. Edit only its `topology` object in a local file.
   Preserve unaffected roles, device identities, groups and the color curve.
3. Run `plan REV FILE` with that exact decimal revision. The client compacts
   the JSON and verifies the returned revision and SHA-256 digest. Check
   `changed`, lamp and wheel counts, `diff.colorProfile` and the candidate
   itself. If unchanged, finish here. A fresh plan supersedes the last one.
4. Run `stop` and poll `status` until `running` is false. Within the plan
   window run `apply REV HEX` with the reviewed digest. Read `config` again
   to verify the exact topology and new revision.
5. Run `rebind NEW_REV` to bind the saved boot record. Run `restart`
   separately to reboot. Verify the revision, expected masks and a physical
   wheel interaction after recovery.

## Firmware

1. Run automated tests and review the intended OTA application binary.
   `stage FILE` transfers just that binary to the inactive slot. Compare
   the returned digest with the intended build's SHA-256. Staging leaves
   the current firmware selected.
2. Run `stop`, then wait for `status` to show `running` false. Run
   `activate HEX` using the staged digest. This selects the image and reboots.
   A restart between staging and activation requires staging again.
3. Check `status` for the expected new slot, `pending` true, the original
   configuration revision, running controller and all expected device masks.
   Verify the controls. Run `confirm` only after a healthy boot and check
   that `pending` clears. A pending image is subject to bootloader rollback
   on reset. Keep USB recovery available during initial migration.

The SHA-256 digest binds the reviewed bytes to the operation. It supplies
no independent publisher signature. Only stage trusted local builds.

The confirmation window lasts four minutes from admin startup. If no
authenticated confirmation arrives, the trial reboots and the rollback
bootloader returns to the previous working application. Check the slot
again after an ambiguous response. Do not write to the active slot.

## Wheel responsiveness

Run `timings` to see per-transport counts, latest, mean and maximum
milliseconds since the oldest received event in a merged brightness burst.
Dispatch measures the start of the transport operation. Ack measures its
successful return. Readback measures the confirmed target. Failed counts
unsuccessful commands or confirmations. These RAM counters reset at boot.
They exclude wheel-to-controller radio delay and visible light transitions.

Use `radio` for the latest 96 numeric events. Each row gives boot-relative
milliseconds, event name and two numeric fields. A case_status event
records the received general and secure-channel status codes, which are
diagnostic hints only. Use `resume REV` to restart the saved, authorized
routes on the current Wi-Fi after a deliberate stop without rebooting.

A burst can contain multiple acknowledged writes and one final readback.
After each acknowledged wheel level, the worker accepts a new level for
up to 350 ms before reading back. It never advances the sample timestamp on
an acknowledgement. A stale baseline, a button press, and a diagnostic
trial cannot use that fast path. Interpret counts accordingly.
