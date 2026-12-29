// Offline host utility: logical configuration + newly observed device identities.
// Neither input contains credentials; this never opens a serial port or network.
import { readFile } from "node:fs/promises";
import { pathToFileURL } from "node:url";
import { parseConfiguration, targetsForEndpoint } from "../../transport/configuration.mjs";
import { verifyMigrationInventory } from "./migration-inventory.mjs";

const object = value => value !== null && typeof value === "object" && !Array.isArray(value);
const fields = (value, allowed) => object(value) && Object.keys(value).every(key => allowed.includes(key));
const require = (condition, message) => { if (!condition) throw new Error(message); };
export const nodeId = value => {
    require(typeof value === "string" && /^[0-9]{1,20}$/.test(value), "Expected decimal Matter node string");
    const id = BigInt(value);
    require(id > 0n && id <= 0xffffffefffffffffn, "Invalid operational Matter node");
    return id.toString();
};
function assignments(items, roles, allowed) {
    require(Array.isArray(items) && items.length === roles.size, "Provide one mapping for every role");
    const result = new Map();
    for (const item of items) {
        require(fields(item, allowed) && roles.has(item.id) && !result.has(item.id), "Unknown, duplicate or invalid role mapping");
        result.set(item.id, item);
    }
    return result;
}
function defaultBridgeEndpoint({peer, endpoint}) {
    // Must match the firmware projection: FNV-1a over the canonical
    // most-significant-byte-first IEEE bytes and one Zigbee endpoint byte.
    const bytes = Buffer.from(peer.ieee, "hex");
    let hash = 0x811c9dc5;
    for (const byte of bytes) hash = Math.imul(hash ^ byte, 0x01000193);
    hash = Math.imul(hash ^ endpoint, 0x01000193);
    return 2 + (hash >>> 0) % 65533;
}

function validateBridgeEndpoints(lamps) {
    if (!lamps.some(lamp => lamp.bridgeEndpoint !== undefined)) return;
    const endpoints = new Map();
    for (const lamp of lamps) {
        if (lamp.peer.type !== "zigbee") continue;
        const explicit = lamp.bridgeEndpoint !== undefined;
        const endpoint = lamp.bridgeEndpoint ?? defaultBridgeEndpoint(lamp);
        const prior = endpoints.get(endpoint);
        require(prior === undefined || (!explicit && !prior), "Duplicate bridge endpoint");
        endpoints.set(endpoint, explicit);
    }
}

export function migrateTopology(source, mapping, evidence) {
    // An agent config snapshot contains raw and effective; recompute effective
    // locally rather than trusting a possibly inconsistent derived section.
    const raw = object(source) && Object.hasOwn(source, "raw") ? source.raw : source;
    const { lamps, wheels, colorProfile } = parseConfiguration(raw);
    require(lamps.size <= 16 && wheels.size <= 8, "Topology exceeds ESP32 capacity");
    require(fields(mapping, ["lamps", "wheels"]), "Expected lamps and wheels mappings");
    const lampMap = assignments(mapping.lamps, lamps, ["id", "peer", "endpoint", "profile", "bridgeEndpoint"]);
    const wheelMap = assignments(mapping.wheels, wheels, ["id", "node"]);
    const endpoints = new Set(), lampNodes = new Set(), wheelNodes = new Set();
    const out = {lamps: [], wheels: [], colorProfile};
    for (const [id, lamp] of lamps) {
        const {peer, endpoint, profile, bridgeEndpoint} = lampMap.get(id);
        require(object(peer), "Expected explicit physical peer");
        let address;
        if (peer.type === "zigbee") {
            require(fields(peer, ["type", "ieee"]) && typeof peer.ieee === "string" &&
                /^[0-9a-f]{16}$/i.test(peer.ieee) && !/^(0{16}|f{16})$/i.test(peer.ieee), "Invalid Zigbee IEEE address");
            address = {type: "zigbee", ieee: peer.ieee.toLowerCase()};
        } else if (peer.type === "tradfri") {
            require(fields(peer, ["type", "id"]) && Number.isInteger(peer.id) &&
                peer.id > 0 && peer.id <= 0xffffffff && peer.id === lamp.gatewayId && endpoint === 1,
                "Expected the original TRADFRI gateway ID and endpoint 1");
            // The inventory document covers Matter and direct Zigbee only.
            require(evidence === undefined, "Gateway peers require separate live gateway verification");
            address = {type: "tradfri", id: peer.id};
        } else {
            require(peer.type === "matter" && fields(peer, ["type", "node"]), "Invalid Matter peer");
            address = {type: "matter", node: nodeId(peer.node)};
            lampNodes.add(address.node);
        }
        require(Number.isInteger(endpoint) && endpoint >= 1 && endpoint <= (address.type === "zigbee" ? 240 : 65534),
            "Invalid physical endpoint");
        if (bridgeEndpoint !== undefined) {
            require(address.type === "zigbee", "bridgeEndpoint requires a Zigbee lamp");
            require(Number.isInteger(bridgeEndpoint) && bridgeEndpoint >= 2 && bridgeEndpoint <= 65534,
                "Invalid bridgeEndpoint");
        }
        require(["white", "rgb", "level", "outlet"].includes(profile) &&
            (profile === "outlet") === (lamp.onOffOnly === true), "Profile must preserve source switching/dimming semantics");
        const key = `${address.type}:${address.node ?? address.ieee ?? address.id}:${endpoint}`;
        require(!endpoints.has(key), "Duplicate physical lamp endpoint");
        endpoints.add(key);
        out.lamps.push({id, peer: address, endpoint, profile, enabled: lamp.enabled !== false,
            ...(bridgeEndpoint === undefined ? {} : {bridgeEndpoint})});
    }
    validateBridgeEndpoints(out.lamps);
    for (const [id, wheel] of wheels) {
        const node = nodeId(wheelMap.get(id).node);
        require(!lampNodes.has(node) && !wheelNodes.has(node), "Wheel node collides with existing role");
        wheelNodes.add(node);
        out.wheels.push({id, node, positions: [1, 4, 7].map(ep => ({
            dim: targetsForEndpoint(wheel, ep), power: targetsForEndpoint(wheel, ep + 2),
        }))});
    }
    require(Buffer.byteLength(JSON.stringify(out)) <= 8192, "Topology exceeds firmware size limit");
    if(evidence!==undefined)verifyMigrationInventory(out,evidence);
    return out;
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    try {
        require(process.argv.length === 4 || process.argv.length === 5, "Usage: node migrate-topology.mjs SOURCE.json MAPPING.json [INVENTORY.json]");
        // Do not echo arbitrary JSON or source values in error output.
        const inputs = await Promise.all(process.argv.slice(2).map(async file => JSON.parse(await readFile(file, "utf8"))));
        const candidate=migrateTopology(...inputs);
        console.error(inputs.length===3 ? "Mapping checked against supplied inventory snapshot; physical identity and board plan still require review." : "Draft only: no inventory evidence checked. Do not activate without verifying physical capabilities.");
        process.stdout.write(JSON.stringify(candidate) + "\n");
    } catch {
        console.error("Migration rejected: check source configuration, explicit mappings, profiles, inventory and firmware capacity. No topology was staged.");
        process.exitCode = 1;
    }
}
