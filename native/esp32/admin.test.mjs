import test from "node:test";
import assert from "node:assert/strict";
import { createHash, randomBytes } from "node:crypto";
import { chmodSync, mkdtempSync, rmSync, symlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createServer } from "node:tls";
import { once } from "node:events";
import { request, administer } from "./admin.mjs";

const loopback = "127.0.0.1";
function fixture(t) {
    const dir = mkdtempSync(join(tmpdir(),"lh-admin-"));
    t.after(() => rmSync(dir,{recursive:true,force:true}));
    const key = join(dir,"key"), psk = randomBytes(32);
    writeFileSync(key,psk,{mode:0o600});
    return {dir,key,psk};
}
async function mock(t, psk, respond) {
    const server = createServer({
        minVersion:"TLSv1.2",maxVersion:"TLSv1.2",ciphers:"PSK-AES128-GCM-SHA256",
        pskCallback:(_,identity) => identity === "lighthome-admin-v1" ? psk : null,
    },socket => {
        let data = Buffer.alloc(0);
        socket.on("error",()=>{});
        socket.on("data",chunk => {
            data = Buffer.concat([data,chunk]);
            if (data.length < 45 || data.length < 45+data.readUInt32BE(9)) return;
            assert.equal(data.length,45+data.readUInt32BE(9));
            const reply = respond(data);
            socket.write(reply.slice(0,4));
            socket.end(reply.slice(4));
        });
    });
    server.listen(0,loopback);
    await once(server,"listening");
    t.after(() => server.close());
    return server.address().port;
}

test("all administration commands use one authenticated frame each",async t => {
    const {dir,key,psk}=fixture(t);
    const rev = "9007199254740993";
    const file = join(dir,"topology"), image = join(dir,"image");
    const compact = '{"lamps":[],"wheels":[],"colorProfile":{"gamma":2.0}}';
    writeFileSync(file,compact.replaceAll(",",",\n  "));
    const bytes = randomBytes(24000);
    bytes[0] = 0xe9;
    writeFileSync(image,bytes);
    const hash = data => createHash("sha256").update(data).digest("hex");
    const plan = hash(compact), stage = hash(bytes);
    const status = {ok:true,revision:rev,lamps:3,wheels:1,running:true,slot:"ota_0",pending:false,
        uptime_ms:5000,free:40000,rssi:-52};
    const config = {ok:true,revision:rev,topology:JSON.parse(compact)};
    const review = {revision:rev,changed:true,lamps:0,wheels:0,"diff.colorProfile":true,digest:plan};
    let count = 0;
    const port = await mock(t,psk,data => {
        const op = ++count;
        assert.equal(data[0],op);
        assert.equal(data.readBigUInt64BE(1),[3,4,5].includes(op) ? BigInt(rev) : 0n);
        assert.equal(data.toString("hex",13,45),[3,4].includes(op) ? plan : [8,9].includes(op) ? stage : "0".repeat(64));
        assert.deepEqual(data.subarray(45),op===3 ? Buffer.from(compact) : op===8 ? bytes : Buffer.alloc(0));
        return JSON.stringify({...([null,status,config,review][op] ?? {ok:true}),unexpected:"ignored"})+"\n";
    });
    const commands = [["status"],["config"],["plan",rev,file],["apply",rev,plan],["rebind",rev],
        ["stop"],["restart"],["stage",image],["activate",stage],["confirm"]];
    for (const [i,args] of commands.entries()) {
        const result = await administer(loopback,key,args,port);
        assert.deepEqual(result,[status,config,review][i] ?? (i===7 ? {ok:true,digest:stage} : {ok:true}));
    }
    assert.equal(count,10);
});

test("wrong key, key permissions, links, malformed arguments and stale plans fail closed",async t => {
    const {dir,key,psk}=fixture(t);
    let count=0;
    const port = await mock(t,psk,() => {
        count++;
        return '{"revision":"1","digest":"wrong"}\n';
    });
    const run = (k,...args) => administer(loopback,k,args,port);
    const wrong = join(dir,"wrong");
    writeFileSync(wrong,randomBytes(32),{mode:0o600});
    await assert.rejects(run(wrong,"status"),/No verified reply/);
    const link=join(dir,"link");
    symlinkSync(key,link);
    await assert.rejects(run(link,"status"));
    chmodSync(key,0o644);
    await assert.rejects(run(key,"status"),/private/);
    chmodSync(key,0o400);
    for (const args of [[],["apply","1","abcd"],["config","1"],["rebind","0"],
            ["rebind","18446744073709551616"],["restart","now"],["stage",key]]) {
        assert.throws(()=>request(args));
    }
    assert.equal(count,0);
    const file=join(dir,"topology");
    writeFileSync(file,'{"lamps":[],"wheels":[]}');
    await assert.rejects(run(key,"plan","1",file),/digest mismatch/);
    assert.equal(count,1);
});

test("reject incomplete, oversized, malformed and explicit negative replies",async t => {
    const {key,psk}=fixture(t);
    const replies = ['{"ok":true}',"x".repeat(9500)+"\n","{bad}\n",'{"ok":false}\n'];
    const port = await mock(t,psk,()=>replies.shift());
    for (let i=0;i<4;i++) await assert.rejects(administer(loopback,key,["confirm"],port));
});

test("wheel metrics split dispatch, ack, confirmation and failures by transport", async t=>{
    const {key,psk}=fixture(t);
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],11);
        return JSON.stringify({ok:true,timings:Array.from({length:8},(_,i)=>[i,10,20,30])})+"\n";
    });
    const m=await administer(loopback,key,["timings"],port);
    assert.deepEqual(m.matter.dispatch,{count:0,last:10,mean:20,peak:30});
    assert.equal(m.hub.readback.count,6);
});

test("remote diagnostics and resume carry only typed data", async t=>{
    const {key,psk}=fixture(t);
    const radio=[[2345,"case_status",8,4]];
    const port=await mock(t,psk,data=>{
        if(data[0]===12)return JSON.stringify({ok:true,radio})+"\n";
        assert.equal(data[0],13);
        assert.equal(data.readBigUInt64BE(1),5n);
        return '{"ok":true}\n';
    });
    assert.deepEqual(await administer(loopback,key,["radio"],port),{radio});
    assert.deepEqual(await administer(loopback,key,["resume","5"],port),{ok:true});
});

test("bridge requests bind to the current revision and distinguish acceptance from live state",async t=>{
    const {key,psk}=fixture(t);
    const rev="9007199254740993";
    const cases=[
        ["bridge-status",14,2,"ready"],["bridge-open",15,3,"queued"],
        ["bridge-status",14,5,"open"],["bridge-close",16,8,"closing"],
        ["bridge-status",14,6,"joining"],["bridge-status",14,7,"active"],
        ["bridge-status",14,10,null],["bridge-open",15,7,null],
        ["bridge-close",16,5,null],["bridge-open",15,3,null,"1"],
    ];
    let i=0;
    const port=await mock(t,psk,data=>{
        const [,op,phase,,revision=rev]=cases[i++];
        assert.equal(data[0],op);
        assert.equal(data.readBigUInt64BE(1),BigInt(rev));
        assert.deepEqual(data.subarray(9),Buffer.alloc(36));
        return JSON.stringify({ok:true,revision,phase,unexpected:"filtered"})+"\n";
    });
    for (const [command,,,phase] of cases){
        const result=administer(loopback,key,[command,rev],port);
        if(phase===null)await assert.rejects(result,/Invalid device response/);
        else assert.deepEqual(await result,{ok:true,revision:rev,phase});
    }
    for(const args of [["bridge-open"],["bridge-open","0"],["bridge-open",rev,"extra"]])
        await assert.rejects(administer(loopback,key,args,port));
    assert.equal(i,cases.length);
});

test("accessory import checks eligibility before consuming a bounded binary pipe",async t=>{
    const {key,psk}=fixture(t);
    const revision="42";
    const prefix=Buffer.from([76,72,65,73,1,0]);
    const payload=randomBytes(128);
    const expected=Buffer.concat([prefix,payload]);
    let eligible=false, requests=0, uploads=0;
    const port=await mock(t,psk,data=>{
        requests++;
        assert.equal(data.readBigUInt64BE(1),42n);
        if(data[0]===17){
            assert.equal(data.length,45);
            return JSON.stringify({ok:true,revision,identity:"empty",eligible})+"\n";
        }
        assert.equal(data[0],18);
        uploads++;
        assert.equal(data.readUInt32BE(9),expected.length);
        assert.ok(data.subarray(13,45).equals(createHash("sha256").update(expected).digest()));
        assert.ok(data.subarray(45).equals(expected));
        return JSON.stringify({ok:true,revision,identity:"stored",eligible:false,extra:"filtered"})+"\n";
    });
    const run=input=>administer(loopback,key,["bridge-import",revision],port,input);
    await assert.rejects(run({isTTY:true}),/binary pipe/);
    assert.equal(requests,0);
    await assert.rejects(run([prefix,payload]),/unavailable/);
    assert.ok(prefix.equals(expected.subarray(0,6)));
    eligible=true;
    const big=randomBytes(3073);
    await assert.rejects(run([big]),/Oversized/);
    assert.ok(big.every(x=>x===0));
    await assert.rejects(run([Buffer.from("invalid")]),/Invalid factory/);
    assert.equal(uploads,0);
    assert.deepEqual(await run([prefix,payload]),{ok:true,revision,identity:"stored",eligible:false});
    assert.ok(prefix.every(x=>x===0) && payload.every(x=>x===0));
    assert.equal(uploads,1);
});

test("factory client rejects stale or inconsistent identity replies without consuming input",async t=>{
    const {key,psk}=fixture(t);
    const replies=[["41","empty",true],["42","stored",true],["42","unavailable",true],["42","empty",1]];
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],17);
        const [revision,identity,eligible]=replies.shift();
        return JSON.stringify({ok:true,revision,identity,eligible})+"\n";
    });
    while(replies.length)await assert.rejects(administer(loopback,key,["bridge-import","42"],port,[]),/Invalid device response/);
    assert.throws(()=>request(["bridge-import","42","extra"]),/Usage/);
});

test("Zigbee administration reports bounded admission separately from device verification",async t=>{
    const {key,psk}=fixture(t);
    const revision="42";
    const snapshot={ok:true,revision,started:true,ready:true,channel:15,failure:0,remaining_ms:0,result:0};
    const cases=[
        ["status",19,{},"none"],["resume",20,{ready:false,channel:0},"none"],
        ["open",21,{remaining_ms:60000,result:1},"empty"],
        ["status",19,{remaining_ms:48000,result:4},"unresolved"],
        ["close",22,{result:2},"one"],["status",19,{result:3},"ambiguous"],
        ["status",19,{revision:"41"}],["status",19,{channel:27}],
        ["status",19,{ready:false,result:2}],["status",19,{result:5}],
        ["open",21,{remaining_ms:60001,result:1}],["open",21,{result:1}],
        ["close",22,{remaining_ms:1}],["status",19,{failure:1}],
    ];
    let i=0;
    const port=await mock(t,psk,data=>{
        const [,op,changes]=cases[i++];
        assert.equal(data[0],op);
        assert.equal(data.readBigUInt64BE(1),42n);
        assert.deepEqual(data.subarray(9),Buffer.alloc(36));
        return JSON.stringify({...snapshot,...changes,extra:"filtered"})+"\n";
    });
    for(const [suffix,,changes,result] of cases){
        const body=administer(loopback,key,["zigbee-"+suffix,revision],port);
        if(result)assert.deepEqual(await body,{...snapshot,...changes,result});
        else await assert.rejects(body,/Invalid device response/);
    }
    assert.throws(()=>request(["zigbee-open","0"]),/revision/);
    assert.throws(()=>request(["zigbee-open","42","120"]),/Usage/);
});

test("network probe produces revision-bound evidence accepted by the migration parser",async t=>{
    const {parseMigrationInventory}=await import("./migration-inventory.mjs");
    const {key,psk}=fixture(t);
    const revision="42";
    const baseline={ok:true,revision,coordinator:"0123456789abcdef",pan:"1234567890abcdef",
        ieee:"fedcba9876543210",endpoint:1,profile:1};
    const variants=[{profile:1},{profile:2},{profile:3},{profile:4,endpoint:240},
        {revision:"43"},{coordinator:baseline.ieee},{ieee:"ffffffffffffffff"},
        {pan:"0000000000000000"},{endpoint:0},{endpoint:241},{profile:0},{profile:"4"}];
    let i=0;
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],23);
        assert.equal(data.readBigUInt64BE(1),42n);
        assert.deepEqual(data.subarray(9),Buffer.alloc(36));
        return JSON.stringify({...baseline,...variants[i++]})+"\n";
    });
    const run=()=>administer(loopback,key,["zigbee-probe",revision],port);
    for(const kind of ["white","level","outlet","rgb"]){
        const {profile,endpoint,zigbeeNetwork,zigbeeProbes}=await run();
        const inventory=parseMigrationInventory({fabricPeers:["owned local_node=8 reservations=0/64"],
            matterInspections:[],zigbeeNetwork,zigbeeProbes});
        assert.equal(profile,kind);
        assert.equal(inventory.zigbee.get(baseline.ieee+":"+endpoint),kind);
    }
    while(i<variants.length)await assert.rejects(run(),/Invalid device response/);
    assert.throws(()=>request(["zigbee-probe","42","1"]),/Usage/);
});

test("inventory and verified probe preserve the migration assistant's identity bindings",async t=>{
    const {key,psk}=fixture(t);
    const revision="42", coordinator="0102030405060708", pan="1112131415161718", ieee="2122232425262728";
    const replies=[{previous:""},{previous:ieee},{previous:coordinator},{previous:"?"},{previous:"",revision:"41"},
        {ieee,endpoint:3,profile:1}];
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],replies.length===1 ? 23 : 24);
        assert.equal(data.readBigUInt64BE(1),42n);
        return JSON.stringify({ok:true,revision,coordinator,pan,...replies.shift()})+"\n";
    });
    const run=()=>administer(loopback,key,["zigbee-inventory",revision],port);
    assert.deepEqual(await run(),{ok:true,revision,network:[coordinator,pan],previousJoin:null});
    assert.equal((await run()).previousJoin,ieee);
    for(let i=0;i<3;i++)await assert.rejects(run(),/Invalid device response/);
    const result=await administer(loopback,key,["zigbee-probe",revision],port);
    assert.deepEqual(result.network,[coordinator,pan]);
    assert.deepEqual(result.lamp,{peer:{type:"zigbee",ieee},endpoint:3,profile:"white"});
});

test("binding frames pin source, target, network, revision, digest and acknowledgement",async t=>{
    const {key,psk}=fixture(t);
    const revision="42", network=["1122334455667788","abcdef0123456789"];
    const source={ieee:"2132435465768798",endpoint:3},target={ieee:"8877665544332211",endpoint:5};
    const step={network,source,target,group:123,cluster:4,mask:1,kind:"motion"};
    let bad={};
    const port=await mock(t,psk,frame=>{
        const op=frame[0],body=frame.subarray(45);
        assert.equal(frame.readBigUInt64BE(1),42n);
        if(op===26 || op===27) {
            assert.equal(body.toString("hex"),network.join("")+source.ieee+"03"+target.ieee+"05007b00040102");
            assert.deepEqual(frame.subarray(13,45),createHash("sha256").update(body).digest());
        } else assert.equal(body.length,0);
        return JSON.stringify({ok:true,revision,bindingVersion:1,groupBind:false,coordinator:network[0],
            pan:network[1],...source,mask:3,digest:frame.toString("hex",13,45),acknowledged:op===27,...bad})+"\n";
    });
    const run=(cmd,...args)=>administer(loopback,key,[cmd,revision,...args],port);
    assert.deepEqual(await run("zigbee-source"),{revision,network,source,mask:3});
    assert.equal((await run("binding-support")).groupBind,false);
    assert.equal((await run("binding-plan",step)).acknowledged,false);
    assert.equal((await run("binding-apply",step)).acknowledged,true);
    for(bad of [{revision:"43"},{digest:"0".repeat(64)},{acknowledged:false}])
        await assert.rejects(run("binding-apply",step));
    bad={mask:8};await assert.rejects(run("zigbee-source"));
    for(const value of ["command-line", {...step,group:0},{...step,target:source},{...step,cluster:0}])
        assert.throws(()=>request(["binding-plan",revision,value]));
});

test("live power uses the exact enabled direct slot, revision and confirmed value",async t=>{
    const {key,psk}=fixture(t);
    const target={id:"test",enabled:true,peer:{type:"zigbee",ieee:"0123456789abcdef"},endpoint:2};
    let sent=0, mismatch=false;
    const port=await mock(t,psk,data=>{
        const reply={ok:true,revision:"7"};
        if(data[0]===2) reply.topology={lamps:[{...target,id:"disabled",enabled:false},target],wheels:[]};
        else {
            sent++;
            assert.equal(data[0],29);
            assert.equal(data.readBigUInt64BE(1),7n);
            assert.equal(data.subarray(45,55).toString("hex"),"010123456789abcdef02");
            assert.equal(data[55],[2,0,1,0,2][sent-1]);
            reply.digest=createHash("sha256").update(data.subarray(45)).digest("hex");
            reply.on=data[55]!==0 || mismatch;
            if(mismatch && data[55]===2)reply.digest="0".repeat(64);
        }
        return JSON.stringify(reply)+"\n";
    });
    const run=(op,id="test",rev="7")=>administer(loopback,key,["zigbee-power",rev,id,op],port);
    await assert.rejects(run("on","disabled"));
    await assert.rejects(run("on","test","8"));
    await assert.rejects(run("toggle"));
    assert.equal(sent,0);
    for(const op of ["read","off","on"])assert.deepEqual(await run(op),{revision:"7",on:op!=="off"});
    mismatch=true;
    await assert.rejects(run("off"));
    await assert.rejects(run("read"));
    assert.equal(sent,5);
});

test("motion inspection separates observed traffic from table evidence",async t=>{
    const {key,psk}=fixture(t);
    const target={network:["0000000000000001","0000000000000002"],
        source:{ieee:"0000000000000003",endpoint:1},target:{ieee:"0000000000000004",endpoint:2}};
    let corrupt=false;
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],30);
        assert.equal(data.length,80);
        const table=data[79]===2 || data[79]===4;
        return JSON.stringify({ok:true,revision:"4",digest:createHash("sha256").update(data.subarray(45)).digest("hex"),
            ...(data[79]>=5?{received:3,onoff:2,control:7,hints:corrupt?3:1,flagged:0}:{}),
            count:1,group:table?0:45,direct:table,ctrl:0,ontime:table?0:600,ambiguous:corrupt && data[79]<5})+"\n";
    });
    const run=mode=>administer(loopback,key,["zigbee-motion","4",{...target,mode}],port);
    assert.equal((await run("table")).direct,true);
    assert.equal((await run("child-table")).direct,true);
    assert.equal((await run("child-observe")).received,3);
    assert.equal((await run("child-read")).control,7);
    assert.equal((await run("child-read")).hints,1);
    assert.equal((await run("read")).group,45);
    await assert.rejects(run("write"));
    corrupt=true;
    await assert.rejects(run("child-read"));
    await assert.rejects(run("read"));
});

test("HomeKit status binds the revision and never overwrites a provisioned bridge",async t=>{
    const {key,psk}=fixture(t);
    const state={ok:true,revision:"5",phase:"online",devices:4,paired:true,psram:8388608,psramFree:7400000,internalFree:31000,internalLargest:13000};
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],31);
        assert.equal(data.length,45);
        return JSON.stringify(state)+"\n";
    });
    assert.deepEqual(await administer(loopback,key,["homekit-status","5"],port),state);
    await assert.rejects(administer(loopback,key,["homekit-status","6"],port));
    await assert.rejects(administer(loopback,key,["homekit-setup","5"],port),/unavailable/);
    assert.throws(()=>request(["homekit-setup","5","extra"]));
    assert.equal(request(["homekit-setup","5"]).header[0],32);
});

test("HomeKit factory verifier matches the firmware on nonnumeric input",async()=>{
    const {verifier}=await import("./homekit/provision.mjs");
    const result=verifier(Buffer.from("abcdefgh"),Buffer.alloc(16));
    assert.equal(result.length,384);
    assert.equal(createHash("sha512").update(result).digest("hex"),
        "4c5fc28f255b3008ff225c9b64c4ea1e256ffce9206764c1dea92d6bf7824800"+
        "45d6139a364edc527c238dc9711b7561daea8d251f73610faec9b875d08ec582");
});

test("HomeKit discovery reopens using only the revision",async t=>{
    const {key,psk}=fixture(t);
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],33);
        assert.equal(data.length,45);
        assert.equal(data.readBigUInt64BE(1),5n);
        return JSON.stringify({ok:true,revision:"5",phase:"expired",devices:4,paired:false})+"\n";
    });
    assert.equal((await administer(loopback,key,["homekit-open","5"],port)).phase,"expired");
});

test("HomeKit selection plans edit only one flag and preserve exact topology data",async t=>{
    const {key,psk}=fixture(t);
    const revision="9007199254740993";
    const lamp='"id":"desk","peer":{"type":"zigbee","ieee":"0123456789abcdef"},"endpoint":1,"profile":"white"';
    const raw=entry=>String.raw`{"wheels":[{"node":18446744073709551611,"positions":[{"power":["desk"]}]}],"lamps" : [ {"id":"other","peer":{"type":"zigbee"},"appleHome":true},  {${entry}} ],"colorProfile":{"gamma": 2.00,"rgbSplit":4e-1},"future":"escaped \" ,} ] \\ \u0061"}`;
    let current=raw(lamp), sent=0, override={};
    const port=await mock(t,psk,frame=>{
        if(frame[0]===2)return `{"ok":true,"revision":"${revision}","topology":${current}}\n`;
        assert.equal(frame[0],3); // Never apply, stop or restart.
        sent++;
        const body=frame.subarray(45);
        assert.equal(frame.readBigUInt64BE(1),BigInt(revision));
        const digest=createHash("sha256").update(body).digest("hex");
        assert.equal(frame.toString("hex",13,45),digest);
        const changed=current!==body.toString();
        current=body.toString();
        return JSON.stringify({revision,changed,lamps:2,wheels:1,"diff.colorProfile":false,digest,...override})+"\n";
    });
    const run=op=>administer(loopback,key,["homekit-plan",revision,"desk",op],port);
    const plan=await run("on");
    assert.equal(current,raw(lamp+',"appleHome":true'));
    assert.equal(plan.digest,createHash("sha256").update(current).digest("hex"));
    assert.deepEqual(plan["diff.appleHome"],{id:"desk",from:false,to:true});
    assert.equal((await run("on")).changed,false);
    assert.deepEqual((await run("off"))["diff.appleHome"],{id:"desk",from:true,to:false});
    assert.equal(current,raw(lamp));
    assert.equal((await run("off")).changed,false);
    current=raw('"appleHome":false,'+lamp);
    await run("on");
    assert.equal(current,raw('"appleHome":true,'+lamp));
    await run("off");
    assert.equal(current,raw(lamp));
    assert.equal(sent,6);
    for(override of [{"diff.colorProfile":true},{wheels:0},{lamps:3},{digest:"bad"},{revision:"1"},{changed:false}]) {
        current=raw(lamp);
        await assert.rejects(run("on"));
    }
});

test("HomeKit list filters identifiers and rejects unavailable outputs before staging",async t=>{
    const {key,psk}=fixture(t);
    const revision="42";
    const lamps=[
        {id:"light",peer:{type:"zigbee",ieee:"0123456789abcdef"},appleHome:true},
        {id:"inactive",enabled:false,peer:{type:"zigbee"}},
        {id:"gateway",peer:{type:"tradfri",id:12}},
        {id:"native",peer:{type:"matter",node:"22"}},
    ];
    const port=await mock(t,psk,frame=>{
        assert.equal(frame[0],2);
        return JSON.stringify({ok:true,revision,topology:{lamps,wheels:[]}})+"\n";
    });
    const run=(...args)=>administer(loopback,key,args,port);
    assert.deepEqual(await run("homekit-list"),{revision,devices:[
        {id:"light",transport:"zigbee",enabled:true,eligible:true,appleHome:true},
        {id:"inactive",transport:"zigbee",enabled:false,eligible:false,appleHome:false},
        {id:"gateway",transport:"tradfri",enabled:true,eligible:false,appleHome:false},
        {id:"native",transport:"matter",enabled:true,eligible:false,appleHome:false}
    ]});
    for(const id of ["inactive","gateway","native","missing"])
        await assert.rejects(run("homekit-plan",revision,id,"on"));
    await assert.rejects(run("homekit-list","extra"));
    await assert.rejects(run("homekit-plan",revision,"light","toggle"));
    await assert.rejects(run("homekit-plan","41","light","off"),/revision changed/);
    lamps.push({...lamps[0]});
    await assert.rejects(run("homekit-plan",revision,"light","off"));
    lamps.pop();
    lamps[0].appleHome=1;
    await assert.rejects(run("homekit-plan",revision,"light","off"));
});

test("remote Zigbee neighbor report distinguishes absent peers and invalid evidence",async t=>{
    const {key,psk}=fixture(t);
    const target={network:["0000000000000001","0000000000000002"],mode:"router",
        source:{ieee:"0000000000000003",endpoint:1},target:{ieee:"0000000000000004",endpoint:2}};
    const sample={entries:2,relationship:1,lqi:160,controllerLqi:110};
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],30);
        assert.equal(data[79],3);
        return JSON.stringify({ok:true,revision:"4",digest:createHash("sha256").update(data.subarray(45)).digest("hex"),
            ...sample})+"\n";
    });
    const run=()=>administer(loopback,key,["zigbee-motion","4",target],port);
    assert.deepEqual(await run(),{revision:"4",...sample});
    sample.entries=1;
    await assert.rejects(run());
    sample.relationship=-1;
    await assert.rejects(run());
    sample.lqi=-1;
    assert.deepEqual(await run(),{revision:"4",...sample});
});

test("motion sink plan requires a single existing lamp binding and a matching board digest",async t=>{
    const {key,psk}=fixture(t);
    const step={network:["0000000000000001","0000000000000002"],mode:"child-table",
        source:{ieee:"0000000000000003",endpoint:1},target:{ieee:"0000000000000004",endpoint:1}};
    let count=1, sink=false, wrong=false;
    const port=await mock(t,psk,data=>{
        assert.equal(data[79],4);
        const digest=wrong?"":createHash("sha256").update(data.subarray(45)).digest("hex");
        return JSON.stringify({ok:true,revision:"4",digest,...(data[0]===35?{acknowledged:true}:
            {count,group:0,direct:true,sink,ctrl:0,ontime:0,ambiguous:false})})+"\n";
    });
    const run=op=>administer(loopback,key,[op,"4",step],port);
    assert.throws(()=>request(["motion-sink-apply","4",{...step,mode:"read"}]));
    const plan=await run("motion-sink-plan");
    assert.equal((await run("motion-sink-apply")).digest,plan.digest);
    count=2;
    await assert.rejects(run("motion-sink-plan"));
    sink=true;
    assert.equal((await run("zigbee-motion")).sink,true);
    await assert.rejects(run("motion-sink-plan"));
    wrong=true;
    await assert.rejects(run("motion-sink-apply"));
});

test("air observation keeps unauthenticated or ambiguous group results out of the admin client",async t=>{
    const {key,psk}=fixture(t);
    const step={network:["0000000000000001","0000000000000002"],
        source:{ieee:"0000000000000003",endpoint:1},target:{ieee:"0000000000000004",endpoint:1}};
    let stats={frames:3,valid:2,controls:10,verified:1,dropped:0,count:2,group:123,ctrl:0,ontime:600,ambiguous:false};
    const port=await mock(t,psk,data=>{
        assert.equal(data[0],30);
        assert.ok([7,8].includes(data[79]));
        const digest=createHash("sha256").update(data.subarray(45)).digest("hex");
        return JSON.stringify({ok:true,revision:"4",digest,...stats})+"\n";
    });
    const run=mode=>administer(loopback,key,["zigbee-motion","4",{...step,mode}],port);
    assert.equal((await run("air-observe")).group,123);
    assert.equal((await run("air-read")).count,2);
    stats.ambiguous=true;
    await assert.rejects(run("air-read"));
    stats.ambiguous=false;stats.valid=0;
    await assert.rejects(run("air-read"));
    stats.count=0;
    await assert.rejects(run("air-read"));
});

test("owner grants bind the exact certificate fingerprint, ASCII device and revision over PSK",async t=>{
    const {key,psk}=fixture(t);
    const revision="9007199254740993";
    const principal=createHash("sha256").update("synthetic phone certificate").digest();
    const id="a-"+"9".repeat(38);
    const payload=Buffer.concat([principal,Buffer.from(id)]);
    const digest=createHash("sha256").update(payload).digest("hex");
    const grant={ok:true,revision,digest,granted:true};
    const revoke={ok:true,revoked:true};
    let override={};
    const port=await mock(t,psk,frame=>{
        if(frame[0]===37){
            assert.deepEqual(frame.subarray(1),Buffer.alloc(44));
            return JSON.stringify({...revoke,...override})+"\n";
        }
        assert.equal(frame[0],36);
        assert.equal(frame.readBigUInt64BE(1),BigInt(revision));
        assert.equal(frame.readUInt32BE(9),72);
        assert.deepEqual(frame.subarray(45),payload);
        assert.equal(frame.toString("hex",13,45),digest);
        return JSON.stringify({...grant,...override})+"\n";
    });
    const run=()=>administer(loopback,key,["phone-power-grant",revision,principal.toString("hex").toUpperCase(),id],port);
    const revokeAll=()=>administer(loopback,key,["phone-power-revoke"],port);
    override={extra:"filtered"};
    assert.deepEqual(await run(),grant);
    assert.deepEqual(await revokeAll(),revoke);
    for(override of [{revision:"5"},{digest:"0".repeat(64)},{granted:false},{granted:1},{ok:false}])
        await assert.rejects(run());
    for(override of [{revoked:false},{revoked:1},{ok:false}])
        await assert.rejects(revokeAll());
});

test("phone power admin rejects malformed fingerprints, IDs and unexpected arguments",()=>{
    const fingerprint="ab".repeat(32);
    const grant=(hash,id,revision="1")=>request(["phone-power-grant",revision,hash,id]);
    assert.equal(grant(fingerprint,"a").body.length,33);
    for(const hash of ["",fingerprint.slice(1),fingerprint+"a","0".repeat(64),"g".repeat(64),null])
        assert.throws(()=>grant(hash,"lamp"),/fingerprint/);
    for(const id of ["","-x","0a","LIGHT","a_b","a\0b","a\n","ä","a".repeat(41),null])
        assert.throws(()=>grant(fingerprint,id),/device ID/);
    for(const rev of ["0","-1","18446744073709551615"])
        assert.throws(()=>grant(fingerprint,"desk",rev),/revision/);
    assert.throws(()=>request(["phone-power-grant","1",fingerprint]),/Usage/);
    assert.throws(()=>request(["phone-power-revoke","1"]),/Usage/);
});
