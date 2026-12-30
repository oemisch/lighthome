import test from 'node:test';
import assert from 'node:assert/strict';
import {diagnose,observeMotion} from './diagnose.mjs';

function run(packed,change={}) {
    const status={revision:'5',running:true,pending:false,slot:'ota_0',uptime_ms:1000,lamps:2};
    const topology={lamps:['matter','zigbee','zigbee'].map(type=>({enabled:true,peer:{type}}))};
    const replies=[
        ['status',status],['config',{revision:'5',topology}],
        ['radio',{radio:[[900,'zb_cycles',1,1],[1100,'zb_cycles',1,1],[17000,'zb_cycles',0,1],
            [18000,'zb_cycles',1,packed],[21000,'zb_cycles',2,1]]}],
        ['status',{...status,uptime_ms:36000,...change}]
    ];
    return diagnose(async request=>{
        const [name,value]=replies.shift();
        assert.deepEqual(request,[name]);
        return value;
    }, async ms=>assert.equal(ms,35000));
}
test('report complete observation windows only, without identifying devices',async()=>{
    assert.deepEqual((await run(0x02020103)).outputs,[
        {slot:1,windows:[{ms:18000,completed:3,failed:1,lastError:'timeout',phase:'level'}],
            fresh:true,evidence:'observed'},
        {slot:2,windows:[],fresh:false,evidence:'insufficient'}
    ]);
});
test('reject invalid summaries and changing controllers',async()=>{
    for(const packed of [0,-1,0x04000000,0x20001,0x100,0x990101])await assert.rejects(run(packed));
    for(const change of [{revision:'6'},{pending:true},{slot:'ota_1'},{uptime_ms:400}])
        await assert.rejects(run(1,change));
});

const selection={revision:'5',network:['0000000000000001','0000000000000002'],
    source:{ieee:'0000000000000003',endpoint:1},target:{ieee:'0000000000000004',endpoint:1}};
async function capture({aps=12,verified=1,change={},on=false,reboot=false}={}) {
    const samples=[];
    let tick=0;
    await observeMotion(async ([op,rev,arg])=>{
        if(op==='status')return {running:true,revision:'5',pending:false,slot:'ota_0',
            uptime_ms:reboot && tick===2?0:10000+tick*5000};
        if(op==='config')return {revision:'5',topology:{lamps:[{enabled:true,endpoint:1,
            peer:{type:'zigbee',ieee:selection.target.ieee}}]}};
        assert.equal(rev,'5');
        if(op==='zigbee-power'){
            assert.equal(arg.operation,'read');
            return {on:on || tick===2};
        }
        assert.equal(op,'zigbee-motion');
        if(arg.mode==='air-header')return {aps,group:0,valid:2,command:66,secret:'private'};
        assert.equal(arg.mode,'air-read');
        const n=tick>=2?2:1;
        return {frames:n,valid:n,count:n,dropped:0,verified:tick*verified,ctrl:0,ontime:1800,
            ...(tick>=2?change:{})};
    },selection,s=>samples.push(s),async()=>{tick++});
    return samples;
}
test('observe an armed receiver without writes, stale motion, identifiers or false group zero',async()=>{
    const samples=await capture();
    assert.equal(samples.length,60);
    assert.equal(samples[0].baseline,'ready');
    assert.equal(samples[0].delta.count,0);
    assert.equal(samples[1].lastHeader.group,0);
    assert.equal(samples[1].lastTimed.ontime,1800);
    assert.equal(samples[1].on,true);
    assert.equal(samples[2].lastHeader,undefined);
    assert.equal((await capture({aps:0}))[1].lastHeader.group,null);
    assert.doesNotMatch(JSON.stringify(samples),/private|000000000000000/);
});
test('withhold walk signal without control traffic or with lamp on and reject broken windows',async()=>{
    for(const opts of [{verified:0},{on:true}]){
        const result=await capture(opts);
        assert.equal(result.length,1);
        assert.equal(result[0].baseline,'inconclusive');
    }
    for(const change of [{frames:0},{verified:65535},{dropped:1},{ambiguous:true}])
        await assert.rejects(capture({change}),/Window reset/);
    await assert.rejects(capture({reboot:true}),/Controller changed/);
});
