import test from "node:test";
import assert from "node:assert/strict";
import {prepareMatter} from "./prepare-matter.mjs";
const source={revision:"missing",raw:{includeBathroomDefaults:false,
    lamps:[{id:"desk",name:"Desk",enabled:true},{id:"floor",name:"Floor",gatewayId:3,enabled:true},
           {id:"plug",name:"Plug",gatewayId:4,enabled:true,onOffOnly:true}],
    wheels:[{id:"dial",name:"Dial",positions:[{dim:["desk","floor"],power:["desk","floor","plug"]},"floor","desk"]}],
    colorProfile:{gamma:1.6}}};
const evidence={fabricPeers:["owned local_node=10 reservations=2/64",
    "peer=20 vendor=1 product=2 status=confirmed","peer=30 vendor=1 product=3 status=confirmed"],
    matterInspections:[],zigbeeNetwork:null,zigbeeProbes:[]};
for (const node of [20,30]) {
    const count=node===20?1:9;
    evidence.matterInspections.push([`Matter inventory: local_node=10 peer=${node} endpoints=${count}`,
        ...Array.from({length:count},(_,i)=>`Matter endpoint: local_node=10 peer=${node} endpoint=${i+1} `+
           (node===20?"onoff=1 level=1 switch=0 color=1 temperature=yes rgb=yes verified=rgb":
           "onoff=0 level=0 switch=1 color=0 temperature=no rgb=no verified=none")),
        `Matter inventory complete: local_node=10 peer=${node} (topology unchanged)`]);
}
const assignment=[{id:"desk",node:"20"},{id:"dial",node:"30"}];
test("keep both sets of group targets before and after Matter inspection",()=>{
    for(const a of [[],assignment]){
        const plan=prepareMatter(source,evidence,a);
        assert.equal(plan.draftOnly,true);
        assert.equal(plan.colorProfile.gamma,1.6);
        assert.deepEqual(plan.roles[1].positions[0],source.raw.wheels[0].positions[0]);
        assert.deepEqual(plan.roles[1].gatewayTargets,["floor","plug"]);
        assert.equal(plan.roles[0].profile,a.length?"rgb":undefined);
    }
});
test("reject wrong type, duplicate node, unknown node and gateway substitution",()=>{
    for (const a of [[{id:"desk",node:"30"}],[{id:"dial",node:"20"}],
        [assignment[0],{id:"dial",node:"20"}],[{id:"floor",node:"20"}],[{id:"desk",node:"40"}]])
        assert.throws(()=>prepareMatter(source,evidence,a));
});
test("a missing switch endpoint blocks the wheel",()=>{
    const partial=structuredClone(evidence);
    partial.matterInspections[1][9]=partial.matterInspections[1][9].replace("switch=1","switch=0");
    assert.throws(()=>prepareMatter(source,partial,assignment));
});
