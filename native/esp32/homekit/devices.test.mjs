import test from "node:test";
import assert from "node:assert/strict";
import { selectDevice } from "./devices.mjs";

function simulated({answers=["1","ja","ja"],visible=false,failure}={}) {
    const rev = "9007199254740993", next = "9007199254740994";
    const state = {revision:rev, running:true, pending:false, slot:"test", lamps:3, wheels:1};
    const topology = {lamps:[
        {id:"gateway",peer:{type:"tradfri"}},
        {id:"lamp",peer:{type:"zigbee"},...(visible ? {appleHome:true} : {})}
    ],wheels:[{id:"wheel"}]};
    const calls = [], text = [];
    async function call(command,...args) {
        calls.push([command,...args]);
        switch (command) {
            case "status": return {...state};
            case "config": return {revision:state.revision,topology:structuredClone(topology)};
            case "homekit-list": return {revision:rev,devices:[
                {id:"gateway",eligible:false,appleHome:false},
                {id:"lamp",eligible:true,appleHome:visible}
            ]};
            case "homekit-plan":
                if (failure === "stale") state.revision = next;
                return {revision:rev,changed:true,lamps:2,wheels:1,digest:"ab".repeat(32),
                    "diff.colorProfile":false,"diff.appleHome":{id:"lamp",from:visible,to:!visible}};
            case "stop": state.running = false; break;
            case "apply":
                if (failure === "rejected") throw new Error();
                state.revision = next;
                if (visible) delete topology.lamps[1].appleHome;
                else topology.lamps[1].appleHome = true;
                if (failure === "mismatch") topology.wheels = [];
                if (failure === "lost") throw new Error();
                break;
            case "rebind": break;
            case "resume": case "restart": state.running = true; break;
            case "homekit-status": return {phase:"online",paired:failure!=="unpaired" || state.revision===rev,devices:visible?0:1};
            default: assert.fail(command);
        }
    }
    const run = () => selectDevice(call,async () => answers.shift(),line=>text.push(line),async () => {});
    return {calls,text,run,rev,next};
}

for (const visible of [true,false]) test("one eligible device, verified before restart, visible="+visible,async () => {
    const {calls,text,run,rev,next}=simulated({visible,failure:"lost"});
    assert.equal(await run(),true);
    assert.ok(!text.join("").includes("gateway"));
    assert.deepEqual(calls.filter(([op])=>op!=="status"),[
        ["homekit-status",rev],["homekit-list"],["config"],["homekit-plan",rev,"lamp",visible?"off":"on"],
        ["stop"],["apply",rev,"ab".repeat(32)],["config"],["rebind",next],["restart"],["homekit-status",next]
    ]);
});
test("both confirmations before stop",async () => {
    for (const answers of [[""],["1",""],["1","ja",""]]) {
        const {calls,run}=simulated({answers});
        assert.equal(await run(),true);
        assert.ok(!calls.some(([op])=>op==="stop"));
    }
});
test("stale revision aborts before stop",async () => {
    const {calls,run}=simulated({failure:"stale"});
    await assert.rejects(run());
    assert.ok(!calls.some(([op])=>op==="stop"));
});
test("rejected apply resumes only the known revision",async () => {
    const {calls,run,rev}=simulated({failure:"rejected"});
    assert.equal(await run(),false);
    assert.deepEqual(calls.at(-2),["resume",rev]);
});
test("unexpected topology never rebinds or restarts",async () => {
    const {calls,run}=simulated({failure:"mismatch"});
    assert.equal(await run(),false);
    assert.ok(!calls.some(([op])=>["rebind","resume","restart"].includes(op)));
});

test("missing prior pairing after boot does not report success",async () => {
    const {run}=simulated({failure:"unpaired"});
    assert.equal(await run(),false);
});
