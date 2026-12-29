import test from 'node:test';
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { initialize,candidate } from './session.mjs';
import { approve } from './bindings.mjs';
import { reviewTemplate } from './readiness.mjs';
import { wireless } from './wifi.mjs';
const revision='41', network=['1234567890abcdef','234567890abcdef1'];
const ieee='34567890abcdef12', old='4567890abcdef123';
const topology={lamps:[{id:'desk',peer:{type:'tradfri',id:1},endpoint:1,profile:'white'}],wheels:[]};
const inventory={devices:[{id:1,type:'lightbulb',name:'Desk',profile:'white'}],groups:[]};
const fresh=initialize({revision,topology},inventory);
const initial=approve(fresh,{...reviewTemplate(fresh),censusComplete:true},inventory);
function fixture() {
    const calls=[];
    const board={calls,previous:old,result:'one',active:false,override:()=>({})};
    async function send([command,rev,file]) {
        calls.push(command);
        assert.equal(rev,['status','config'].includes(command)?undefined:revision);
        let reply={};
        switch(command) {
            case 'status': reply={running:false,pending:false,slot:'ota_0',uptime_ms:1000}; break;
            case 'config': reply={topology}; break;
            case 'zigbee-open':
                assert.equal(board.saved.pending,1);
                board.active=true;
                board.result='empty';
                break;
            case 'zigbee-status':
                if(board.active) {board.result='one';board.previous=ieee;}
                break;
            case 'zigbee-close': board.active=false; break;
            case 'zigbee-inventory': reply={network,previousJoin:board.previous}; break;
            case 'zigbee-probe':
                assert.equal(board.active,false);
                reply={network,lamp:{peer:{type:'zigbee',ieee},endpoint:2,profile:'white'}};
                break;
            case 'plan':
                assert.equal(file,'candidate.json');
                reply={changed:true,lamps:1,wheels:0,'diff.colorProfile':false,digest:board.digest};
                break;
            default: assert.fail(command);
        }
        return {revision,ready:true,failure:0,result:board.result,remaining_ms:board.active?60000:0,
            ...reply,...board.override(command)};
    }
    const wifi=wireless(null,null,send,async()=>{});
    const pair=async (session=wifi.prepare(initial,1))=>wifi.enroll(await session,s=>{board.saved=s;},()=>{
        assert.equal(board.active,true);
        calls.push('prompt');
    });
    return {board,wifi,pair};
}
test('persist before one bounded window, prompt only after open, probe after close and recover without reopening',async()=>{
    const {board,wifi,pair}=fixture();
    const next=await pair();
    assert.equal(next.pending,null);
    assert.deepEqual(board.calls.filter(c=>['zigbee-open','prompt','zigbee-close','zigbee-probe'].includes(c)),
        ['zigbee-open','prompt','zigbee-close','zigbee-probe']);
    assert.deepEqual(await wifi.recover(board.saved),next);
    assert.equal(board.calls.filter(c=>c==='zigbee-open').length,1);
});
test('refuse changed preflight before admission',async()=>{
    for(const [command,values] of [['status',{pending:true}],['status',{running:true}],['status',{uptime_ms:10}],
        ['config',{revision:'42'}],['config',{topology:{...topology,wheels:[{}]}}],
        ['zigbee-status',{remaining_ms:2}],['zigbee-status',{ready:false}],['zigbee-status',{result:'ambiguous'}],
        ['zigbee-inventory',{network:[network[0],old]}],['zigbee-inventory',{previousJoin:ieee}]]) {
        const {board,wifi,pair}=fixture();
        const pending=await wifi.prepare(initial,1);
        board.override=c=>c===command?values:{};
        await assert.rejects(pair(pending));
        assert.ok(!board.calls.includes('zigbee-open'));
    }
});
test('lost open or poll reply still closes and retains pending state without retry',async()=>{
    for(const command of ['zigbee-open','zigbee-status']) {
        const {board,pair}=fixture();
        board.override=c=>{if(board.active && c===command)throw Error('offline');return {};};
        await assert.rejects(pair());
        assert.equal(board.saved.pending,1);
        assert.equal(board.calls.at(-1),'zigbee-close');
        assert.equal(board.calls.filter(c=>c==='zigbee-open').length,1);
    }
});
test('refuse ambiguous or open admission, stale peer, mismatching probe and subsequent change',async()=>{
    for(const [command,values] of [['zigbee-close',{result:'ambiguous'}],['zigbee-close',{remaining_ms:1}],
        ['zigbee-inventory',{previousJoin:old}],['zigbee-probe',{network:[old,network[1]]}],
        ['zigbee-probe',{lamp:{peer:{type:'zigbee',ieee:old},endpoint:2,profile:'white'}}],
        ['zigbee-probe',{revision:'42'}],['config',{topology:{}}]]) {
        const {board,pair}=fixture();
        board.override=c=>c===command && board.calls.includes(command==='config'?'zigbee-probe':'zigbee-open')?values:{};
        await assert.rejects(pair());
        assert.equal(board.saved.pending,1);
    }
});
test('stage only a matching digest, revision, counts and unchanged color profile',async()=>{
    const {board,wifi,pair}=fixture();
    const next=await pair();
    board.digest=createHash('sha256').update(JSON.stringify(candidate(next))).digest('hex');
    const stage=()=>wifi.stage(next,'candidate.json');
    assert.equal((await stage()).digest,board.digest);
    for(const bad of [{revision:'42'},{digest:'0'.repeat(64)},{changed:false},{lamps:0},{wheels:1},{'diff.colorProfile':true}]){
        board.override=c=>c==='plan'?bad:{};
        await assert.rejects(stage());
    }
});

test('neither prepare nor enroll can open admission on an unreviewed session',async()=>{
    const {board,wifi}=fixture();
    await assert.rejects(wifi.prepare(fresh,1),/blocked/);
    await assert.rejects(wifi.enroll({...fresh,pending:1},()=>{},()=>{}),/blocked/);
    assert.deepEqual(board.calls,[]);
});
