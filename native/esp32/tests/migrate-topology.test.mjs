import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { migrateTopology } from "../migrate-topology.mjs";
const source = () => JSON.parse(readFileSync(new URL("../../../examples/devices.example.json", import.meta.url)));
const mapping = () => JSON.parse(readFileSync(new URL("../examples/migration-mapping.example.json", import.meta.url)));

test("offline migration preserves groups, disabled lamps, and effective color profile", () => {
    const raw = source();
    raw.lamps[1].enabled = false;
    raw.colorProfile = {gamma: 1.7};
    const out = migrateTopology({ raw, effective: {} }, mapping());
    assert.deepEqual(out.wheels[0].positions, [
        {dim:["reading-lamp","accent-light"], power:["reading-lamp","accent-light","seasonal-outlet"]},
        {dim:["reading-lamp"],power:["reading-lamp"]}, {dim:[],power:[]}
    ]);
    assert.equal(out.lamps[1].enabled, false);
    assert.equal(out.colorProfile.gamma, 1.7);
    assert.equal(out.colorProfile.brightKelvin, 3000);
    assert.equal(out.lamps[0].peer.node, "101");
});
test("migration rejects absent or guessed mappings, role collisions, outlet profile changes", () => {
    for (const modify of [
        m => m.lamps.pop(),
        m => m.lamps[0].peer = {type:"matter",node:101},
        m => m.wheels[0].node = "0101",
        m => m.lamps[2].profile = "white",
        m => m.lamps[2].peer = m.lamps[1].peer,
        m => m.lamps[0].peer.address = "fd00::10",
        m => m.lamps[1].endpoint = 241,
        m => m.lamps[0].peer.node = "18446744073709551615",
    ]) {
        const m = mapping(); modify(m);
        assert.throws(() => migrateTopology(source(), m));
    }
});
test("built-in defaults retain active status and explicit roles default disabled", () => {
    const out = migrateTopology({lamps:[{id:"extra",name:"Extra"}]}, {
        lamps:[{id:"lampe",peer:{type:"matter",node:"1"},endpoint:1,profile:"white"},
            {id:"extra",peer:{type:"matter",node:"2"},endpoint:1,profile:"level"}],
        wheels:[{id:"rad",node:"3"}],
    });
    assert.deepEqual(out.lamps.map(l => l.enabled), [true,false]);
});

const inventory = () => JSON.parse(readFileSync(new URL("../examples/migration-inventory.example.json", import.meta.url)));

test("inventory-checked migration accepts only observed complete profiles and wheel endpoints", () => {
    assert.deepEqual(migrateTopology(source(), mapping(), inventory()), migrateTopology(source(), mapping()));
    const m=mapping();m.lamps[0].profile="level";
    assert.equal(migrateTopology(source(),m,inventory()).lamps[0].profile,"level");
    const m2=mapping();m2.lamps[1].endpoint=2;
    assert.throws(()=>migrateTopology(source(),m2,inventory()),/insufficient lamp/);
    // Disabled targets still need evidence before they can later be enabled.
    const raw=source();raw.lamps[1].enabled=false;
    const e=inventory();e.zigbeeProbes.shift();
    assert.throws(()=>migrateTopology(raw,mapping(),e),/insufficient lamp/);
});
test("inventory rejects pending, mixed-fabric, incomplete and duplicate Matter evidence", () => {
    for (const modify of [
        e=>e.fabricPeers[1]=e.fabricPeers[1].replace("confirmed","completion_pending"),
        e=>e.fabricPeers[0]=e.fabricPeers[0].replace("2/64","3/64"),
        e=>e.matterInspections[0][0]=e.matterInspections[0][0].replace("9001","9002"),
        e=>e.matterInspections[0][1]=e.matterInspections[0][1].replace("9001","9002"),
        e=>e.matterInspections[0][2]=e.matterInspections[0][2].replace("101","102"),
        e=>e.matterInspections[0].pop(),
        e=>e.matterInspections.push(e.matterInspections[0]),
        e=>e.matterInspections[1][2]=e.matterInspections[1][2].replace("endpoint=2","endpoint=1"),
        e=>e.matterInspections[0][1]=e.matterInspections[0][1].replace("verified=white","verified=level"),
        e=>e.matterInspections[0][1]=e.matterInspections[0][1].replace("temperature=yes","temperature=unknown"),
        e=>e.matterInspections[1][2]=e.matterInspections[1][2].replace("switch=1","switch=0"),
    ]) {
        const e=inventory();modify(e);
        assert.throws(()=>migrateTopology(source(),mapping(),e));
    }
});
test("inventory rejects wrong Zigbee network, insufficient readback and duplicate observations", () => {
    for (const modify of [
        e=>e.zigbeeNetwork=null,
        e=>e.zigbeeProbes[0]=e.zigbeeProbes[0].replace("2122232425262728","2222232425262728"),
        e=>e.zigbeeProbes[0]=e.zigbeeProbes[0].replace("3132333435363738","3232333435363738"),
        e=>e.zigbeeProbes[0]=e.zigbeeProbes[0].replace("profile=white","profile=level"),
        e=>e.zigbeeProbes[0]=e.zigbeeProbes[0].replace("verified=1","verified=0"),
        e=>e.zigbeeProbes.push(e.zigbeeProbes[0]),
        e=>e.zigbeeProbes[0]+="\n",
    ]) {
        const e=inventory();modify(e);
        assert.throws(()=>migrateTopology(source(),mapping(),e));
    }
});

test("Zigbee RGB migration requires verified RGB evidence for the same endpoint", () => {
    const m=mapping(), e=inventory();
    m.lamps[1].profile="rgb";
    assert.throws(()=>migrateTopology(source(),m,e),/insufficient lamp/);
    e.zigbeeProbes[0]=e.zigbeeProbes[0].replace("profile=white","profile=rgb");
    assert.equal(migrateTopology(source(),m,e).lamps[1].profile,"rgb");
    m.lamps[1].profile="white";
    assert.throws(()=>migrateTopology(source(),m,e),/insufficient lamp/);
    m.lamps[1].profile="level";
    assert.equal(migrateTopology(source(),m,e).lamps[1].profile,"level");
});

test("Matter RGB migration requires coherent capabilities and a verified readback", () => {
    const m=mapping(), e=inventory();
    const endpoints=e.matterInspections[0];
    const white=endpoints[1];
    m.lamps[0].profile="rgb";
    assert.throws(()=>migrateTopology(source(),m,e),/insufficient lamp/);
    const rgb=white.replace("verified=white","rgb=yes verified=rgb");
    for (const invalid of [
        rgb.replace(" rgb=yes",""),
        rgb.replace("rgb=yes","rgb=no"),
        rgb.replace("level=1","level=0"),
        rgb.replace("color=1","color=0"),
        rgb.replace("temperature=yes","temperature=unknown"),
        rgb.replace("verified=rgb","verified=level"),
    ]) {
        endpoints[1]=invalid;
        assert.throws(()=>migrateTopology(source(),m,e));
    }
    for (const valid of [rgb,rgb.replace("temperature=yes","temperature=no")]) {
        endpoints[1]=valid;
        assert.equal(migrateTopology(source(),m,e).lamps[0].profile,"rgb");
    }
    m.lamps[0].profile="white";
    assert.throws(()=>migrateTopology(source(),m,e),/insufficient lamp/);
    m.lamps[0].profile="level";
    assert.equal(migrateTopology(source(),m,e).lamps[0].profile,"level");
});

test("migration preserves an explicit Zigbee bridge endpoint without changing inventory evidence", () => {
    const m=mapping(), raw=source();
    raw.lamps[1].enabled=false;
    m.lamps[1].bridgeEndpoint=42;
    const out=migrateTopology(raw,m,inventory());
    assert.equal(out.lamps[1].bridgeEndpoint,42);
    assert.equal(out.lamps[1].endpoint,1);
    assert.equal(out.lamps[1].enabled,false);
    assert(!Object.hasOwn(out.lamps[0],"bridgeEndpoint"));
    assert(!Object.hasOwn(out.lamps[2],"bridgeEndpoint"));
    for (const invalid of [0,1,65535,1.5,"42",null]) {
        m.lamps[1].bridgeEndpoint=invalid;
        assert.throws(()=>migrateTopology(raw,m),/Invalid bridgeEndpoint/);
    }
    delete m.lamps[1].bridgeEndpoint;
    m.lamps[0].bridgeEndpoint=42;
    assert.throws(()=>migrateTopology(raw,m),/requires a Zigbee lamp/);
});

test("explicit bridge mapping rejects reserved collisions, matching the firmware projection vector", () => {
    const m=mapping(), raw=source();
    raw.lamps[1].enabled=false;
    // Both endpoints hash to 40910 in the Rust bridge_projection fixture.
    m.lamps[1].peer.ieee="000000000000096B";
    m.lamps[2].peer.ieee="0000000000002080";
    assert(!Object.hasOwn(migrateTopology(raw,m).lamps[1],"bridgeEndpoint"));
    for (const i of [1,2]) {
        m.lamps[i].bridgeEndpoint=40910;
        assert.throws(()=>migrateTopology(raw,m),/Duplicate bridge endpoint/);
        delete m.lamps[i].bridgeEndpoint;
    }
    m.lamps[2].bridgeEndpoint=2;
    assert.equal(migrateTopology(raw,m).lamps[2].bridgeEndpoint,2);
    m.lamps[1].bridgeEndpoint=2;
    assert.throws(()=>migrateTopology(raw,m),/Duplicate bridge endpoint/);
});

test("gateway draft keeps original accessory IDs and requires separate gateway inspection", () => {
    const raw = source(), m = mapping();
    m.lamps[1].peer = {type:"tradfri",id:1001};
    m.lamps[2].peer = {type:"tradfri",id:1002};
    const out = migrateTopology(raw,m);
    assert.deepEqual(out.lamps.slice(1).map(l => l.peer),m.lamps.slice(1).map(l => l.peer));
    assert.deepEqual(out.wheels[0].positions[0], {
        dim:["reading-lamp","accent-light"],power:["reading-lamp","accent-light","seasonal-outlet"]
    });
    const inventory = JSON.parse(readFileSync(new URL("../examples/migration-inventory.example.json", import.meta.url)));
    assert.throws(() => migrateTopology(raw,m,inventory),/gateway verification/);
    for (const change of [
        draft => draft.lamps[1].peer.id = 1002,
        draft => draft.lamps[1].peer.id = "1001",
        draft => draft.lamps[1].peer.ieee = "0102030405060708",
        draft => draft.lamps[0].peer = {type:"tradfri",id:101},
        draft => draft.lamps[1].endpoint = 2,
        draft => draft.lamps[1].bridgeEndpoint = 22,
    ]) {
        const draft = structuredClone(m);
        change(draft);
        assert.throws(() => migrateTopology(raw,draft));
    }
    raw.lamps[1].gatewayId = m.lamps[1].peer.id = 0x100000000;
    assert.throws(() => migrateTopology(raw,m));
});
