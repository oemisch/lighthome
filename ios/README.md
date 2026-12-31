# LightHome for iPhone and iPad

LightHome runs on iOS and iPadOS 17 or later. Open `ios/LightHome.xcodeproj` in Xcode. Select the LightHome scheme. An iPhone or iPad requires a development signing team in Xcode. Use **Try Demo** for an offline preview, or launch with `--demo` and optionally `--color`.

## Connect to a Pi

1. Create a dedicated, unencrypted OpenSSH Ed25519 identity for the app. Authorize its **public** key for the Pi account that already runs LightHome. Use your existing SSH setup and a trusted transfer method to make the private key temporarily available in Files.
2. Open **Settings → SSH Connection**. Enter the Pi address, SSH port and username.
3. Paste the trusted Ed25519 **server host key** or its working `known_hosts` line from your established SSH connection. This is the Pi’s public host key. It is separate from the public key for the phone’s SSH identity.
4. Choose **Import SSH Identity** and select the private key file. The app stores it in the device’s Keychain without syncing it. Remove the temporary transfer copy after import. Choose **Save and Connect** and allow local network access if iOS prompts for it.

Device status and configuration load on demand over SSH. Saving validates and previews the full candidate, then uses the reviewed revision. Activate saved configuration separately using the workflow for your running service.

## Pair a Matter accessory

1. Choose **Add Device**, name the accessory, then review and save it. To retry a saved entry, use **Settings → Pair a Matter Accessory**.
2. Choose **Scan Matter QR Code** to use the camera. For a device already in Apple Home, turn on pairing mode in the accessory’s settings, copy the fresh Matter code, and paste it into the secure setup-code field.
3. Choose **Pair Accessory**. The app supplies the code only after the Pi opens its hidden terminal prompt over SSH. The Pi needs a LightHome release that includes the `paaren-app` helper.

The Pi pairs accessories it can discover on the local IP network. If a factory-new accessory needs Bluetooth to join Wi-Fi or Thread, get it onto the network first and use a fresh sharing code. Pairing adds the accessory to the Pi’s Matter fabric. Native Pi releases still need a separately prepared snapshot to use the new pairing.

## Add a hub with a QR code

In **Settings → ESP Connection → Scan Hub QR Code**, scan the LightHome
setup code shown on your trusted Mac, or the hub’s original setup label.
This option is also available with an existing connection. Keep the code
private.

Build 5 supports LH3 setup from a Mac on the same private network. The
temporary Mac address is used only for enrollment. Both addresses must
match the same pinned certificate. Confirmation and configuration use
the ESP address on port 8445 with mutual TLS. Original LH2 labels still
use the hub’s local name and port 8443. A successful scan selects the
new connection and keeps existing Keychain entries. Nearby suggestions
only fill the address and never change the port.

On port 8445, **Devices** checks the saved connection when you return to
the app. While visible, it refreshes once a minute and retries transient
failures after 2, 5, 10, 20 and then 30 seconds. When you need an immediate
check, use **Settings → ESP Connection → Reconnect**. This persistent
connection shows the inventory only. Accessory commissioning remains
available on the separate pairing service.

## Pair directly with an ESP controller

1. Follow the [ESP mobile pairing guide](../native/esp32/MOBILE_PAIRING.md)
   to enable the HTTPS listener and prepare a trusted server CA
   certificate (or pinned server certificate) and a dedicated clientAuth
   PKCS#12 identity. Match the requested hostname or IP address to the ESP
   certificate’s Subject Alternative Name.
2. On the iPhone or iPad, open **Settings → ESP Connection**. Enter the ESP
   address and HTTPS port (8443 by default), import the two credential files
   from Files, and enter the PKCS#12 passphrase. Allow local network access
   when iOS asks. Remove any temporary credential transfer copies after
   import. LightHome stores the credentials in this device’s Keychain.
3. Choose **Pair with ESP**, scan the accessory’s Matter QR, choose its
   commissioning mode, and follow the live progress. Wi-Fi mode needs the
   accessory network’s SSID and password. Thread mode needs its full
   Active Operational Dataset and a reachable Thread border router. Both
   modes require an ESP firmware build with BLE.
4. After the ESP confirms the peer, inspect its endpoints. Choose a verified
   lamp or outlet endpoint, enter a role ID, review the registration plan,
   and save. This applies the reviewed topology revision and digest. Start
   routing and authorize boot separately on the ESP.

The ESP requires trusted time and a board-owned fabric. Matter routing must
be stopped while pairing or inspecting. Keep the scanned payload and
network credentials out of support messages, logs, and saved configuration.

## Finding and checking a controller

In Settings → ESP Connection, choose **Find a nearby bridge** to look for
LightHome HomeKit advertisements for seven seconds. Selecting a result
fills the host field only. Keep the mobile HTTPS port and check that the
name matches the trusted certificate. Manual entry remains available for
controllers without a matching Bonjour name. Discovery does not prove that
mobile access is running or that the bridge is trusted.

**Check Saved Connection** reads the configuration revision over authenticated
HTTPS using the saved identity. If it fails, check the address, mobile access
window and credentials before choosing **Try Again**. No pairing is started.

## Run the client contract tests

From the repository root, run `swift test --package-path macos` or use
Product → Test in the shared LightHome scheme on an iPhone simulator.
Both targets compile the same synthetic fixtures in
`macos/Tests/LightHomeTests/ESPContractTests.swift`. The iOS test host
launches in demo mode. No paired controller or identity is needed.

For command-line simulator runs, set `SIMULATOR_ID` to an available iPhone
UDID from `xcrun simctl list devices available` and run

```sh
xcodebuild -project ios/LightHome.xcodeproj -scheme LightHome \
  -destination "id=$SIMULATOR_ID" -parallel-testing-enabled NO \
  -derivedDataPath ios/.build/DerivedData \
  -clonedSourcePackagesDirPath ios/.build/SourcePackages test
```

## Local Network recovery on iPhone

Follow [Apple TN3179](https://developer.apple.com/documentation/technotes/tn3179-understanding-local-network-privacy).
Only an explicit Bonjour policy denial shows the Settings action. A timeout,
generic offline error or zero search results does not prove a denial. The
diagnostic browse uses the declared service type and ignores all results.
The app retains the last inventory and keys. Only a successful authenticated
response can show an empty hub.

For physical acceptance on an already connected test iPhone, disable Local
Network for LightHome, return to Devices and refresh. Expect the Settings
action without a pairing prompt. Enable Local Network through that action
and return to the app. Expect the saved inventory to refresh automatically,
without scanning again. The simulator tests cover the decision and retry
policy only. They cannot validate the iOS privacy switch.

## Devices and favorites

Open a saved device and choose **Add to Favorites**. Enabled favorites move
to the first group on this iPhone. They are shown once and remain available
in the last loaded list during a transient outage. **Remove from Favorites**
returns the device to its original group. Preferences follow the saved host,
port, device kind and role ID. Changing the hub address starts a separate
list. No write to the ESP, Apple Home or a dimmer is involved.

Build 5 predates favorites. Its persistent phone route reads a saved snapshot
and confirms the authenticated connection. The separate administrative
listener has commissioning, inspection, reconciliation, operation tracking,
registration and Zigbee maintenance routes. Neither listener offers general
lamp power or live brightness. A profile, a HomeKit flag or a HomeKit
advertisement does not authorize an action in LightHome.

## Isolated power experiment

The new client shows Turn on and Turn off in a device sheet only for
supported direct Zigbee roles listed in the authenticated hub response
under powerTargets. The firmware contract is confined to the separate
[power test build](../native/esp32/ADMIN.md#scoped-phone-power-test-build).
Existing hubs omit the list. An offline sheet disables commands. A dispatch
receipt never updates the displayed lamp state. No automatic retry occurs.

In a verified persistent connection, Settings → ESP Connection → Manage
Connection offers the public access ID of the installed phone certificate.
Share this only with the intended owner. It proves no authority on its own.
No private key or hub password is shared.

With the existing host Mbed TLS build and a booted simulator, run from
the repository root using the toolchain Python.

```sh
cc -std=c11 -Wall -Wextra -Werror native/esp32/tests/power_lab_test.c \
  native/esp32/main/power_route.c -o "$TMPDIR/lh-power-test"
"$TMPDIR/lh-power-test"
LH_TEST_POWER=1 LH_TEST_RENEW=1 python native/esp32/tests/run_hub_simulator.py "$SIMULATOR_ID"
```

Set LH_MBED_BUILD to the host build directory first. The fixture authenticates
the phone through mutual TLS. Its synthetic owner grants and revokes access
between requests. The firmware C grant, parser and route checks run in
the fixture. The radio, vault and projection callbacks are stubs. The
separate vault tests exercise the sealed records. Real routing, feedback,
internal heap and wheel latency still need hardware verification.

The lab returns HTTP 409 with `scope_changed` when a valid phone submits
a previously granted action after the owner has withdrawn permission.
With HTTP 403 the simulator reported a client certificate error (-1206).
The app blocks further actions in the sheet on a scope conflict. It never
replaces a credential in response to a power error.
