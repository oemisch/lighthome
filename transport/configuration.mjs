import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import { join } from "node:path";

const defaultLamps = [{
    id: "lampe", peer: "lampe", name: "Türlicht", pairingName: "Türlicht (IKEA KAJPLATS GU10 WS 575 lm)",
}];
const defaultWheels = [{
    id: "rad", name: "BILRESA", pairingName: "Bad-BILRESA mit Scrollrad",
    positions: ["lampe", "lampe", "lampe"],
}];

const defaultColorProfile = {
    warmKelvin: null, brightKelvin: 3000, gamma: 1.2, rgbSplit: 0.4,
    rgb: [[255, 104, 18], [255, 152, 57], [255, 180, 119]],
};

const isId = value => typeof value === "string" && /^[a-z][a-z0-9-]{0,39}$/.test(value);
const isName = value => typeof value === "string" && value.trim().length > 0 && value.length <= 100 && !/[\p{Cc}]/u.test(value);
const isEndpoint = value => Number.isInteger(value) && value >= 1 && value <= 65534;
const own = (value, key) => Object.hasOwn(value, key);
const knownFields = (value, expected) => value && typeof value === "object" && !Array.isArray(value) &&
    Object.keys(value).every(key => expected.includes(key));

function numberInRange(value, min, max) {
    return Number.isFinite(value) && value >= min && value <= max;
}

function isKelvin(value) {
    return Number.isInteger(value) && numberInRange(value, 1000, 6500);
}

function validRgbAnchor(anchor) {
    return Array.isArray(anchor) && anchor.length === 3 &&
        Array.from(anchor).every(channel => Number.isInteger(channel) && numberInRange(channel, 0, 255)) &&
        anchor.some(channel => channel > 0);
}

function parseColorProfile(raw) {
    if (!knownFields(raw, Object.keys(defaultColorProfile))) {
        throw new Error("colorProfile akzeptiert warmKelvin, brightKelvin, gamma, rgbSplit und rgb.");
    }
    const profile = { ...defaultColorProfile, ...raw };
    const { warmKelvin, brightKelvin, gamma, rgbSplit, rgb } = profile;
    if ((warmKelvin !== null && !isKelvin(warmKelvin)) || !isKelvin(brightKelvin)) {
        throw new Error("warmKelvin und brightKelvin müssen ganze Kelvin-Werte von 1000 bis 6500 sein. warmKelvin darf null sein.");
    }
    if (warmKelvin !== null && warmKelvin > brightKelvin) {
        throw new Error("warmKelvin darf brightKelvin nicht überschreiten.");
    }
    if (!numberInRange(gamma, 0.1, 5) || !numberInRange(rgbSplit, 0.05, 0.95)) {
        throw new Error("gamma muss zwischen 0,1 und 5 liegen und rgbSplit zwischen 0,05 und 0,95.");
    }
    if (!Array.isArray(rgb) || rgb.length !== 3 || !Array.from(rgb).every(validRgbAnchor)) {
        throw new Error("rgb braucht drei Farbwerte mit je drei Ganzzahlen von 0 bis 255. Schwarz ist ungültig.");
    }
    return { ...profile, rgb: rgb.map(anchor => [...anchor]) };
}

export function profileCommand(profile) {
    const { warmKelvin, brightKelvin, gamma, rgbSplit, rgb } = parseColorProfile(profile);
    return ["profile", warmKelvin ?? 0, brightKelvin, gamma, rgbSplit, ...rgb.flat()].join(" ");
}

export function parseConfiguration(raw) {
    if (!knownFields(raw, ["lamps", "wheels", "includeBathroomDefaults", "colorProfile"]) ||
        (own(raw, "lamps") && !Array.isArray(raw.lamps)) ||
        (own(raw, "wheels") && !Array.isArray(raw.wheels)) ||
        (own(raw, "includeBathroomDefaults") && typeof raw.includeBathroomDefaults !== "boolean")) {
        throw new Error("Die Konfiguration erwartet Listen namens lamps und wheels.");
    }
    const colorProfile = parseColorProfile(own(raw, "colorProfile") ? raw.colorProfile : {});
    const defaults = raw.includeBathroomDefaults !== false;
    const lamps = new Map(defaults ? defaultLamps.map(lamp => [lamp.id, lamp]) : []);
    const wheels = new Map(defaults ? defaultWheels.map(wheel => [wheel.id, wheel]) : []);
    const assigned = new Set(defaults ? ["lampe:"] : []);
    const explicitWheels = new Set();
    for (const item of raw.lamps ?? []) {
        if (!knownFields(item, ["id", "name", "peer", "endpoint", "gatewayId", "enabled", "onOffOnly"]) ||
            !isId(item.id) || !isName(item.name) ||
            (own(item, "peer") && !isId(item.peer)) ||
            (own(item, "endpoint") && !isEndpoint(item.endpoint)) ||
            (own(item, "gatewayId") && (!Number.isSafeInteger(item.gatewayId) || item.gatewayId < 1 ||
                own(item, "peer") || own(item, "endpoint"))) ||
            (own(item, "enabled") && typeof item.enabled !== "boolean") ||
            (own(item, "onOffOnly") && typeof item.onOffOnly !== "boolean")) {
            throw new Error("Eine Lampe braucht eine gültige id und einen Namen.");
        }
        const { id, name, peer = id, endpoint, gatewayId, enabled = false, onOffOnly = false } = item;
        if (lamps.has(id) || (defaults && (id === "rad" || peer === "rad" || peer === "lampe"))) {
            throw new Error(`Doppelte oder reservierte Lampen-ID: ${id}.`);
        }
        const key = gatewayId ? `gateway:${gatewayId}` : `${peer}:${endpoint ?? ""}`;
        if (assigned.has(key) || (endpoint !== undefined && assigned.has(`${peer}:`)) ||
            (endpoint === undefined && [...assigned].some(value => value.startsWith(`${peer}:`)))) {
            throw new Error(`Jeder Matter-Endpunkt darf nur einer Lampe zugeordnet sein: ${id}.`);
        }
        assigned.add(key);
        lamps.set(id, { id, name, pairingName: name, peer, endpoint, gatewayId, enabled, onOffOnly });
    }
    const targetsValid = (target, action) => {
        if (target === null) return true;
        const ids = asTargetList(target);
        return ids.length >= 1 && ids.length <= 16 && new Set(ids).size === ids.length &&
            ids.every(id => isId(id) && lamps.has(id) && (action !== "dim" || !lamps.get(id).onOffOnly));
    };
    const positionValid = position => {
        if (!isSplitPosition(position)) return targetsValid(position, "dim");
        return knownFields(position, ["dim", "power"]) && (own(position, "dim") || own(position, "power")) &&
            (!own(position, "dim") || targetsValid(position.dim, "dim")) &&
            (!own(position, "power") || targetsValid(position.power, "power"));
    };
    for (const item of raw.wheels ?? []) {
        if (!knownFields(item, ["id", "name", "positions"]) || !isId(item.id) || !isName(item.name) ||
            !Array.isArray(item.positions) || item.positions.length !== 3 ||
            !item.positions.every(positionValid)) {
            throw new Error("Ein Dimmer braucht drei gültige Positionen. Reine Schaltgeräte gehören ins power-Ziel.");
        }
        if (explicitWheels.has(item.id) || lamps.has(item.id) || [...lamps.values()].some(lamp => lamp.peer === item.id)) {
            throw new Error(`Doppelte oder reservierte Dimmer-ID: ${item.id}.`);
        }
        explicitWheels.add(item.id);
        wheels.set(item.id, { ...item, pairingName: item.name });
    }

    const roles = new Map();
    for (const lamp of lamps.values()) {
        if (lamp.gatewayId) continue;
        const role = roles.get(lamp.peer) ?? { kind: "lamp", name: lamp.pairingName, lamps: [] };
        role.lamps.push(lamp);
        roles.set(lamp.peer, role);
    }
    for (const wheel of wheels.values()) roles.set(wheel.id, { kind: "wheel", name: wheel.pairingName });
    return { lamps, wheels, roles, colorProfile };
}

export async function loadConfiguration(stateDirectory) {
    let source;
    try {
        source = await readFile(join(stateDirectory, "devices.json"));
    } catch (error) {
        if (error.code !== "ENOENT") throw error;
        return { ...parseConfiguration({}), configRevision: "missing" };
    }
    return { ...parseConfiguration(JSON.parse(source.toString("utf8"))),
        configRevision: createHash("sha256").update(source).digest("hex") };
}

export function targetForEndpoint(wheel, endpoint) {
    if (!Number.isInteger(endpoint) || endpoint < 1 || endpoint > 9) return;
    const position = wheel.positions[Math.floor((endpoint - 1) / 3)];
    return positionTarget(position, endpoint % 3 === 0 ? "power" : "dim");
}

export function targetsForEndpoint(wheel, endpoint) {
    return asTargetList(targetForEndpoint(wheel, endpoint));
}

export function wheelTargetIds(wheel) {
    return new Set(wheel.positions.flatMap(position =>
        [...asTargetList(positionTarget(position, "dim")), ...asTargetList(positionTarget(position, "power"))]));
}

export function hasPowerGroup(wheel) {
    return wheel.positions.some(position => asTargetList(positionTarget(position, "power")).length > 1);
}

function isSplitPosition(position) {
    return position !== null && typeof position === "object" && !Array.isArray(position);
}

function positionTarget(position, action) {
    return isSplitPosition(position) ? position[action] ?? null : position;
}

function asTargetList(target) {
    return Array.isArray(target) ? target : target ? [target] : [];
}
