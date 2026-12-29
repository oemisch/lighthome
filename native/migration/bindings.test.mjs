import test from 'node:test';
import assert from 'node:assert/strict';
import { initialize,recordPair,candidate,advance,outstanding } from './session.mjs';
import { reviewTemplate } from './readiness.mjs';
import { approve,mappings,allowOutput,prepareControl,recordSource,stepsFor,bind,verified,checkInventory } from './bindings.mjs';
import { wireless } from './wifi.mjs';
import { request } from '../esp32/admin.mjs';

const network=['0102030405060708','1112131415161718'];
const target={ieee:'2122232425262728',endpoint:2};
const source={ieee:'3132333435363738',endpoint:3};
const inventory={devices:[
    {id:1,name:'Desk',type:'lightbulb',profile:'white'},
    {id:2,name:'Button',type:'remote',model:'A',firmware:'1.2',profile:null},
    {id:3,name:'Motion',type:'motionSensor',model:'B',firmware:'3.4',profile:null},
],groups:[]};
const fresh=initialize({revision:'11',topology:{lamps:[],wheels:[]}},inventory);
function fixture() {
    const review=reviewTemplate(fresh);
    review.censusComplete=true;
    for(const c of review.controls)Object.assign(c,{targets:[1],mappingConfirmed:true,spareTested:true,
        mode:c.id===2?'direct':'fixed',group:c.id===2?0:321,groupConfirmed:true,mask:c.id===2?7:1});
    const approved=approve(fresh,review,inventory);
    const batch=recordPair({...approved,pending:1},{network,lamp:{endpoint:2,peer:{type:'zigbee',ieee:target.ieee},profile:'white'}});
    const next=advance(batch,{revision:'12',topology:candidate(batch)},inventory);
    return {approved,review,next};
}
function pending(id=2) {
    const {next}=fixture();
    return recordSource({...prepareControl(next,id),pending:id,previousJoin:target.ieee},{network,source,mask:7});
}

test('no household admission if the census, firmware, physical tests or assignments are missing',async()=>{
    const {approved,review,next}=fixture();
    assert.throws(()=>allowOutput(fresh,1));
    assert.throws(()=>approve(fresh,review,{...inventory,devices:inventory.devices.slice(0,2)}));
    assert.throws(()=>checkInventory(next,{...inventory,devices:[...inventory.devices,{id:5,type:'remote'}]}));
    assert.throws(()=>checkInventory(next,{...inventory,groups:[{id:7,members:[2,3]}]}),/memberships/);
    assert.throws(()=>prepareControl(approved,2));
    assert.throws(()=>allowOutput(next,9));
    const calls=[];
    const wifi=wireless(null,null,async ([command])=>{calls.push(command);return {revision:'11'};});
    await assert.rejects(wifi.prepare(approved,1),/firmware/);
    assert.deepEqual(calls,['binding-support']);
    review.controls[1].mode='group';
    assert.throws(()=>mappings(approve(fresh,review,inventory)),/SDK/);
    review.controls[1].spareTested=false;
    assert.throws(()=>approve(fresh,review,inventory),/spare/);
});
test('source admission and direct binding survive a pause, verify physical behavior separately',async()=>{
    const {next}=fixture();
    let saved,active=false,previous=target.ieee,opens=0;
    const writes=[];
    const wifi=wireless(null,null,async args=>{
        const [command,revision,step]=args;
        const reply={revision:'12',ready:true,remaining_ms:0,result:'one'};
        if(command==='status')return {...reply,running:false,pending:false,slot:'ota_1',uptime_ms:245};
        if(command==='config')return {...reply,topology:next.baseline};
        assert.equal(revision,'12');
        switch(command) {
            case 'binding-support': return {...reply,bindingVersion:1,groupBind:false};
            case 'zigbee-status': if(active)previous=source.ieee;return reply;
            case 'zigbee-inventory': return {...reply,network,previousJoin:previous};
            case 'zigbee-open': assert.equal(saved.pending,2);opens++;active=true;return {...reply,remaining_ms:60000,result:'empty'};
            case 'zigbee-close': active=false;return reply;
            case 'zigbee-source': assert.equal(active,false);return {...reply,source,mask:7,network};
            case 'binding-plan':
            case 'binding-apply': {
                const digest=request(args).header.toString('hex',13);
                if(command==='binding-apply') {
                    assert.equal(saved.control.uncertain,digest);
                    writes.push(step.cluster);
                }
                return {...reply,digest,acknowledged:command==='binding-apply'};
            }
            default: assert.fail(command);
        }
    },async()=>{});
    const persist=s=>{saved=structuredClone(s);};
    const prepared=await wifi.prepare(prepareControl(next,2),2);
    const identified=await wifi.enroll(prepared,persist,()=>assert.ok(active));
    assert.deepEqual(await wifi.recover(saved),identified);
    assert.equal(opens,1);
    assert.throws(()=>verified(identified));
    await assert.rejects(bind(identified,wifi,persist,async()=>writes.length===0),/paused/);
    assert.deepEqual(writes,[6]);
    assert.throws(()=>prepareControl(saved,3));
    const complete=await bind(saved,wifi,persist,async()=>true);
    assert.deepEqual(writes,[6,8,768]);
    await assert.rejects(bind(complete,wifi,persist,async()=>true));
    const done=verified(complete);
    assert.deepEqual(outstanding(done).map(d=>d.id),[3]);
    assert.throws(()=>prepareControl(done,2));
    assert.throws(()=>recordSource({...prepareControl(done,3),pending:3},{network,source,mask:1}));
});
test('fixed sender group adds only the reviewed target, no sender bind; lost ack blocks replay',async()=>{
    const s=pending(3);
    assert.deepEqual(stepsFor(s),[{network,source,target,kind:'motion',group:321,mask:1,cluster:4}]);
    let saved,writes=0;
    const wifi={async binding(_,command){
        if(command==='binding-plan')return {digest:'a'.repeat(64)};
        writes++;throw Error('offline');
    }};
    const execute=session=>bind(session,wifi,state=>{saved=state;},async()=>true);
    await assert.rejects(execute(s),/offline/);
    await assert.rejects(execute(saved),/unresolved/);
    assert.equal(writes,1);
    assert.throws(()=>verified(saved));
});
test('reject source already mapped as a lamp, insufficient clusters and wrong network',()=>{
    const {next}=fixture();
    const session={...prepareControl(next,2),pending:2};
    for(const probe of [{source:target,mask:7,network},{source,mask:1,network},{source,mask:7,network:network.toReversed()}])
        assert.throws(()=>recordSource(session,probe));
});

test('offline interview requires an explicit census and does not infer a group from room membership',async()=>{
    const {interview}=await import('./interview.mjs');
    let review;
    await assert.rejects(interview(fresh,async()=>'NO',()=>assert.fail(),()=>{}),/off-hub/);
    const replies=['YES','YES','1','YES','direct','7','YES','YES','1','YES','fixed','321','YES','YES'];
    await interview(fresh,async()=>replies.shift(),r=>{review=r;},()=>{});
    assert.equal(replies.length,0);
    assert.deepEqual(mappings(approve(fresh,review,inventory)).map(c=>c.mode),['direct','fixed']);
});
