import test from 'node:test';
import assert from 'node:assert/strict';
import { readGatewayInventory, MigrationError } from './inventory.mjs';
import { initialize } from './session.mjs';
import { reviewTemplate, validateReview } from './readiness.mjs';

const inventory = {
    devices:[
        {id:1, type:'lightbulb', profile:'white', name:'Lamp'},
        {id:2, type:'plug', profile:'outlet', name:'Plug'},
        {id:3, type:'remote', profile:null, name:'Switch', model:'Switch A', firmware:'1.1'},
        {id:4, type:'motionSensor', profile:null, name:'Sensor', model:'Sensor B', firmware:'2.0', reachable:false},
        {id:5, type:'slaveRemote', profile:null, name:'Second switch', model:'Switch C', firmware:'1.2'},
        {id:6, type:'blind', profile:null, name:'Shade'},
    ],
    groups:[{id:100,name:'Shared room',members:[1,2,3,4,5,6]}],
};
const config = {revision:'3',topology:{
    lamps:[{id:'desk',peer:{type:'tradfri',id:1},endpoint:1,profile:'white'}],wheels:[],
}};
const session = initialize(config,inventory);
const assignments = [
    {id:3,kind:'switch',mode:'direct',group:0,mask:7,targets:[1]},
    {id:4,kind:'motion',mode:'fixed',group:23,mask:1,targets:[1,2]},
    {id:5,kind:'switch',mode:'group',group:24,mask:3,targets:[1]},
];

function reviewed(s=session) {
    const review = reviewTemplate(s);
    review.censusComplete=true;
    for (const [i,row] of review.controls.entries()) {
        Object.assign(row,assignments[i],{mappingConfirmed:true,spareTested:true,groupConfirmed:true});
    }
    return review;
}

test('gateway reads source types and firmware, retains unknowns and rejects contradictory or incomplete data',async()=>{
    const fixtures = {'15001':[1,2,3,4,5], '15004':[9], '15004/9':{9003:9,9018:{15002:{9003:[2,3]}}}};
    for (const [index,type] of [0,1,4,8,99].entries()) {
        fixtures['15001/'+(index+1)]={9003:index+1,5750:type,3:{1:'Switch',3:'1.2.3',2:456}};
    }
    const read = ()=>readGatewayInventory({async request(path,method){
        assert.equal(method,'get');
        return {code:'2.05',payload:structuredClone(fixtures[path])};
    }});
    const result = await read();
    assert.deepEqual(result.devices.map(d=>d.type),['remote','slaveRemote','motionSensor','soundRemote','unknown']);
    assert.ok(result.devices.every(d=>d.firmware==='1.2.3' && d.model==='Switch' && d.profile===null));
    assert.ok(!JSON.stringify(result).includes('456'));
    assert.deepEqual(result.groups[0].members,[2,3]);
    fixtures['15001/1'][3311]=[{9003:0}];
    await assert.rejects(read(),MigrationError);
    delete fixtures['15001/1'][3311];
    delete fixtures['15004/9'][9018];
    await assert.rejects(read(),MigrationError);
});

test('one verified mapping per source, including sleeping sensors and paired remotes, without guessing from rooms',()=>{
    const template = reviewTemplate(session);
    assert.deepEqual(template.controls.map(c=>c.id),[3,4,5]);
    assert.ok(template.controls.every(c=>!c.targets.length && c.group===0 && !c.spareTested && !c.mode));
    assert.throws(()=>validateReview(session,template),MigrationError);
    const review = reviewed();
    review.controls.reverse();
    assert.deepEqual(validateReview(session,review),assignments);
});

test('empty control inventory still requires a physical census and rejects unresolved off-hub controls',()=>{
    const empty = initialize(config,{devices:inventory.devices.slice(0,2),groups:[]});
    const review = reviewTemplate(empty);
    assert.throws(()=>validateReview(empty,review),MigrationError);
    review.censusComplete=true;
    assert.deepEqual(validateReview(empty,review),[]);
    review.offHub.push('Unidentified sensor');
    assert.throws(()=>validateReview(empty,review),MigrationError);
});

test('unknown accessory and unsupported controls block the entire migration',()=>{
    for (const type of ['unknown','soundRemote','unrecognized']) {
        const s = structuredClone(session);
        s.devices[2].type=type;
        assert.throws(()=>validateReview(s,reviewed(s)),MigrationError);
    }
});

test('require exact model and firmware evidence, reject stale reviews and support manually verified missing firmware',()=>{
    const s = structuredClone(session);
    s.devices[2].firmware='';
    assert.throws(()=>validateReview(s,reviewed()),MigrationError);
    const review = reviewed(s);
    assert.throws(()=>validateReview(s,review),MigrationError);
    review.controls[0].firmware='1.2.3';
    assert.throws(()=>validateReview(s,review),MigrationError);
    review.controls[0].firmwareConfirmed=true;
    assert.deepEqual(validateReview(s,review),assignments);
    s.groups[0].members.pop();
    assert.throws(()=>validateReview(s,review),MigrationError);
    for(const override of [{kind:'motion'},{name:'Other'},{model:'Other'},{firmware:'X'},{spareTested:false},
        {mappingConfirmed:1},{id:4},{firmwareConfirmed:false}]) {
        const r = reviewed();
        Object.assign(r.controls[0],override);
        assert.throws(()=>validateReview(session,r),MigrationError);
    }
});

test('block partial census, duplicate or unsafe groups, illegal targets and impossible capabilities',()=>{
    for (const override of [{group:24},{group:0},{group:0xfff8},{groupConfirmed:false},{mask:3},
        {mask:2},{mode:'other'},{mode:'direct',group:0},{targets:[]},{targets:[1,1]},
        {targets:[4]},{targets:[6]},{targets:[99]},{targets:['1']}]) {
        const review = reviewed();
        Object.assign(review.controls[1],override);
        assert.throws(()=>validateReview(session,review),MigrationError);
    }
    const review = reviewed();
    review.controls[0].targets=[2];
    assert.throws(()=>validateReview(session,review),MigrationError);
    review.controls.pop();
    assert.throws(()=>validateReview(session,review),MigrationError);
    const disabled = structuredClone(session);
    disabled.baseline.lamps[0].enabled=false;
    assert.throws(()=>validateReview(disabled,reviewed(disabled)),MigrationError);
});

test('multiple direct targets require measured space for every destination and cluster',()=>{
    const s = structuredClone(session);
    s.devices.push({id:7,type:'lightbulb',profile:'rgb',expected:'rgb',role:'extra',existing:false});
    const review = reviewed(s);
    const row = review.controls[0];
    Object.assign(row,{targets:[1,7],mask:5});
    for (const directCapacity of [null,2,3,4.1,256,'4']) {
        row.directCapacity=directCapacity;
        assert.throws(()=>validateReview(s,review),MigrationError);
    }
    row.directCapacity=4;
    assert.deepEqual(validateReview(s,review)[0],{...assignments[0],targets:[1,7],mask:5});
    row.mask=7;
    assert.throws(()=>validateReview(s,review),MigrationError);
});

test('all mapped outputs must fit simultaneously before the first reset',()=>{
    const s = structuredClone(session);
    s.devices.push({id:7,type:'lightbulb',profile:'rgb',expected:'rgb',role:'extra',existing:false});
    for (let i=0;i<14;i++) s.baseline.lamps.push({id:'extra-'+i,peer:{type:'matter',node:String(900+i)}});
    const review = reviewed(s);
    assert.deepEqual(validateReview(s,review),assignments);
    review.controls[2].targets=[7];
    assert.throws(()=>validateReview(s,review),/Insufficient ESP/);
});
