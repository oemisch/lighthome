// Offline worksheet only. Missing peers and Zigbee targets must stay visible.
// Never send this document to config-plan, even when all Matter roles are filled.
import { readFile } from "node:fs/promises";
import { pathToFileURL } from "node:url";
import { parseConfiguration, targetsForEndpoint } from "../../transport/configuration.mjs";
import { parseMigrationInventory, verifyMigrationInventory } from "./migration-inventory.mjs";

function check(ok) { if (!ok) throw new Error("Invalid or ambiguous assignment"); }

export function prepareMatter(source, evidence, assignments = []) {
    const { lamps, wheels, colorProfile } = parseConfiguration(source.raw);
    check(/^[0-9a-f]{64}$|^missing$/.test(source.revision) && Array.isArray(assignments));
    const { matter } = parseMigrationInventory(evidence);
    const byId = new Map(), used = new Set();
    for (const assignment of assignments) {
        const {id, node} = assignment;
        check(Object.keys(assignment).length === 2 && !byId.has(id) && matter.has(node) && !used.has(node));
        check(wheels.has(id) || (lamps.has(id) && !lamps.get(id).gatewayId));
        byId.set(id, node);
        used.add(node);
    }
    const roles = [], gateway = new Set();
    for (const [id, lamp] of lamps) {
        if (lamp.gatewayId) {
            gateway.add(id);
            continue;
        }
        const node = byId.get(id);
        const row = {id, name:lamp.name, kind:"lamp", enabled:lamp.enabled !== false,
            onOffOnly:!!lamp.onOffOnly, status:"pending"};
        if (node) {
            const choices = [...matter.get(node)].filter(([ep, cap]) =>
                (!lamp.endpoint || ep === lamp.endpoint) && cap.verified !== "none" &&
                (lamp.onOffOnly || cap.verified !== "outlet"));
            check(choices.length === 1);
            const [endpoint, cap] = choices[0];
            const profile = lamp.onOffOnly ? "outlet" : cap.verified;
            verifyMigrationInventory({lamps:[{peer:{type:"matter",node},endpoint,profile}],wheels:[]}, evidence);
            Object.assign(row,{node,endpoint,profile,status:"inspected"});
        }
        roles.push(row);
    }
    for (const [id, wheel] of wheels) {
        const positions = [1,4,7].map(ep => ({
            dim: targetsForEndpoint(wheel, ep), power: targetsForEndpoint(wheel, ep+2),
        }));
        const targets = new Set(positions.flatMap(p=>[...p.dim,...p.power]));
        const row = {id, name:wheel.pairingName, kind:"wheel", positions,
            gatewayTargets:[...targets].filter(key=>gateway.has(key)), status:"pending"};
        const node = byId.get(id);
        if (node) {
            verifyMigrationInventory({lamps:[],wheels:[{node,positions}]},evidence);
            Object.assign(row,{node,status:"inspected"});
        }
        roles.push(row);
    }
    return {sourceRevision:source.revision, draftOnly:true, colorProfile, roles};
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    try {
        check(process.argv.length === 4);
        const source = JSON.parse(await readFile(process.argv[2],"utf8"));
        const {evidence, assignments} = JSON.parse(await readFile(process.argv[3],"utf8"));
        process.stdout.write(JSON.stringify(prepareMatter(source,evidence,assignments),null,2)+"\n");
    } catch {
        console.error("Rollenprüfung fehlgeschlagen. Keine Konfiguration übernommen.");
        process.exitCode = 1;
    }
}
