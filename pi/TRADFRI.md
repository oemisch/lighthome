# IKEA TRÅDFRI gateway

LightHome can connect locally to the original IKEA TRÅDFRI gateway. It discovers dimmable lamps, tunable white or RGB lamps, and on/off outlets exposed by the gateway. Existing pairings stay in place.

From the terminal menu choose **TRÅDFRI-Gateway und Geräte**. Enter the local gateway address and the printed security code at the hidden prompt. The code is used for setup only. The client stores its generated identity and key in the private Pi state directory. Choose the inventory option to import a device, then enable it under **Lampen und Steckdosen freigeben**.

To read the inventory from the Pi shell:

```sh
export PATH="$HOME/.local/bin:$PATH"
export BADLICHT_STATE_DIR="$HOME/.local/share/badlicht/state"
node "$HOME/.local/share/badlicht/current/transport/tradfri-setup.mjs" liste
```

On/off outlets only accept power commands. A configured dim target must point to a dimmable lamp. A dimmable lamp that reports no tunable white or RGB capability will only receive dimming and power commands.
