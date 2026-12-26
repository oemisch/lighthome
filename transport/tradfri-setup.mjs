import { access, mkdir, writeFile } from "node:fs/promises";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { prompt } from "./engine.mjs";

process.umask(0o077);
// Scope this setting to the provisioning process. Never emit SDK debug data
// while the sticker code is in use.
delete process.env.DEBUG;
const { createTradfriClient, loadTradfriCredentials, tradfriDeviceType, tradfriLampState,
    validTradfriHost, withTradfriTimeout } = await import("./tradfri.mjs");

const state = process.env.BADLICHT_STATE_DIR ?? fileURLToPath(new URL("../.local/state/", import.meta.url));
const file = join(state, "tradfri-gateway.json");
const [mode, host, ...extra] = process.argv.slice(2);
if (extra.length || !(mode === "einrichten" && validTradfriHost(host) || mode === "liste" && host === undefined)) {
    console.error("Aufruf: node transport/tradfri-setup.mjs einrichten <Gateway-Adresse> | liste");
    process.exitCode = 2;
} else if (mode === "einrichten") {
    await provision();
} else {
    await inventory();
}

async function provision() {
    let client;
    let code;
    try {
        await mkdir(state, { recursive: true, mode: 0o700 });
        if (await access(file).then(() => true, error => {
            if (error.code === "ENOENT") return false;
            throw error;
        })) {
            console.log("TRÅDFRI-Zugang ist bereits eingerichtet. Zum Prüfen „liste“ verwenden.");
            return;
        }
        code = (await prompt("Sicherheitscode von der Unterseite des TRÅDFRI-Gateways eingeben. Eingabe bleibt unsichtbar. ", true)).trim();
        if (!/^[a-z0-9]{8,64}$/i.test(code)) {
            console.error("Bitte den aufgedruckten Sicherheitscode des Gateways eingeben.");
            process.exitCode = 2;
            return;
        }
        client = createTradfriClient(host, false);
        client.on("error", () => {});
        const { identity, psk } = await withTradfriTimeout(client.authenticate(code), 20_000);
        code = undefined;
        if (!identity || !psk) throw new Error("Keine Zugangsdaten erhalten.");
        await writeFile(file, JSON.stringify({ version: 1, host, identity, psk }) + "\n", {
            mode: 0o600, flag: "wx",
        });
        console.log("Lokaler TRÅDFRI-Zugang eingerichtet.");
    } catch {
        console.error("TRÅDFRI-Einrichtung fehlgeschlagen. Gateway-Adresse, Erreichbarkeit und Sicherheitscode prüfen.");
        process.exitCode = 1;
    } finally {
        code = undefined;
        client?.destroy();
    }
}

async function inventory() {
    let client;
    try {
        const { host: gatewayHost, identity, psk } = await loadTradfriCredentials(file);
        client = createTradfriClient(gatewayHost, false);
        client.on("error", () => {});
        await withTradfriTimeout(client.connect(identity, psk), 12_000);
        await withTradfriTimeout(client.observeDevices(), 18_000);
        const devices = Object.values(client.devices)
            .filter(tradfriDeviceType)
            .sort((left, right) => left.instanceId - right.instanceId);
        if (!devices.length) console.log("Das Gateway meldet derzeit keine Lampen oder Schaltsteckdosen.");
        for (const device of devices) {
            const state = tradfriLampState(device);
            const type = tradfriDeviceType(device);
            const isLight = type === "light";
            const label = isLight ? "Lampe" : "Steckdose";
            const name = String(device.name || device.deviceInfo?.modelNumber || label).replace(/[\x00-\x1f\x7f]/g, " ");
            const capability = isLight ? device.lightList[0].spectrum : "ein/aus";
            const status = state ? `${state.on ? "an" : "aus"}${isLight ? `, Stufe ${state.level}/254` : ""}` : "offline";
            console.log(`${device.instanceId}\t${name}\t${label}\t${capability}\t${status}`);
        }
    } catch {
        console.error("TRÅDFRI-Geräteliste konnte nicht gelesen werden. Einrichtung und Gateway-Verbindung prüfen.");
        process.exitCode = 1;
    } finally {
        client?.destroy();
    }
}
