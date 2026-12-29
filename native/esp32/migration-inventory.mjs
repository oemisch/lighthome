// Offline migration guard. Accept only the explicit public output lines of
// the isolated controller's inventory commands, not arbitrary terminal logs.
// This is an operator-collected snapshot, not remote authentication or a
// replacement for the firmware's revision check and physical routing gates.
const require = (condition, message) => { if (!condition) throw new Error(message); };
const fields = (value, allowed) => value !== null && typeof value === "object" && !Array.isArray(value) &&
    Object.keys(value).length === allowed.length && Object.keys(value).every(key => allowed.includes(key));
const NODE = /^[1-9][0-9]{0,19}$/;
const node = s => {
    require(typeof s === "string" && NODE.test(s) && BigInt(s) <= 0xffffffefffffffffn, "Invalid inventory node");
    return s;
};
const ieee = s => typeof s === "string" && /^[0-9a-f]{16}$/.test(s) && !/^(0{16}|f{16})$/.test(s);
const uint = (s, min, max) => {
    require(/^(0|[1-9][0-9]*)$/.test(s), "Invalid inventory integer");
    const n = Number(s);
    require(Number.isSafeInteger(n) && n >= min && n <= max, "Inventory integer out of range");
    return n;
};
function match(pattern, line) {
    require(typeof line === "string" && line.length <= 512, "Invalid inventory line");
    const result = line.match(pattern);
    require(result && result[0] === line, "Unrecognized inventory line");
    return result;
}
const profiles = {none:0,outlet:1,level:2,white:3};
function covers(actual, chosen) {
    if (actual === "rgb") return ["rgb", "level", "outlet"].includes(chosen);
    return profiles[actual] >= profiles[chosen] && chosen !== "none";
}

function parsePeerLedger(lines) {
    require(Array.isArray(lines) && lines.length >= 1 && lines.length <= 65, "Invalid peer ledger");
    const [,local,count] = match(/^owned local_node=(\d+) reservations=(\d+)\/64$/, lines[0]);
    node(local);
    require(uint(count,0,64) === lines.length-1, "Incomplete peer ledger");
    const confirmed = new Map(), seen = new Set();
    for (const line of lines.slice(1)) {
        const [,id,vid,pid,state] = match(/^peer=(\d+) vendor=(\d+) product=(\d+) status=(confirmed|reserved|completion_pending)$/,line);
        node(id);uint(vid,1,65535);uint(pid,1,65535);
        require(id !== local && !seen.has(id), "Duplicate or local peer ID");
        seen.add(id);
        if(state === "confirmed") confirmed.set(id,true);
    }
    return {local,confirmed};
}
function parseMatterInspections(groups, ledger) {
    require(Array.isArray(groups) && groups.length <= 64, "Invalid Matter inspections");
    const devices = new Map();
    for (const lines of groups) {
        require(Array.isArray(lines) && lines.length>=2 && lines.length<=34, "Invalid endpoint inspection");
        const [,local,peer,count] = match(/^Matter inventory: local_node=(\d+) peer=(\d+) endpoints=(\d+)$/,lines[0]);
        require(local === ledger.local && ledger.confirmed.has(node(peer)) && !devices.has(peer), "Unconfirmed, foreign or duplicate Matter inspection");
        require(uint(count,0,32) === lines.length-2, "Incomplete Matter endpoint list");
        const [,endLocal,endPeer] = match(/^Matter inventory complete: local_node=(\d+) peer=(\d+) \(topology unchanged\)$/,lines.at(-1));
        require(endLocal===local && endPeer===peer, "Matter inspection not completed for this peer");
        const endpoints = new Map();
        for (const line of lines.slice(1,-1)) {
            const [,owner,device,ep,onoff,level,sw,color,temp,rgb,verified] = match(/^Matter endpoint: local_node=(\d+) peer=(\d+) endpoint=(\d+) onoff=([01]) level=([01]) switch=([01]) color=([01]) temperature=(yes|no|unknown)(?: rgb=(yes|no|unknown))? verified=(white|rgb|level|outlet|none)$/,line);
            const endpoint=uint(ep,1,65534);
            require(owner===local && device===peer && !endpoints.has(endpoint), "Foreign or duplicate Matter endpoint");
            require(color==="1" || (temp==="no" && (rgb===undefined || rgb==="no")), "Inconsistent color capability");
            // Both capabilities come from the same read. Legacy inventories omit RGB.
            require(rgb===undefined || (rgb==="unknown")===(temp==="unknown"), "Inconsistent color capability read");
            require(verified==="none" || onoff==="1", "Invalid verified profile");
            require(!covers(verified,"level") || level==="1", "Invalid verified level profile");
            require(verified!=="white" || (color==="1" && temp==="yes"), "Invalid verified white profile");
            require(verified!=="rgb" || rgb==="yes", "Invalid verified RGB profile");
            endpoints.set(endpoint,{switch:sw==="1",verified});
        }
        devices.set(peer,endpoints);
    }
    return devices;
}
function parseZigbee(network, probes) {
    require(Array.isArray(probes) && probes.length <= 64, "Invalid Zigbee probes");
    const result=new Map();
    if(network===null){require(probes.length===0,"No network identity for Zigbee probes");return result;}
    const [,coordinator,pan] = match(/^Zigbee network: coordinator=([0-9a-f]{16}) pan=([0-9a-f]{16})$/,network);
    require(ieee(coordinator)&&ieee(pan),"Invalid Zigbee network identity");
    for (const line of probes) {
        const [,owner,networkId,device,ep,profile]=match(/^Zigbee probe: coordinator=([0-9a-f]{16}) pan=([0-9a-f]{16}) ieee=([0-9a-f]{16}) endpoint=(\d+) profile=(white|rgb|level|outlet) verified=1$/,line);
        const endpoint=uint(ep,1,240), key=`${device}:${endpoint}`;
        require(owner===coordinator&&networkId===pan&&ieee(device)&&device!==coordinator&&!result.has(key),"Foreign, local or duplicate Zigbee probe");
        result.set(key,profile);
    }
    return result;
}

// Shared structural and identity validation for both collection and conversion.
export function parseMigrationInventory(evidence) {
    require(fields(evidence,["fabricPeers","matterInspections","zigbeeNetwork","zigbeeProbes"]),"Invalid inventory document");
    const ledger=parsePeerLedger(evidence.fabricPeers);
    const matter=parseMatterInspections(evidence.matterInspections,ledger);
    const zigbee=parseZigbee(evidence.zigbeeNetwork,evidence.zigbeeProbes);
    return {matter,zigbee};
}

// A full mapping must be checked, including disabled lamps: later enabling
// a role should not silently bind it to a different or unverified device.
export function verifyMigrationInventory(topology,evidence) {
    const {matter,zigbee}=parseMigrationInventory(evidence);
    for (const lamp of topology.lamps) {
        const actual=lamp.peer.type==="matter" ? matter.get(lamp.peer.node)?.get(lamp.endpoint)?.verified :
            zigbee.get(`${lamp.peer.ieee}:${lamp.endpoint}`);
        require(covers(actual,lamp.profile),"Missing or insufficient lamp readback evidence");
    }
    for (const wheel of topology.wheels) {
        const endpoints=matter.get(wheel.node);
        require(endpoints && [...endpoints].some(([ep,c])=>ep>=1&&ep<=9&&c.switch),"Missing wheel Switch cluster");
        for (const [i,pos] of wheel.positions.entries()) {
            if(pos.dim.length)require(endpoints.get(i*3+1)?.switch && endpoints.get(i*3+2)?.switch,"Missing dim-direction Switch endpoints");
            if(pos.power.length)require(endpoints.get(i*3+3)?.switch,"Missing power Switch endpoint");
        }
    }
    return {lamps:topology.lamps.length,wheels:topology.wheels.length};
}
