import { NodeConnectionState } from "@matter/main";
import { ColorControlClient } from "@matter/main/behaviors/color-control";
import { LevelControlClient } from "@matter/main/behaviors/level-control";
import { OnOffClient } from "@matter/main/behaviors/on-off";
import { SwitchClient } from "@matter/main/behaviors/switch";

const lampClusters = [OnOffClient, LevelControlClient];
const reportedLampClusters = [...lampClusters, ColorControlClient];
const eventKinds = new Map([
    ["initialPress", 1],
    ["multiPressOngoing", 5],
    ["multiPressComplete", 6],
]);

function endpointsOf(peer) {
    return [...peer.endpoints];
}

export function lampEndpoint(peer, number, onOffOnly = false) {
    const required = onOffOnly ? [OnOffClient] : lampClusters;
    const matches = endpointsOf(peer).filter(ep => required.every(cluster => ep.behaviors.has(cluster)));
    return number === undefined ? (matches.length === 1 ? matches[0] : undefined) :
        matches.find(endpoint => endpoint.number === number);
}

export function lampEndpoints(peer) {
    return endpointsOf(peer).filter(ep => lampClusters.every(cluster => ep.behaviors.has(cluster)));
}

export function wheelEndpoints(peer) {
    return Array.from({ length: 9 }, (_, i) => i + 1).filter(number =>
        peer.endpoints.has(number) && peer.endpoints.for(number).behaviors.has(SwitchClient));
}

export function stateOf(endpoint, onOffOnly = false) {
    if (!endpoint) return;
    const on = endpoint.stateOf(OnOffClient).onOff;
    if (onOffOnly) return switchState(on);
    const level = endpoint.stateOf(LevelControlClient).currentLevel;
    return lampState(on, level, colorState(endpoint));
}

export async function freshStateOf(endpoint, onOffOnly = false) {
    if (!endpoint) return;
    if (onOffOnly) {
        const state = await endpoint.get({ onOff: ["onOff"] });
        return switchState(state.onOff?.onOff);
    }
    const color = colorState(endpoint);
    const capabilities = colorTypes(color);
    const selector = {
        onOff: ["onOff"],
        levelControl: ["currentLevel"],
    };
    if (color) {
        selector.colorControl = ["colorMode"];
        if (capabilities.ct) selector.colorControl.push("colorTemperatureMireds");
        if (capabilities.xy) selector.colorControl.push("currentX", "currentY");
        if (capabilities.hs) selector.colorControl.push("currentHue", "currentSaturation");
    }
    const state = await endpoint.get(selector);
    return lampState(state.onOff?.onOff, state.levelControl?.currentLevel, { ...color, ...state.colorControl });
}

function switchState(on) {
    return typeof on === "boolean" ? { on, level: 0, mired: 0 } : undefined;
}

function colorState(endpoint) {
    return endpoint.behaviors.has(ColorControlClient) ? endpoint.stateOf(ColorControlClient) : undefined;
}

function isMired(value) {
    return Number.isInteger(value) && value >= 1 && value <= 65279;
}

function colorTypes(color) {
    const capabilities = color?.colorCapabilities ?? color?.featureMap;
    return {
        xy: capabilities?.xy === true,
        hs: capabilities?.hueSaturation === true,
        ct: capabilities?.colorTemperature ?? isMired(color?.colorTemperatureMireds),
    };
}

function lampState(on, level, color) {
    if (typeof on !== "boolean" || !Number.isInteger(level) || level < 0 || level > 254) return;
    const { xy, hs, ct } = colorTypes(color);
    if (!color || !(xy || hs || ct)) return { on, level, mired: 0 };
    const rgb = xy || hs;
    const inColorMode = rgb && color.colorMode !== undefined && color.colorMode !== 2;
    const mired = ct && !inColorMode && isMired(color.colorTemperatureMireds) ? color.colorTemperatureMireds : 0;
    const minMired = ct && isMired(color.colorTempPhysicalMinMireds) ? color.colorTempPhysicalMinMireds : ct ? 333 : 0;
    let maxMired = ct && isMired(color.colorTempPhysicalMaxMireds) ? color.colorTempPhysicalMaxMireds : ct ? 454 : 0;
    if (ct && maxMired < minMired) maxMired = minMired;
    return {
        on, level, mired, rgb, minMired, maxMired,
        colorKey: inColorMode ? JSON.stringify([color.colorMode, color.currentX, color.currentY,
            color.currentHue, color.currentSaturation]) : undefined,
    };
}

export function isLampChange(change, endpoint) {
    return change.kind === "update" && change.endpoint === endpoint &&
        reportedLampClusters.some(cluster => change.behavior.id === cluster.id);
}

export function wheelEvent(change) {
    if (change.kind !== "event" || change.behavior.id !== SwitchClient.id) return;
    const endpoint = change.endpoint.number;
    const kind = eventKinds.get(change.event.propertyName);
    if (!kind || endpoint < 1 || endpoint > 9) return;
    const count = kind === 1 ? 0 : kind === 5 ?
        change.payload?.currentNumberOfPressesCounted : change.payload?.totalNumberOfPressesCounted;
    if (!Number.isInteger(count) || count < 0 || count > 255) return;
    return { endpoint, kind, number: BigInt(change.number), count };
}

export function isConnected(peer) {
    return peer.lifecycle.connectionState === NodeConnectionState.Connected;
}

export async function writeLamp(endpoint, { kind, value }, onOffOnly = false) {
    if (onOffOnly && kind !== "power") throw new Error("Ein Schaltgerät akzeptiert nur An/Aus.");
    const options = { transitionTime: 0, optionsMask: {}, optionsOverride: {} };
    switch (kind) {
        case "power": {
            const commands = endpoint.commandsOf(OnOffClient);
            return value ? commands.on() : commands.off();
        }
        case "level":
            return endpoint.commandsOf(LevelControlClient).moveToLevelWithOnOff({
                level: value, ...options,
            });
        case "temperature":
            return endpoint.commandsOf(ColorControlClient).moveToColorTemperature({
                colorTemperatureMireds: value, ...options,
            });
        case "rgb": {
            const properties = colorTypes(colorState(endpoint));
            const commands = endpoint.commandsOf(ColorControlClient);
            if (properties.xy) return commands.moveToColor({ ...rgbToXy(value), ...options });
            if (properties.hs) return commands.moveToHueAndSaturation({ ...rgbToHs(value), ...options });
            throw new Error("Die Lampe meldet keine RGB-Fähigkeit.");
        }
        default:
            throw new Error("Unbekannter Lampenbefehl");
    }
}

export function rgbToXy(rgb) {
    const [r, g, b] = rgb.map(value => {
        const c = value / 255;
        return c <= 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055) ** 2.4;
    });
    const x = 0.4124564 * r + 0.3575761 * g + 0.1804375 * b;
    const y = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
    const z = 0.0193339 * r + 0.1191920 * g + 0.9503041 * b;
    const total = x + y + z;
    if (!total) throw new RangeError("Schwarz hat keine Farbkoordinaten.");
    return { colorX: Math.round(65536 * x / total), colorY: Math.round(65536 * y / total) };
}

function rgbToHs([r, g, b]) {
    const high = Math.max(r, g, b);
    const low = Math.min(r, g, b);
    const span = high - low;
    if (!span) return { hue: 0, saturation: 0 };
    const segment = high === r ? (g - b) / span : high === g ? 2 + (b - r) / span : 4 + (r - g) / span;
    return { hue: Math.round((segment + 6) % 6 * 254 / 6), saturation: Math.round(span * 254 / high) };
}
