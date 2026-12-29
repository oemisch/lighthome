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
