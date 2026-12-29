// Plan a single already commissioned wheel against a live config-show snapshot.
// No device access, credentials, commissioning or activation.
import { readFile } from "node:fs/promises";
import { pathToFileURL } from "node:url";
import { isDeepStrictEqual as equal } from "node:util";
import { parseConfiguration, targetsForEndpoint } from "../../transport/configuration.mjs";
import { nodeId } from "./migrate-topology.mjs";

function check(ok) {
    if (!ok) throw Error("Incompatible source, topology or wheel");
}

export function planWheel(source, current, binding) {
    const { lamps, wheels, colorProfile } = parseConfiguration(Object.hasOwn(source,"raw") ? source.raw : source);
    check(Object.keys(binding).sort().join(",") === "id,node");
    const { id } = binding;
    const node = nodeId(binding.node);
    const wheel = wheels.get(id);
    check(wheel && Array.isArray(current.lamps) && Array.isArray(current.wheels));
    check(Object.keys(current).every(k => ["lamps","wheels","colorProfile"].includes(k)));
    const curve = parseConfiguration({colorProfile: Object.hasOwn(current,"colorProfile") ? current.colorProfile : {}}).colorProfile;
    check(equal(curve, colorProfile));
    const ready = new Set();
    const seen = new Set();
    for (const lamp of current.lamps) {
        const original = lamps.get(lamp.id);
        check(original && !seen.has(lamp.id));
        seen.add(lamp.id);
        check((original.enabled !== false) === (lamp.enabled !== false));
        check((original.onOffOnly === true) === (lamp.profile === "outlet"));
        check(lamp.peer.type === (original.gatewayId ? "zigbee" : "matter"));
        if (lamp.peer.type === "matter") {
            check(nodeId(lamp.peer.node) !== node);
            check(original.endpoint === undefined || original.endpoint === lamp.endpoint);
        }
        if (lamp.enabled !== false) ready.add(lamp.id);
    }
    const candidate = structuredClone(current);
    const prior = candidate.wheels.filter(w => w.id === id);
    check(prior.length <= 1 && candidate.wheels.length + 1 - prior.length <= 8);
    for (const w of candidate.wheels) check((nodeId(w.node) === node) === (w.id === id));
    const previous = prior[0];
    if (previous) check(previous.positions.length === 3);
    const deferred = [], active = [];
    const positions = [1,4,7].map((ep,i) => {
        const dim = targetsForEndpoint(wheel, ep);
        const power = targetsForEndpoint(wheel, ep+2);
        const missing = [...new Set([...dim,...power])].filter(target => !ready.has(target));
        const old = previous?.positions[i];
        // Never shrink a group, or silently change an existing assignment.
        if (old && (old.dim?.length || old.power?.length)) {
            check(!missing.length && equal(old.dim ?? [],dim) && equal(old.power ?? [],power));
            active.push(i+1);
            return old;
        }
        if (missing.length) deferred.push({position:i+1,missing});
        else if (dim.length || power.length) {
            active.push(i+1);
            return {dim,power};
        }
        return old ?? {};
    });
    check(active.length > 0);
    if (previous) previous.positions = positions;
    else candidate.wheels.push({id,node,positions});
    check(Buffer.byteLength(JSON.stringify(candidate)) <= 8192);
    return {candidate, active, deferred};
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    try {
        check(process.argv.length === 5);
        const args = await Promise.all(process.argv.slice(2).map(async p => JSON.parse(await readFile(p,"utf8"))));
        const {candidate,active,deferred} = planWheel(...args);
        console.error("Draft only. Verify peer identity and all nine Switch endpoints before activation.");
        console.error(JSON.stringify({active,deferred}));
        process.stdout.write(JSON.stringify(candidate)+"\n");
    } catch {
        console.error("Wheel plan rejected. Check source, current topology, binding and available targets.");
        process.exitCode = 1;
    }
}
