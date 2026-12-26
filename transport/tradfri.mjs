import { constants } from "node:fs";
import { open } from "node:fs/promises";
import { isIP } from "node:net";
import sdk from "node-tradfri-client";

const { Accessory, AccessoryTypes, TradfriClient } = sdk;
const coldestMired = 250;
const warmestMired = 454;
const devicesResource = "15001";

export function validTradfriHost(host) {
    // The SDK expects an IPv4 address or host name and adds the port itself.
    return typeof host === "string" && (isIP(host) === 4 ||
        /^[a-z0-9](?:[a-z0-9-]{0,62})(?:\.[a-z0-9](?:[a-z0-9-]{0,62}))*\.local\.?$/i.test(host));
}

function validId(id) {
    return Number.isSafeInteger(id) && id > 0;
}

function readLight(accessory) {
    if (accessory?.type !== AccessoryTypes.lightbulb || accessory.lightList?.length !== 1) return;
    return accessory.lightList[0];
}

function readPlug(accessory) {
    if (accessory?.type !== AccessoryTypes.plug || accessory.plugList?.length !== 1) return;
    return accessory.plugList[0];
}

export function tradfriDeviceType(accessory) {
    return readLight(accessory) ? "light" : readPlug(accessory) ? "plug" : undefined;
}

function rgbFromHueSaturation(hue, saturation) {
    if (!Number.isFinite(hue) || !Number.isFinite(saturation) || saturation < 0 || saturation > 100) return;
    const sector = ((hue % 360 + 360) % 360) / 60;
    const chroma = saturation / 100;
    const intermediate = chroma * (1 - Math.abs(sector % 2 - 1));
    const channels = [
        [chroma, intermediate, 0],
        [intermediate, chroma, 0],
        [0, chroma, intermediate],
        [0, intermediate, chroma],
        [intermediate, 0, chroma],
        [chroma, 0, intermediate],
    ][Math.floor(sector)];
    return channels.map(channel => Math.round((channel + 1 - chroma) * 255));
}

export function tradfriLampState(accessory) {
    if (accessory?.alive === false) return;
    const plug = readPlug(accessory);
    if (plug && typeof plug.onOff === "boolean") {
        return { on: plug.onOff, level: 0, mired: 0, dimmable: false };
    }
    const lamp = readLight(accessory);
    if (!lamp || typeof lamp.onOff !== "boolean" ||
        !Number.isFinite(lamp.dimmer) || lamp.dimmer < 0 || lamp.dimmer > 100) return;
    const state = { on: lamp.onOff, level: Math.round(lamp.dimmer / 100 * 254), mired: 0 };
    if (lamp.spectrum === "white" && Number.isFinite(lamp.colorTemperature) &&
        lamp.colorTemperature >= 0 && lamp.colorTemperature <= 100) {
        state.minMired = coldestMired;
        state.maxMired = warmestMired;
        state.mired = Math.round(coldestMired + (warmestMired - coldestMired) * lamp.colorTemperature / 100);
    } else if (lamp.spectrum === "rgb") {
        state.rgb = true;
        // Hue and saturation are the gateway's actual RGB state. The SDK's
        // hex-color property can be a default when the gateway omitted it.
        const color = rgbFromHueSaturation(lamp.hue, lamp.saturation);
        if (color) state.color = color;
    }
    return state;
}

export function tradfriOperation(state, { kind, value }) {
    if (!state) throw new Error("Die TRÅDFRI-Lampe hat keinen aktuellen Zustand.");
    if (kind === "power" && (value === 0 || value === 1)) {
        return { onOff: value === 1 };
    }
    if (state.dimmable === false) throw new Error("Die TRÅDFRI-Steckdose unterstützt nur Ein und Aus.");
    if (kind === "level" && Number.isInteger(value) && value >= 1 && value <= 254) {
        return { onOff: true, dimmer: value / 254 * 100, transitionTime: 0 };
    }
    if (kind === "temperature" && state.mired > 0 && !state.rgb && Number.isFinite(value)) {
        const mired = Math.min(warmestMired, Math.max(coldestMired, value));
        return { colorTemperature: (mired - coldestMired) / (warmestMired - coldestMired) * 100, transitionTime: 0 };
    }
    if (kind === "rgb" && state.rgb && Array.isArray(value) && value.length === 3 &&
        value.every(channel => Number.isInteger(channel) && channel >= 0 && channel <= 255)) {
        return { color: value.map(channel => channel.toString(16).padStart(2, "0")).join(""), transitionTime: 0 };
    }
    throw new Error("Der Befehl passt nicht zu den Fähigkeiten der TRÅDFRI-Lampe.");
}

export function withTradfriTimeout(operation, milliseconds = 6000) {
    let timer;
    const timeout = new Promise((_, reject) => {
        timer = setTimeout(() => reject(new Error("Zeitlimit für TRÅDFRI-Gateway erreicht.")), milliseconds);
    });
    return Promise.race([operation, timeout]).finally(() => clearTimeout(timer));
}

export async function loadTradfriCredentials(path) {
    const file = await open(path, constants.O_RDONLY | constants.O_NOFOLLOW);
    try {
        const stat = await file.stat();
        if (!stat.isFile() || (stat.mode & 0o077) !== 0 || stat.size > 4096 ||
            (process.getuid && stat.uid !== process.getuid())) {
            throw new Error("Die TRÅDFRI-Zugangsdaten brauchen eine private Datei des Dienstbenutzers.");
        }
        let record;
        try {
            record = JSON.parse(await file.readFile("utf8"));
        } catch {
            throw new Error("Datei der TRÅDFRI-Zugangsdaten enthält ungültiges JSON.");
        }
        if (record?.version !== 1 || !validTradfriHost(record.host) ||
            typeof record.identity !== "string" || !record.identity ||
            typeof record.psk !== "string" || !record.psk) {
            throw new Error("Die TRÅDFRI-Zugangsdaten sind unvollständig.");
        }
        return record;
    } finally {
        await file.close();
    }
}

export function createTradfriClient(host, watchConnection = true) {
    if (!validTradfriHost(host)) throw new Error("TRÅDFRI benötigt eine IPv4-Adresse oder einen .local-Namen.");
    return new TradfriClient(host, {
        // The SDK debug log can include operational details, so the application logs
        // only its own bounded error messages and never forwards SDK payloads.
        customLogger: () => {},
        watchConnection: watchConnection ? { maximumConnectionAttempts: 1 } : false,
    });
}

export function connectTradfri({
    credentials, onReport, onError = () => {},
    createClient = createTradfriClient, retryMs = 10_000,
}) {
    const accessories = new Map();
    let client;
    let retryTimer;
    let closed = false;
    let continuity = 0;

    function publish(accessory) {
        if (!validId(accessory?.instanceId)) return;
        const id = accessory.instanceId;
        const state = tradfriLampState(accessory);
        if (state) accessories.set(id, accessory);
        else if (!accessories.delete(id)) return;
        onReport(id, state);
    }

    function invalidate() {
        continuity++;
        const ids = [...accessories.keys()];
        accessories.clear();
        for (const id of ids) onReport(id, undefined);
        return ids;
    }

    function reset(source) {
        if (closed || client !== source) return;
        client = undefined;
        source?.destroy();
        invalidate();
        onError();
        retryTimer = setTimeout(start, retryMs);
    }

    async function readFresh(source, id) {
        if (client !== source || closed || !validId(id)) return;
        const generation = continuity;
        const observed = accessories.get(id);
        const reply = await withTradfriTimeout(source.request(`${devicesResource}/${id}`, "get"));
        if (client !== source || closed || generation !== continuity) return;
        // A more recent observation can race the GET, including an offline event.
        if (accessories.get(id) !== observed) return accessories.get(id);
        if (reply.code !== "2.05" || !reply.payload || typeof reply.payload !== "object") return;
        const accessory = new Accessory().parse(reply.payload).fixBuggedProperties().createProxy();
        if (accessory.instanceId === id) return accessory;
    }

    async function start() {
        if (closed) return;
        let source;
        try {
            source = createClient(credentials.host);
            client = source;
            const watched = new Set();
            source.on("device updated", accessory => {
                if (client !== source || closed) return;
                if (tradfriDeviceType(accessory) && validId(accessory.instanceId)) watched.add(accessory.instanceId);
                publish(accessory);
            });
            source.on("device removed", id => {
                if (client !== source || closed) return;
                watched.delete(id);
                if (accessories.delete(id)) onReport(id, undefined);
            });
            source.on("error", () => reset(source));
            source.on("give up", () => reset(source));
            const lost = () => { if (client === source && !closed) invalidate(); };
            source.on("connection lost", lost);
            source.on("gateway offline", lost);
            source.on("connection alive", () => {
                if (client !== source || closed) return;
                // A failed ping can recover while existing observers remain active.
                // Establish a fresh baseline even if the bulb itself did not change.
                for (const id of watched) {
                    if (accessories.has(id)) continue;
                    void readFresh(source, id).then(accessory => {
                        if (client === source && !closed && accessory && watched.has(id) && !accessories.has(id)) {
                            publish(accessory);
                        }
                    }).catch(() => {});
                }
            });
            await withTradfriTimeout(source.connect(credentials.identity, credentials.psk), 12_000);
            if (client === source && !closed) await withTradfriTimeout(source.observeDevices(), 18_000);
        } catch {
            reset(source);
        }
    }

    // The caller can attach lamp runtimes before the first report is delivered.
    retryTimer = setTimeout(start, 0);

    return {
        readLamp(id) {
            return tradfriLampState(accessories.get(id));
        },
        async refreshLamp(id) {
            if (client && accessories.has(id)) return tradfriLampState(await readFresh(client, id));
        },
        async writeLamp(id, command) {
            const accessory = accessories.get(id);
            const source = client;
            if (!source || closed) throw new Error("Das TRÅDFRI-Gateway ist nicht verbunden.");
            const operation = tradfriOperation(tradfriLampState(accessory), command);
            // Force level/on-off together since successive notches can be sent
            // before a new observation returns from the gateway.
            const force = command.kind === "level" || command.kind === "power";
            const write = readPlug(accessory) ? source.operatePlug.bind(source) : source.operateLight.bind(source);
            await withTradfriTimeout(write(accessory, operation, force));
        },
        close() {
            closed = true;
            clearTimeout(retryTimer);
            const source = client;
            client = undefined;
            accessories.clear();
            source?.destroy();
        },
    };
}
