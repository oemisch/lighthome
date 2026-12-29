// Host-only migration bookkeeping; no device commands or rule evaluation.
import { isDeepStrictEqual } from 'node:util';
import { check, isId } from './inventory.mjs';
const profiles = ['outlet','level','white','rgb'];
const roleId = /^[a-z][a-z0-9-]{0,39}$/;
const ieee = s => typeof s === 'string' && /^[a-f0-9]{16}$/.test(s) && !/^(0{16}|f{16})$/.test(s);
const revision = s => typeof s === 'string' && /^[1-9][0-9]{0,19}$/.test(s) && BigInt(s) < (1n<<64n)-1n;
// The board is authoritative. These checks only prevent obviously unsafe
// operator choices before a device is reset.
export function initialize(config, inventory) {
    check(revision(config.revision) && Array.isArray(config.topology?.lamps) && Array.isArray(config.topology?.wheels), 'Invalid ESP baseline');
    const {lamps,wheels} = config.topology;
    check(lamps.length <= 16 && wheels.length <= 8 && [...lamps,...wheels].every(role=>roleId.test(role.id)), 'Unsupported topology');
    const used = new Set([...lamps,...wheels].map(role=>role.id));
    check(used.size === lamps.length+wheels.length, 'Duplicate role IDs');
    const source = new Map(inventory.devices.map(device=>[device.id,device]));
    check(source.size === inventory.devices.length, 'Duplicate gateway devices');
    const gateway = new Map();
    for (const lamp of lamps.filter(lamp=>lamp.peer.type==='tradfri')) {
        check(source.has(lamp.peer.id) && !gateway.has(lamp.peer.id) && lamp.endpoint===1 && profiles.includes(lamp.profile), 'Missing or ambiguous source gateway role');
        gateway.set(lamp.peer.id,lamp);
    }
    function makeRole(device) {
        const existing = gateway.get(device.id);
        if(existing) return {...device,role:existing.id,existing:true,expected:existing.profile};
        if(!device.profile) return {...device,role:null,existing:false,expected:null};
        const slug = device.name.normalize('NFKD').replace(/\p{M}/gu,'').toLowerCase().replace(/[^a-z0-9]+/g,'-').replace(/^-+|-+$/g,'');
        const stem = /^[a-z]/.test(slug) ? slug.slice(0,40).replace(/-+$/,'') : `tradfri-${device.id}`;
        let role=stem;
        for(let i=1;used.has(role);i++) role=`${stem.slice(0,30)}-${i}`;
        used.add(role);
        return {...device,role,existing:false,expected:device.profile};
    }
    return {version:1,revision:config.revision,baseline:structuredClone(config.topology),devices:inventory.devices.map(makeRole),groups:inventory.groups,network:null,paired:[],pending:null};
}
function covers(actual, expected) {
    return profiles.includes(actual) && profiles.includes(expected) && (actual===expected || expected==='outlet' || (expected==='level' && ['white','rgb'].includes(actual)));
}
export function deviceForPair(session,id) {
    check(isId(id) && session.pending===null, 'A previous pairing is unresolved; recover it first');
    const device = session.devices.find(item=>item.id===id);
    check(device?.role && device.profile && covers(device.profile,device.expected), 'Device or existing profile not supported by this assistant');
    check(!session.paired.some(item=>item.id===id), 'Device already paired in this session');
    const additions=session.paired.filter(item=>!session.devices.find(d=>d.id===item.id).existing).length;
    check(session.baseline.lamps.length+additions+Number(!device.existing)<=16, 'No free ESP lamp slot; do not reset this device');
    return device;
}
export function recordPair(session, result) {
    const id=session.pending;
    check(isId(id), 'No pending device');
    const device=deviceForPair({...session,pending:null},id);
    check(result && Array.isArray(result.network) && result.network.length===2 && result.network.every(ieee), 'Missing Zigbee network identity');
    check(!session.network || result.network.every((value,i)=>value===session.network[i]), 'Zigbee network changed');
    const {lamp}=result;
    check(lamp?.peer?.type==='zigbee' && ieee(lamp.peer.ieee) && lamp.peer.ieee!==result.network[0] && Number.isInteger(lamp.endpoint) && lamp.endpoint>=1 && lamp.endpoint<=240 && covers(lamp.profile,device.expected) && covers(lamp.profile,device.profile), 'Capability or identity mismatch; no mapping recorded');
    check(device.profile!=='outlet' || lamp.profile==='outlet','A dimmable endpoint cannot identify a gateway plug');
    // Do not mistake a reannouncement of an already mapped device for the
    // accessory just reset. One physical device per wizard enrollment.
    check(!session.bindings?.some(b=>b.source.ieee===lamp.peer.ieee) && !session.baseline.lamps.some(item=>item.peer.type==='zigbee' && item.peer.ieee.toLowerCase()===lamp.peer.ieee) && !session.paired.some(item=>item.lamp.peer.ieee===lamp.peer.ieee), 'Zigbee device is already mapped');
    const {peer,endpoint,profile}=lamp;
    return {...session,network:[...result.network],pending:null,paired:[...session.paired,{id,lamp:{peer:{type:peer.type,ieee:peer.ieee},endpoint,profile}}]};
}
export function candidate(session) {
    check(session.pending===null && session.paired.length>0, 'Resolve pending pairing and enroll at least one device');
    // Revalidate all recorded evidence rather than accepting arbitrary changes
    // to the private session as topology fields.
    let checked={...session,paired:[],pending:null,network:null};
    for (const pair of session.paired) checked=recordPair({...checked,pending:pair.id},{network:session.network,lamp:pair.lamp});
    const topology=structuredClone(session.baseline);
    for(const {id,lamp} of checked.paired) {
        const device=session.devices.find(item=>item.id===id);
        const update={peer:lamp.peer,endpoint:lamp.endpoint,profile:device.existing ? device.expected : lamp.profile};
        if(device.existing) {
            const index=topology.lamps.findIndex(item=>item.id===device.role && item.peer.type==='tradfri' && item.peer.id===id);
            check(index>=0,'Existing role changed');
            topology.lamps[index]={...topology.lamps[index],...update};
        } else {
            check(![...topology.lamps,...topology.wheels].some(item=>item.id===device.role) && roleId.test(device.role),'New role collides');
            topology.lamps.push({id:device.role,...update});
        }
    }
    check(Buffer.byteLength(JSON.stringify(topology))<=8192 && topology.lamps.length<=16,'Firmware topology capacity exceeded');
    return topology;
}
export function outstanding(session) {
    const paired=new Set(session.paired.map(item=>item.id));
    return session.devices.filter(device=>!paired.has(device.id) && !session.bindings?.some(b=>b.id===device.id));
}

// Advance the same private ledger only after a separately reviewed apply.
// A hub can retain stale records long after a device has left its network.
export function advance(session,config,inventory) {
    const expected=candidate(session);
    check(config.revision===(BigInt(session.revision)+1n).toString() &&
        isDeepStrictEqual(config.topology,expected),'Applied revision or topology does not match the reviewed migration');
    const applied=[...(session.applied ?? []),...session.paired.map(({id})=>{
        const {name,role,model}=session.devices.find(d=>d.id===id);
        return {id,name,role,model,revision:config.revision};
    })];
    const moved=new Set([...applied,...(session.bindings??[])].map(d=>d.id));
    const remaining=inventory.devices.filter(d=>!moved.has(d.id));
    check(outstanding(session).every(old=>remaining.some(d=>d.id===old.id && d.model===old.model && d.type===old.type)),
        'Outstanding gateway device missing or changed; reconcile inventory before advancing');
    const next=initialize(config,{devices:remaining,groups:inventory.groups});
    return {...next,authorized:session.authorized,bindings:session.bindings??[],network:session.network,applied,originalGroups:session.originalGroups ?? session.groups};
}
