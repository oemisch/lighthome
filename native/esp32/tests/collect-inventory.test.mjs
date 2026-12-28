import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";
import { collectInventory } from "../collect-inventory.mjs";
import { migrateTopology } from "../migrate-topology.mjs";

const fixture=()=>JSON.parse(readFileSync(new URL("../examples/migration-inventory.example.json",import.meta.url)));
const stream=e=>[...e.fabricPeers,...e.matterInspections.flat(),...(e.zigbeeNetwork?[e.zigbeeNetwork]:[]),...e.zigbeeProbes].join("\n")+"\n";
const cli=fileURLToPath(new URL("../collect-inventory.mjs",import.meta.url));
test("collector reconstructs inventory from complete public blocks, supports CRLF and blank separators",()=>{
    const e=fixture();
    assert.deepEqual(collectInventory(stream(e)),e);
    assert.deepEqual(collectInventory(stream(e).replaceAll("\n","\r\n\r\n")),e);
    const source=JSON.parse(readFileSync(new URL("../../../examples/devices.example.json",import.meta.url)));
    const mapping=JSON.parse(readFileSync(new URL("../examples/migration-mapping.example.json",import.meta.url)));
    assert.deepEqual(migrateTopology(source,mapping,collectInventory(stream(e))),migrateTopology(source,mapping,e));
});
test("collector permits no Zigbee or Matter inspections, with valid ledger",()=>{
    const e=fixture();e.matterInspections=[];e.zigbeeNetwork=null;e.zigbeeProbes=[];
    assert.deepEqual(collectInventory(stream(e)),e);
});
test("collector refuses incomplete, duplicated or foreign evidence",()=>{
    for(const edit of [
        e=>e.fabricPeers.pop(),
        e=>e.fabricPeers.push(e.fabricPeers[1]),
        e=>e.matterInspections[0].pop(),
        e=>e.matterInspections[0].splice(1,1),
        e=>e.matterInspections.push(e.matterInspections[0]),
        e=>e.matterInspections[0][0]=e.matterInspections[0][0].replace("9001","9002"),
        e=>e.zigbeeNetwork=null,
        e=>e.zigbeeProbes.push(e.zigbeeProbes[0]),
        e=>e.zigbeeProbes[0]=e.zigbeeProbes[0].replace("3132333435363738","3232333435363738"),
    ]){
        const e=fixture();edit(e);assert.throws(()=>collectInventory(stream(e)));
    }
});
test("collector rejects unknown lines, logs, out-of-order results, oversize and control characters without partial output",()=>{
    const e=fixture(), good=stream(e), notPublic="SYNTHETIC_NON_PUBLIC_LINE";
    const bad=[notPublic+"\n"+good,good+notPublic+"\n",good.replace("peer=101","\tpeer=101"),
        good.replace("peer=101","peer=１０１"),good.replace("peer=101","peer=101\r"),"x".repeat(1200000),
        [...e.fabricPeers,e.zigbeeNetwork,...e.matterInspections.flat(),...e.zigbeeProbes].join("\n")];
    for(const input of bad)assert.throws(()=>collectInventory(input));
    const rejected=spawnSync(process.execPath,[cli],{input:good+notPublic+"\n",encoding:"utf8"});
    assert.equal(rejected.status,1);assert.equal(rejected.stdout,"");assert.ok(!rejected.stderr.includes(notPublic));
    const accepted=spawnSync(process.execPath,[cli],{input:good,encoding:"utf8"});
    assert.equal(accepted.status,0);assert.deepEqual(JSON.parse(accepted.stdout),e);
});
