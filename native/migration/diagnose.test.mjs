import test from 'node:test';
import assert from 'node:assert/strict';
import {diagnose} from './diagnose.mjs';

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
