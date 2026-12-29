import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { migrateTopology } from "../migrate-topology.mjs";
import { planWheel } from "../migrate-wheel.mjs";

function setup() {
    const raw = JSON.parse(readFileSync(new URL("../../../examples/devices.example.json", import.meta.url)));
    const map = JSON.parse(readFileSync(new URL("../examples/migration-mapping.example.json", import.meta.url)));
    const full = migrateTopology(raw,map);
    const current = {lamps:full.lamps.slice(0,1), wheels:[]};
    return {raw,full,current,binding:map.wheels[0]};
}
test("a missing power target holds back the entire position until the complete group is available", () => {
    const {raw,full,current,binding} = setup();
    current.lamps.push(full.lamps[1]);
    const plan = planWheel({raw},current,binding);
    assert.deepEqual(plan.active,[2]);
    assert.deepEqual(plan.deferred,[{position:1,missing:["seasonal-outlet"]}]);
    assert.deepEqual(plan.candidate.wheels[0].positions,[{},full.wheels[0].positions[1],{}]);
    assert.equal(current.wheels.length,0);
    plan.candidate.lamps.push(full.lamps[2]);
    const next = planWheel(raw,plan.candidate,binding);
    assert.deepEqual(next.active,[1,2]);
    assert.deepEqual(next.candidate.wheels[0].positions.slice(0,2),full.wheels[0].positions.slice(0,2));
    assert.deepEqual(planWheel(raw,next.candidate,binding),next);
});
test("no overwriting assignments, node collisions, disabled-only groups or color drift", () => {
    for (const mutate of [
        o => o.binding.node="0101",
        o => o.raw.colorProfile={gamma:1.9},
        o => o.current.lamps[0].enabled=false,
        o => o.raw.lamps[0].enabled=o.current.lamps[0].enabled=false,
        o => o.current.wheels.push(o.full.wheels[0]),
        o => o.current.wheels.push({...o.full.wheels[0],id:"other"}),
        o => o.current.wheels.push({...o.full.wheels[0],node:"301"}),
        o => o.raw.lamps[0].endpoint=4,
    ]) {
        const o=setup();
        mutate(o);
        assert.throws(()=>planWheel(o.raw,o.current,o.binding));
    }
});
