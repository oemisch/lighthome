import test from 'node:test';
import assert from 'node:assert/strict';
import { readGatewayInventory } from './inventory.mjs';
import { initialize,advance,deviceForPair,recordPair,candidate,outstanding } from './session.mjs';
const fixtures={
 '15001':[1002,1001,1003], '15004':[2001],
 '15001/1001':{'9003':1001,'9001':'Reading light','5750':2,'9019':1,'3':{'1':'Synthetic white bulb'},'3311':[{'9003':0,'5850':1,'5851':128,'5711':370}]},
 '15001/1002':{'9003':1002,'9001':'Desk socket','5750':3,'9019':1,'3':{'1':'Synthetic plug'},'3312':[{'9003':0,'5850':1}]},
 '15001/1003':{'9003':1003,'9001':'Remote','5750':0,'3':{'1':'Synthetic remote'}},
 '15004/2001':{'9003':2001,'9001':'Office','9018':{'15002':{'9003':[1001,1002,1003]}}},
};
function client(overrides={}){return {async request(path,method){assert.equal(method,'get');return {code:'2.05',payload:structuredClone({...fixtures,...overrides}[path])};}};}
const baseline={revision:'17',topology:{lamps:[{id:'desk',peer:{type:'tradfri',id:1001},endpoint:1,profile:'white',enabled:false},{id:'other',peer:{type:'matter',node:'123'},endpoint:1,profile:'rgb'}],wheels:[{id:'wheel',node:'456',positions:[{dim:['desk','other'],power:['desk']},{},{}]}],colorProfile:{warmKelvin:1900}}};
const network=['0102030405060708','1112131415161718'];
const result=(ieee='2122232425262728',profile='white')=>({network,lamp:{peer:{type:'zigbee',ieee},endpoint:3,profile}});
async function session(){return initialize(baseline,await readGatewayInventory(client()));}
test('read-only SDK inventory preserves groups and unsupported accessories, no raw payload',async()=>{
 const inventory=await readGatewayInventory(client());
 assert.deepEqual(inventory.devices.map(d=>[d.id,d.profile]),[[1001,'white'],[1002,'outlet'],[1003,null]]);
 assert.deepEqual(inventory.groups,[{id:2001,name:'Office',members:[1001,1002,1003]}]);
 assert.equal(inventory.devices[0].name,'Reading light');
 assert.equal(inventory.devices[0].reachable,true);
 assert.equal(inventory.devices[0].model,'Synthetic white bulb');
});
test('reject inconsistent device/group lists and identity',async()=>{
 await assert.rejects(readGatewayInventory(client({'15001':[1001,1001]})));
 await assert.rejects(readGatewayInventory(client({'15004/2001':{'9003':2001,'9018':{'15002':{'9003':[999]}}}})));
 await assert.rejects(readGatewayInventory(client({'15001/1001':{'9003':1002,'5750':2}})));
});
test('replace only selected peer and add extra output, retaining routing, flags and optional color',async()=>{
 const s=await session();
 assert.equal(deviceForPair(s,1001).role,'desk');
 let next=recordPair({...s,pending:1001},result());
 const first=candidate(next);
 assert.deepEqual(first.lamps[0],{...baseline.topology.lamps[0],peer:{type:'zigbee',ieee:'2122232425262728'},endpoint:3});
 assert.deepEqual(first.lamps[1],baseline.topology.lamps[1]);
 assert.deepEqual(first.wheels,baseline.topology.wheels);
 assert.deepEqual(first.colorProfile,baseline.topology.colorProfile);
 next=recordPair({...next,pending:1002},result('3132333435363738','outlet'));
 assert.equal(candidate(next).lamps[2].id,'desk-socket');
 assert.deepEqual(outstanding(next).map(d=>d.id),[1003]);
 assert.equal(s.paired.length,0);
 const noCurve=structuredClone(baseline);delete noCurve.topology.colorProfile;
 const noCurveSession=initialize(noCurve,await readGatewayInventory(client()));
 assert.equal(Object.hasOwn(candidate(recordPair({...noCurveSession,pending:1001},result())),'colorProfile'),false);
});
test('reject wrong network, duplicate device, incomplete capability and unknown device',async()=>{
 const s=await session();
 assert.throws(()=>deviceForPair(s,1003));
 assert.throws(()=>recordPair({...s,pending:1002},result()),/gateway plug/);
 assert.throws(()=>deviceForPair({...s,pending:1001},1002));
 assert.throws(()=>recordPair({...s,pending:1001},result(undefined,'level')));
 const next=recordPair({...s,pending:1001},result());
 assert.throws(()=>recordPair({...next,pending:1002},result(undefined,'outlet')));
 assert.throws(()=>recordPair({...next,pending:1002},{...result('3132333435363738','outlet'),network:['4142434445464748',network[1]]}));
 assert.throws(()=>candidate({...next,pending:1002}));
 assert.throws(()=>deviceForPair(next,1001));
});
test('full topology fails before resetting an additional output but allows existing role replacement',async()=>{
 const config=structuredClone(baseline);
 for(let i=0;i<14;i++)config.topology.lamps.push({id:`extra-${i}`,peer:{type:'matter',node:String(900+i)},endpoint:1,profile:'level'});
 const s=initialize(config,await readGatewayInventory(client()));
 assert.throws(()=>deviceForPair(s,1002));
 assert.equal(deviceForPair(s,1001).role,'desk');
});
test('advance only on exact apply and keep stale gateway IDs blocked across successive batches',async()=>{
 const inventory=await readGatewayInventory(client());
 const first=recordPair({...await session(),pending:1001},result());
 const applied={revision:'18',topology:candidate(first)};
 assert.throws(()=>advance(first,{...applied,revision:'19'},inventory));
 assert.throws(()=>advance(first,{...applied,topology:baseline.topology},inventory));
 assert.throws(()=>advance(first,applied,{...inventory,devices:inventory.devices.slice(0,2)}));
 const next=advance(first,applied,inventory);
 assert.throws(()=>deviceForPair(next,1001));
 assert.deepEqual(next.network,network);
 const second=recordPair({...next,pending:1002},result('3132333435363738','outlet'));
 const final=advance(second,{revision:'19',topology:candidate(second)},{...inventory,groups:[]});
 assert.deepEqual(final.applied.map(d=>d.id),[1001,1002]);
 assert.deepEqual(final.originalGroups,inventory.groups);
 assert.deepEqual(outstanding(final).map(d=>d.id),[1003]);
 assert.throws(()=>deviceForPair(final,1001));
});
