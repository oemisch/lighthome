#!/usr/bin/env node
// Trusted maintenance host only. See ADMIN.md for provisioning and recovery.
import { createHash } from "node:crypto";
import { constants, openSync, fstatSync, readFileSync, closeSync } from "node:fs";
import { isIPv4 } from "node:net";
import { connect } from "node:tls";
import { pathToFileURL } from "node:url";

const cipher = "PSK-AES128-GCM-SHA256";
const commands = [
    null, ["status"], ["config"], ["plan","rev","json"], ["apply","rev","digest"],
    ["rebind","rev"], ["stop"], ["restart"], ["stage","image"], ["activate","digest"], ["confirm"], ["timings"], ["radio"], ["resume","rev"],
    ["bridge-status","rev"], ["bridge-open","rev"], ["bridge-close","rev"],
    ["bridge-identity","rev"], ["bridge-import","rev"],
    ["zigbee-status","rev"], ["zigbee-resume","rev"], ["zigbee-open","rev"], ["zigbee-close","rev"],
    ["zigbee-probe","rev"], ["zigbee-inventory","rev"],
    ["zigbee-source","rev"], ["binding-plan","rev","binding"],
    ["binding-apply","rev","binding"], ["binding-support","rev"], ["zigbee-power","rev","power"],
    ["zigbee-motion","rev","motion"], ["homekit-status","rev"], ["homekit-setup","rev"], ["homekit-open","rev"],
    ["motion-sink-plan","rev","motion"], ["motion-sink-apply","rev","motion"],
    ["phone-power-grant","rev","fingerprint","device"], ["phone-power-revoke"],
];

class AdminError extends Error {}
function check(value, message = "Invalid device response") {
    if (!value) throw new AdminError(message);
}
function readLocal(path, limit, key = false) {
    const fd = openSync(path, constants.O_RDONLY | constants.O_NONBLOCK | constants.O_NOFOLLOW);
    try {
        const s = fstatSync(fd);
        check(s.isFile() && s.size > 0 && s.size <= limit, "Invalid local file size or type");
        if (key) check(s.uid === process.getuid() && [0o400,0o600].includes(s.mode & 0o7777) &&
            s.size === 32 && s.nlink === 1, "Use a private 32-byte key owned by this user (0600 or 0400)");
        const data = readFileSync(fd);
        check(data.length === s.size, "Local file changed during read");
        return data;
    } finally { closeSync(fd); }
}

function topologyBody(bytes, preserveSpacing=false) {
    const raw = new TextDecoder("utf-8", {fatal:true}).decode(bytes);
    const parsed = JSON.parse(raw);
    check(Array.isArray(parsed?.lamps) && Array.isArray(parsed?.wheels), "Expected a topology");
    // Preserve all number spellings, escapes and duplicate keys for the
    // authoritative strict firmware parser. Remove whitespace outside strings.
    const body = preserveSpacing ? bytes :
        Buffer.from(raw.replace(/"(?:[^"\\]|\\.)*"|\s+/gu, token => token[0] === '"' ? token : ""));
    check(body.length <= 8192, "Topology exceeds device limit");
    return body;
}

// Programmatic adapter only. No private hardware identifiers in argv.
function bindingFrame(value) {
    check(value && typeof value === "object" && Array.isArray(value.network) && value.network.length===2);
    const {network,source,target,group,cluster,mask,kind}=value;
    const frame=Buffer.alloc(40);
    for(const [offset,id] of [[0,network[0]],[8,network[1]],[16,source?.ieee],[25,target?.ieee]]) {
        check(typeof id==="string" && /^[0-9a-f]{16}$/.test(id) && !/^(0{16}|f{16})$/.test(id));
        frame.write(id,offset,8,"hex");
    }
    check(new Set([network[0],source.ieee,target.ieee]).size===3);
    check([source.endpoint,target.endpoint].every(ep=>Number.isInteger(ep) && ep>=1 && ep<=240));
    check(Number.isInteger(group) && group>=0 && group<=0xfff7 &&
        [4,6,8,768].includes(cluster) && (cluster!==4 || group>0) &&
        [1,3,5,7].includes(mask) && ["switch","motion"].includes(kind));
    frame[24]=source.endpoint;
    frame[33]=target.endpoint;
    frame.writeUInt16BE(group,34);
    frame.writeUInt16BE(cluster,36);
    frame[38]=mask;
    frame[39]=kind==="switch"?1:2;
    return frame;
}

export function request([command, ...args]) {
    const opcode = commands.findIndex(entry => entry?.[0] === command);
    check(opcode > 0 && args.length === commands[opcode].length - 1,
        "Usage: node admin.mjs HOST KEYFILE COMMAND [arguments] (see ADMIN.md)");
    const header = Buffer.alloc(45);
    header[0] = opcode;
    let body;
    args.forEach((value,i) => {
        switch (commands[opcode][i+1]) {
            case "rev":
                check(/^[1-9][0-9]{0,19}$/.test(value) && BigInt(value) < (1n << 64n) - 1n, "Invalid revision");
                header.writeBigUInt64BE(BigInt(value),1);
                break;
            case "digest":
                check(/^[a-fA-F0-9]{64}$/.test(value), "Expected SHA-256 digest");
                header.write(value,13,32,"hex");
                break;
            case "fingerprint":
                check(typeof value==="string" && /^[a-fA-F0-9]{64}$/.test(value) && !/^0+$/.test(value),
                    "Expected the phone certificate SHA-256 fingerprint in hex");
                body=Buffer.from(value,"hex");
                break;
            case "device":
                check(typeof value==="string" && /^[a-z][a-z0-9-]{0,39}$/.test(value),"Invalid device ID");
                body=Buffer.concat([body,Buffer.from(value,"ascii")]);
                break;
            case "motion": {
                const mode=["read","observe","table","router","child-table","child-observe","child-read","air-observe","air-read","air-header"].indexOf(value?.mode);
                check(mode>=0 && (command==="zigbee-motion" || mode===4));
                body=bindingFrame({...value,kind:"motion",mask:1,cluster:6,group:0}).subarray(0,35);
                body[34]=mode;
                break;
            }
            case "power": {
                const {slot,ieee,endpoint,operation}=value ?? {};
                const op=["off","on","read"].indexOf(operation);
                check(Number.isInteger(slot) && slot>=0 && slot<32 && op>=0 &&
                    typeof ieee==="string" && /^[0-9a-f]{16}$/.test(ieee) && !/^(0{16}|f{16})$/.test(ieee) &&
                    Number.isInteger(endpoint) && endpoint>0 && endpoint<=240);
                body=Buffer.from([slot,...Buffer.from(ieee,"hex"),endpoint,op]);
                break;
            }
            case "binding": body = bindingFrame(value); break;
            case "json": body = Buffer.isBuffer(value) ? topologyBody(value,true) : topologyBody(readLocal(value,256*1024)); break;
            case "image":
                body = readLocal(value,0x480000);
                check(body[0] === 0xe9 && body.length >= 1024, "Expected ESP application image");
                break;
        }
    });
    if (body) {
        header.writeUInt32BE(body.length,9);
        createHash("sha256").update(body).digest().copy(header,13);
    }
    return {command,header,body};
}

function response(line, {command,header,body,keepSource}) {
    const source = new TextDecoder("utf-8",{fatal:true}).decode(line);
    const reply = JSON.parse(source);
    check(reply?.ok !== false, "Request rejected by device");
    const digest = header.toString("hex",13);
    const {revision, lamps, wheels} = reply;
    if (command === "plan") {
        check(revision === header.readBigUInt64BE(1).toString() && reply.digest === digest,
            "Device plan revision or digest mismatch");
        check(typeof reply.changed === "boolean" && typeof reply["diff.colorProfile"] === "boolean" &&
            Number.isInteger(lamps) && Number.isInteger(wheels));
        return {revision,changed:reply.changed,lamps,wheels,"diff.colorProfile":reply["diff.colorProfile"],digest};
    }
    check(reply.ok === true);
    if (command==="phone-power-grant") {
        check(revision===header.readBigUInt64BE(1).toString() && reply.digest===digest && reply.granted===true,
            "Unverified phone power grant");
        return {ok:true,revision,digest,granted:true};
    }
    if (command==="phone-power-revoke") {
        check(reply.revoked===true,"Unverified phone power revocation");
        return {ok:true,revoked:true};
    }
    if (command==="homekit-status" || command==="homekit-setup" || command==="homekit-open") {
        const {phase,devices,paired}=reply;
        check(revision===header.readBigUInt64BE(1).toString() &&
            ["checking","empty","setup","waiting","starting","online","expired","failed"].includes(phase) &&
            Number.isInteger(devices) && devices>=0 && devices<=16 && typeof paired==="boolean");
        const result={ok:true,revision,phase,devices,paired};
        if (reply.psram!==undefined) {
            for (const key of ["psram","psramFree","internalFree","internalLargest"]) {
                check(Number.isSafeInteger(reply[key]) && reply[key]>=0);
                result[key]=reply[key];
            }
            check(result.psramFree<=result.psram);
        }
        return result;
    }
    if (command==="motion-sink-apply") {
        check(revision===header.readBigUInt64BE(1).toString() && reply.digest===digest &&
            reply.acknowledged===true);
        return {revision,digest,acknowledged:true};
    }
    if (command==="zigbee-motion" || command==="motion-sink-plan") {
        const {count,group,direct,ctrl,ontime,ambiguous}=reply;
        const uint=(n,max)=>Number.isInteger(n) && n>=0 && n<=max;
        if(body[34]===9){
            const {aps,len,destination,cluster,profile,source,flags,command:cmd,valid}=reply;
            check(revision===header.readBigUInt64BE(1).toString() && reply.digest===digest &&
                uint(aps,255) && uint(len,127) && uint(destination,2) && uint(group,65535) &&
                uint(cluster,65535) && uint(profile,65535) && uint(source,255) &&
                uint(flags,255) && uint(cmd,255) && uint(valid,65535) &&
                (!group || (valid && (aps&15)===12)));
            return {revision,aps,len,destination,group,cluster,profile,source,flags,command:cmd,valid};
        }
        if(body[34]===7 || body[34]===8){
            const {frames,valid,controls,verified,dropped}=reply;
            check(revision===header.readBigUInt64BE(1).toString() && reply.digest===digest &&
                uint(frames,65535) && uint(valid,frames) && uint(controls,65535) && uint(verified,controls) &&
                uint(dropped,frames) && uint(count,valid) && uint(group,0xfff7) && uint(ctrl,255) &&
                uint(ontime,65535) && typeof ambiguous==="boolean" && !(ambiguous && group) &&
                (count>0 || !(group || ctrl || ontime || ambiguous)));
            return {revision,frames,valid,controls,verified,dropped,count,group,ctrl,ontime,ambiguous};
        }
        if(body[34]===3){
            const {entries,relationship,lqi,controllerLqi}=reply;
            check(revision===header.readBigUInt64BE(1).toString() && reply.digest===digest &&
                uint(entries,255) && (relationship===-1 || uint(relationship,5)) &&
                (controllerLqi===-1 || uint(controllerLqi,255)) &&
                (relationship===-1 ? lqi===-1 : uint(lqi,255)) &&
                entries>=Number(relationship!==-1)+Number(controllerLqi!==-1));
            return {revision,entries,relationship,lqi,controllerLqi};
        }
        check(revision===header.readBigUInt64BE(1).toString() && reply.digest===digest &&
            uint(count,0xffffffff) && uint(group,0xfff7) && uint(ctrl,255) && uint(ontime,65535) &&
            typeof direct==="boolean" && typeof ambiguous==="boolean" &&
            (body[34]===2 || body[34]===4 || !direct) && (count>0 || (!group && !direct)) && !(ambiguous && group));
        const result={revision,count,group,direct,ctrl,ontime,ambiguous};
        if(body[34]===4 && reply.sink!==undefined){
            check(typeof reply.sink==="boolean" && count>=Number(direct)+Number(reply.sink));
            result.sink=reply.sink;
        }
        if(command==="motion-sink-plan"){
            check(count===1 && direct && result.sink===false && !group && !ambiguous);
            return {...result,digest};
        }
        if(body[34]>=5){
            const {received,onoff,control}=reply;
            check(uint(received,65535) && uint(onoff,received) && uint(control,65535) && count<=onoff);
            if(reply.hints===undefined && reply.flagged===undefined)return {...result,received,onoff,control};
            const {hints,flagged}=reply;
            check(uint(hints,onoff) && count<=hints && uint(flagged,received));
            return {...result,received,onoff,control,hints,flagged};
        }
        return result;
    }
    if (command==="zigbee-power") {
        check(revision===header.readBigUInt64BE(1).toString() && reply.digest===digest &&
            typeof reply.on==="boolean" && (body[10]===2 || reply.on===(body[10]===1)));
        return {revision,on:reply.on};
    }
    if (command.startsWith("binding-")) {
        check(revision === header.readBigUInt64BE(1).toString());
        if (command === "binding-support") {
            check(reply.bindingVersion===1 && typeof reply.groupBind==="boolean");
            return {revision,bindingVersion:1,groupBind:reply.groupBind};
        }
        check(reply.digest===digest && reply.acknowledged===(command==="binding-apply"));
        return {revision,digest,acknowledged:reply.acknowledged};
    }
    if (["zigbee-source","zigbee-probe","zigbee-inventory"].includes(command)) {
        const {coordinator,pan,ieee,endpoint,profile} = reply;
        const valid = value => typeof value === "string" && /^[0-9a-f]{16}$/.test(value) &&
            !/^(0{16}|f{16})$/.test(value);
        check(revision === header.readBigUInt64BE(1).toString() && valid(coordinator) && valid(pan));
        const network = [coordinator,pan];
        if (command === "zigbee-source") {
            check(valid(ieee) && ieee!==coordinator && Number.isInteger(endpoint) &&
                endpoint>=1 && endpoint<=240 && [1,3,5,7].includes(reply.mask));
            return {revision,network,source:{ieee,endpoint},mask:reply.mask};
        }
        if (command === "zigbee-inventory") {
            const previous = reply.previous;
            check(previous === "" || (valid(previous) && previous !== coordinator));
            return {ok:true,revision,network,previousJoin:previous || null};
        }
        check(valid(ieee) && ieee !== coordinator &&
            Number.isInteger(endpoint) && endpoint >= 1 && endpoint <= 240 &&
            Number.isInteger(profile) && profile >= 1 && profile <= 4);
        const kind = [null,"white","level","outlet","rgb"][profile];
        return {ok:true,revision,endpoint,profile:kind,network,
            lamp:{peer:{type:"zigbee",ieee},endpoint,profile:kind},
            zigbeeNetwork:`Zigbee network: coordinator=${coordinator} pan=${pan}`,
            zigbeeProbes:[`Zigbee probe: coordinator=${coordinator} pan=${pan} ieee=${ieee} endpoint=${endpoint} profile=${kind} verified=1`]};
    }
    if (command.startsWith("zigbee-")) {
        const {started, ready, channel, failure, remaining_ms, result} = reply;
        const outcomes = ["none","empty","one","ambiguous","unresolved"];
        check(revision === header.readBigUInt64BE(1).toString() &&
            typeof started === "boolean" && typeof ready === "boolean" &&
            [channel,failure,remaining_ms,result].every(Number.isSafeInteger) &&
            failure >= 0 && failure <= 255 && remaining_ms >= 0 && remaining_ms <= 60000 &&
            result >= 0 && result < outcomes.length);
        check(ready ? started && failure === 0 && channel >= 11 && channel <= 26 :
            channel === 0 && remaining_ms === 0 && result === 0);
        if (command === "zigbee-resume") check(started);
        if (command === "zigbee-open") check(ready && remaining_ms > 0 && result !== 0);
        if (command === "zigbee-close") check(ready && remaining_ms === 0);
        return {ok:true,revision,started,ready,channel,failure,remaining_ms,result:outcomes[result]};
    }
    if (command === "bridge-identity" || command === "bridge-import") {
        const {identity, eligible} = reply;
        check(revision === header.readBigUInt64BE(1).toString() &&
            ["empty","stored","unavailable"].includes(identity) &&
            typeof eligible === "boolean" && (!eligible || identity === "empty"));
        if (command === "bridge-import") check(identity === "stored");
        return {ok:true,revision,identity,eligible};
    }
    if (command.startsWith("bridge-")) {
        const phases = ["inactive","starting","ready","queued","preparing","open","joining","active","closing","failed"];
        check(revision === header.readBigUInt64BE(1).toString() && Number.isInteger(reply.phase) &&
            reply.phase >= 0 && reply.phase < phases.length);
        const phase = phases[reply.phase];
        if (command === "bridge-open") check(phase === "queued");
        if (command === "bridge-close") check(phase === "closing");
        return {ok:true,revision,phase};
    }
    if (command === "radio") {
        check(Array.isArray(reply.radio) && reply.radio.length<=96 &&
            reply.radio.every(row=>Array.isArray(row) && row.length===4 &&
                typeof row[1]==="string" && /^[a-z0-9_]{1,32}$/.test(row[1]) &&
                [row[0],row[2],row[3]].every(Number.isSafeInteger)));
        return {radio:reply.radio};
    }
    if (command === "timings") {
        const rows=reply.timings;
        check(Array.isArray(rows) && rows.length===8 && rows.every(r=>Array.isArray(r) &&
            r.length===4 && r.every(v=>Number.isSafeInteger(v) && v>=0)));
        const groups=offset=>Object.fromEntries(["dispatch","ack","readback","failed"].map((phase,i)=>{
            const [count,last,mean,peak]=rows[offset+i];
            return [phase,{count,last,mean,peak}];
        }));
        return {matter:groups(0),hub:groups(4)};
    }
    if (command === "stage") return {ok:true,digest};
    if (command !== "config" && command !== "status") return {ok:true};
    check(typeof revision === "string" && /^\d{1,20}$/.test(revision));
    if (command === "config") {
        check(Array.isArray(reply.topology?.lamps) && Array.isArray(reply.topology?.wheels));
        return {ok:true,revision,topology:reply.topology,...(keepSource ? {source} : {})};
    }
    const {running,slot,pending,uptime_ms,free,rssi} = reply;
    check(typeof running === "boolean" && typeof pending === "boolean" &&
        typeof slot === "string" && /^[\w-]{1,16}$/.test(slot) &&
        [lamps,wheels,uptime_ms,free,rssi].every(Number.isSafeInteger));
    return {ok:true,revision,lamps,wheels,running,slot,pending,uptime_ms,free,rssi};
}

// Split only the outer members of an already validated JSON object/array.
// Retaining raw fragments avoids rounding wide integers, normalizing decimals
// or re-encoding strings elsewhere in the saved topology.
function members(source) {
    const parts=[];
    let start, depth=0;
    for (const {0:token,index} of source.matchAll(/"(?:[^"\\]|\\.)*"|[{}\[\],]/gu)) {
        if (token==="{" || token==="[") {
            if (depth++===0) start=index+1;
        } else if (token==="}" || token==="]") {
            if (--depth===0) parts.push(source.slice(start,index));
        } else if (token==="," && depth===1) {
            parts.push(source.slice(start,index));
            start=index+1;
        }
    }
    return parts;
}

function field(parts,name,required=true) {
    let found;
    for (const [index,part] of parts.entries()) {
        const match=/^\s*("(?:[^"\\]|\\.)*")\s*:/u.exec(part);
        check(match);
        if (JSON.parse(match[1])!==name) continue;
        check(!found,"Duplicate configuration field");
        found={index,prefix:match[0],value:part.slice(match[0].length)};
    }
    check(found || !required);
    return found;
}

function homekitCandidate(source,slot,on) {
    const rebuild=(raw,parts)=>raw.replace(/^(\s*[\[{])[\s\S]*([\]}]\s*)$/u,
        (_,open,close)=>open+parts.join(",")+close);
    const raw=field(members(source),"topology").value;
    const topology=members(raw);
    const lamps=field(topology,"lamps");
    const entries=members(lamps.value);
    const lamp=members(entries[slot]);
    const setting=field(lamp,"appleHome",false);
    if (setting && !on) lamp.splice(setting.index,1);
    else if (setting) lamp[setting.index]=setting.prefix+setting.value.replace("false","true");
    else if (on) lamp.push('"appleHome":true');
    entries[slot]=rebuild(entries[slot],lamp);
    topology[lamps.index]=lamps.prefix+rebuild(lamps.value,entries);
    return Buffer.from(rebuild(raw,topology));
}

async function homekitSelection(host,port,psk,args) {
    const [command,rev,id,operation]=args;
    const list=command==="homekit-list";
    check(list ? args.length===1 : args.length===4 && typeof id==="string" && ["on","off"].includes(operation),
        "Expected homekit-list or homekit-plan REV DEVICE on|off");
    const {revision,topology,source}=await exchange(host,port,psk,{...request(["config"]),keepSource:!list});
    const seen=new Set();
    const devices=topology.lamps.map(lamp=>{
        const {id,enabled=true,appleHome=false,peer}=lamp;
        const transport=peer?.type;
        check(typeof id==="string" && /^[a-z][a-z0-9-]{0,39}$/.test(id) && !seen.has(id) &&
            typeof enabled==="boolean" && typeof appleHome==="boolean" &&
            ["zigbee","matter","tradfri"].includes(transport));
        seen.add(id);
        return {id,transport,enabled,eligible:enabled && transport==="zigbee",appleHome};
    });
    if (list) return {revision,devices};
    check(revision===rev,"Configuration revision changed. Run homekit-list again");
    const slot=devices.findIndex(device=>device.id===id);
    check(slot>=0,"Unknown device. Run homekit-list");
    const {eligible,appleHome:from}=devices[slot], to=operation==="on";
    check(!to || eligible,"Expected enabled direct Zigbee output");
    const plan=await exchange(host,port,psk,request(["plan",rev,homekitCandidate(source,slot,to)]));
    check(!plan["diff.colorProfile"] && plan.lamps===devices.length && plan.wheels===topology.wheels.length &&
        (from===to || plan.changed),"Unexpected HomeKit plan summary");
    return {...plan,"diff.appleHome":{id,from,to}};
}

export async function administer(host, keyFile, args, port = 8444, input = process.stdin) {
    check(isIPv4(host), "Use the device IPv4 address");
    if (args[0]==="homekit-list" || args[0]==="homekit-plan") {
        const psk=readLocal(keyFile,32,true);
        try { return await homekitSelection(host,port,psk,args); }
        finally { psk.fill(0); }
    }
    if (args[0]==="zigbee-power" && args.length===4) {
        const [,rev,id,operation]=args;
        const {revision,topology}=await administer(host,keyFile,["config"],port);
        check(revision===rev && typeof id==="string" && ["read","off","on"].includes(operation));
        const slot=topology.lamps.findIndex(l=>l.id===id);
        const lamp=topology.lamps[slot];
        check(lamp?.enabled===true && lamp.peer?.type==="zigbee","Expected enabled direct Zigbee output");
        args=["zigbee-power",rev,{slot,ieee:lamp.peer.ieee,endpoint:lamp.endpoint,operation}];
    }
    const message = request(args);
    const psk = readLocal(keyFile,32,true);
    try {
        if (message.command==="homekit-setup") {
            const state=await exchange(host,port,psk,request(["homekit-status",args[1]]));
            check(state.phase==="empty","HomeKit setup unavailable. Check homekit-status");
            const {provision}=await import("./homekit/provision.mjs");
            message.body=await provision();
            try {
                message.header.writeUInt32BE(message.body.length,9);
                createHash("sha256").update(message.body).digest().copy(message.header,13);
                return await exchange(host,port,psk,message);
            } finally { message.body.fill(0); }
        }
        if (message.command !== "bridge-import") return await exchange(host,port,psk,message);
        check(!input.isTTY && (input !== process.stdin || fstatSync(0).isFIFO()),
            "Use a binary pipe from a trusted provisioning tool");
        const state = await exchange(host,port,psk,request(["bridge-identity", args[1]]));
        check(state.eligible, "Bridge identity import is unavailable. Check bridge-identity and the clock lease");
        const storage = Buffer.alloc(3072);
        try {
            let n = 0;
            for await (const chunk of input) {
                check(Buffer.isBuffer(chunk), "Expected binary input");
                try {
                    check(n + chunk.length <= storage.length, "Oversized factory record");
                    n += chunk.copy(storage,n);
                } finally { chunk.fill(0); }
            }
            check(n > 6 && storage.toString("latin1",0,4) === "LHAI" && storage.readUInt16LE(4) === 1,
                "Invalid factory record");
            message.body = storage.subarray(0,n);
            message.header.writeUInt32BE(n,9);
            createHash("sha256").update(message.body).digest().copy(message.header,13);
            return await exchange(host,port,psk,message);
        } finally {
            storage.fill(0);
            message.header.fill(0);
        }
    } finally { psk.fill(0); }
}

async function exchange(host, port, psk, message) {
    let socket, deadline;
    try {
        return await new Promise((resolve,reject) => {
            // PSK-only suite has no X.509 server certificate. The TLS Finished
            // messages authenticate possession of the key on both sides.
            socket = connect({host,port,minVersion:"TLSv1.2",maxVersion:"TLSv1.2",
                ciphers:cipher,rejectUnauthorized:false,
                pskCallback:() => ({identity:"lighthome-admin-v1",psk})});
            const lost = () => reject(new AdminError(message.command === "bridge-import"
                ? "No verified reply. Check bridge-identity before retrying"
                : "No verified reply. Check status and config before retrying"));
            deadline = setTimeout(lost, ["motion-sink-plan","motion-sink-apply","zigbee-motion","stage","bridge-import","zigbee-probe","zigbee-source","binding-plan","binding-apply"].includes(message.command) ? 180000 : 20000);
            socket.once("error",lost).once("close",lost);
            socket.once("secureConnect",() => {
                if (socket.getProtocol() !== "TLSv1.2" || socket.getCipher().name !== cipher ||
                    !socket.setMaxSendFragment(4096)) return lost();
                socket.write(message.header);
                if (message.body) socket.write(message.body);
            });
            let data = Buffer.alloc(0);
            socket.on("data",chunk => {
                if (data.length + chunk.length > 9216) return lost();
                data = Buffer.concat([data,chunk]);
                const end = data.indexOf(10);
                if (end < 0) return;
                if (end !== data.length - 1) return lost();
                try { resolve(response(data.subarray(0,end),message)); }
                catch (error) { reject(error); }
            });
        });
    } finally {
        clearTimeout(deadline);
        socket?.destroy();
    }
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    const [host,keyFile,...args] = process.argv.slice(2);
    try {
        const result = await administer(host,keyFile,args);
        // Migration tools can consume evidence in memory. Keep device and
        // network identifiers out of ordinary terminal output.
        if (args[0] === "zigbee-source") {
            console.log(JSON.stringify({revision:result.revision,endpoint:result.source.endpoint,mask:result.mask}));
        } else if (args[0] === "zigbee-inventory") {
            console.log(JSON.stringify({ok:true,revision:result.revision,hasPrevious:result.previousJoin!==null}));
        } else if (args[0] === "zigbee-probe") {
            const {ok,revision,endpoint,profile} = result;
            console.log(JSON.stringify({ok,revision,endpoint,profile}));
        } else console.log(JSON.stringify(result));
    }
    catch (error) {
        console.error(error instanceof AdminError ? error.message : "Admin request failed. Check local files and device status");
        process.exitCode = 1;
    }
}
