# LightHome for macOS

Use the Codex **Run** action or run `./script/build_and_run.sh` from the repository root. This builds and opens `macos/dist/LightHome.app`. Building requires Swift 6 and the app targets macOS 14 or later. Run with `--demo` for a synthetic, offline preview. Close the preview before opening the connected app.

The app can use the existing LightHome `.local` SSH setup, including from the primary checkout when built in a worktree. Use **Connection** to choose a different setup folder or enter a destination from your SSH configuration. The Pi host key must already be trusted and your key must work without an interactive prompt. If setup files live in a protected folder such as Documents, macOS may ask whether LightHome can access that folder. Allow access to use those files, then use **Refresh** if the first request timed out.

- **Devices** shows the stored and running revisions, connection status, and last reported device contact. Refresh issues a new request.
- **Color profile** previews the white temperature curve and edits the RGB anchors. **Review Color Changes** validates the full candidate and shows its plan and effective profile. Saving uses the reviewed revision.
- **Configuration** exposes the full JSON for advanced changes such as assigning dimmer positions.
- **Backups** lists saved revisions and restores the selected revision after confirmation.

LightHome uses the existing SSH service and runs the existing agent CLI on demand. SSH and the CLI use memory during requests. Apply and restore update the stored configuration. Activate the saved revision separately using the deployment workflow for your running service. Pair Matter accessories from the app using the instructions below.

## Add and pair a device

Use **Add Device** to register a light, outlet, or dimmer and review it before saving. For Matter, the app opens a pairing sheet where you can enter a fresh Apple Home sharing code or read a Matter QR code from an image. Retry a saved accessory from **Add Device → Pair a Registered Matter Device**. You can scan directly with the camera in the [iPhone and iPad app](../ios/README.md).

The Pi needs a LightHome release with the `paaren-app` helper. It uses its existing on-network commissioner, so accessories that require Bluetooth for initial network setup must be put on Wi-Fi or Thread first. Native Pi releases still need a separately prepared snapshot to use the new pairing. For TRÅDFRI, use the device number from an already authorized gateway.

## Check an ESP without a Pi

On macOS 15 or later, choose **Settings → Check ESP…** in the sidebar outside demo mode. Follow the [mobile access setup](../native/esp32/MOBILE_PAIRING.md) over USB first. Enter the host from the server certificate, select the trusted server certificate or CA and your password-protected client PKCS#12, then enter its passphrase. The check reads only HTTPS GET /v1/config on port 8443. A verified response shows the saved revision and lamp count. Enter the passphrase again to retry. Changing the host clears the file selections.

The Mac uses memory-only identity import, available from macOS 15. It does not save credentials or switch the dashboard away from SSH. The check cannot start the firmware listener, pair devices or modify settings.
