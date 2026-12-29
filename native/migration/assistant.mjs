#!/usr/bin/env node
// Trusted local maintenance host. No automatic apply or restart.
import { constants, mkdirSync, openSync, fstatSync, closeSync, fsyncSync, readFileSync, writeFileSync, renameSync, unlinkSync, rmdirSync, lstatSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { join } from 'node:path';
import { spawnSync } from 'node:child_process';
import { createInterface } from 'node:readline/promises';
import { wireless } from './wifi.mjs';
import { administer } from '../esp32/admin.mjs';
import { check,MigrationError,snapshotGateway } from './inventory.mjs';
import { initialize,advance,deviceForPair,recordPair,candidate,outstanding } from './session.mjs';
const root=fileURLToPath(new URL('../../.local/',import.meta.url));
const usb=fileURLToPath(new URL('./esp-usb.py',import.meta.url));
const usage=`Usage (from repository root):
  node native/migration/assistant.mjs begin SESSION ESP_IP ADMIN_KEYFILE TRADFRI_CREDENTIALS_FILE
  node native/migration/assistant.mjs advance SESSION ESP_IP ADMIN_KEYFILE TRADFRI_CREDENTIALS_FILE
  node native/migration/assistant.mjs status SESSION
  node native/migration/assistant.mjs pair SESSION GATEWAY_ID ESP_IP ADMIN_KEYFILE --physical-acceptance
  node native/migration/assistant.mjs recover SESSION ESP_IP ADMIN_KEYFILE --physical-acceptance
  node native/migration/assistant.mjs candidate SESSION
  node native/migration/assistant.mjs plan SESSION ESP_IP ADMIN_KEYFILE
See native/migration/README.md. No live apply, reboot or hub reset.`;
function privateDir(path,create=false) {
    if(create) { try {mkdirSync(path,{mode:0o700});} catch(e){if(e.code!=='EEXIST')throw e;} }
    const s=lstatSync(path);
    check(s.isDirectory() && s.uid===process.getuid() && !(s.mode&0o077),'Use a private local directory');
}
function readPrivate(file) {
    const fd=openSync(file,constants.O_RDONLY|constants.O_NOFOLLOW|constants.O_NONBLOCK);
    try {
        const s=fstatSync(fd);
        check(s.isFile() && s.uid===process.getuid() && !(s.mode&0o077) && s.nlink===1 && s.size<=512*1024,'Invalid private session file');
        return JSON.parse(readFileSync(fd,'utf8'));
    } finally {closeSync(fd);}
}
function save(file,obj) {
    // Same-directory atomic replace. No shared temporary name; never follow a
    // symlink, never place household data outside the ignored session root.
    const temp=`${file}.${process.pid}.tmp`;
    const fd=openSync(temp,constants.O_WRONLY|constants.O_CREAT|constants.O_EXCL|constants.O_NOFOLLOW,0o600);
    try {writeFileSync(fd,JSON.stringify(obj,null,2)+'\n');fsyncSync(fd);} finally {closeSync(fd);}
    try {renameSync(temp,file);} catch(error){unlinkSync(temp);throw error;}
}
async function confirm(prompt) {
    check(process.stdin.isTTY,'Interactive terminal required');
    const rl=createInterface({input:process.stdin,output:process.stderr});
    try {return (await rl.question(prompt)).trim()==='YES';} finally {rl.close();}
}
function board(mode,port,sessionFile,candidateFile) {
    const args=[usb,mode,port,sessionFile,'--console-idle',...(candidateFile?['--candidate',candidateFile]:[])];
    const result=spawnSync(process.env.LIGHTHOME_PYTHON || 'python3',args,{stdio:['ignore','pipe','inherit'],maxBuffer:65536,encoding:'utf8'});
    check(result.status===0 && !result.error,'Board operation unresolved; session retained');
    return JSON.parse(result.stdout);
}
function show(session) {
    const done=new Set(session.paired.map(p=>p.id));
    console.log(`Revision ${session.revision}; ${done.size}/${session.devices.length} devices enrolled; ${session.baseline.lamps.length}/16 initial output slots.`);
    if(session.pending!==null) console.log(`Unresolved admission for gateway ID ${session.pending}. Recover before continuing.`);
    for (const d of session.applied ?? []) console.log(`${d.id} applied at revision ${d.revision} -> ${d.role} (do not reset)`);
    for (const d of session.devices) {
        const state=done.has(d.id)?'paired':session.pending===d.id?'pending':d.profile?'waiting':'unsupported';
        console.log(`${d.id} ${state.padEnd(11)} ${d.name || '(unnamed)'} (${d.model || d.type}) -> ${d.role ?? 'manual migration'}${d.reachable?'':' [offline at snapshot]'}`);
    }
    for(const g of session.groups) console.log(`Group ${g.name || '(unnamed)'}: ${g.members.map(id=>session.devices.find(d=>d.id===id)?.name || session.applied?.find(d=>d.id===id)?.name || id).join(', ')}`);
    console.log('Gateway groups are archived for review; existing LightHome routing stays intact. Hub retirement is not authorized by this report.');
}
async function main([command,name,...args]) {
    check(['begin','advance','status','pair','recover','candidate','plan'].includes(command) && /^[a-z0-9][a-z0-9-]{0,39}$/.test(name ?? ''),usage);
    privateDir(root,true);
    const base=join(root,'tradfri-migration');privateDir(base,true);
    const dir=join(base,name);
    privateDir(dir,command==='begin');
    const file=join(dir,'session.json'),out=join(dir,'candidate.json'),lock=join(dir,'.lock');
    mkdirSync(lock,{mode:0o700});
    try {
        if(command==='begin' || command==='advance') {
            check(args.length===3,usage);
            // Refuse to overwrite an existing migration, even if it is incomplete.
            if(command==='begin') try{lstatSync(file);throw new MigrationError('Session exists');}catch(e){if(e.code!=='ENOENT')throw e;}
            const [host,key,credentials]=args;
            const config=await administer(host,key,['config']);
            const inventory=await snapshotGateway(credentials);
            const current=await administer(host,key,['config']);
            check(JSON.stringify(current)===JSON.stringify(config),'ESP changed while reading gateway inventory');
            let session;
            if(command==='advance') {
                const previous=readPrivate(file);
                check(previous.version===1,'Unknown session version');
                session=advance(previous,config,inventory);
                check(await confirm('Confirm separate apply, restart, masks, physical controls and automation tests passed. Type YES to advance this ledger: '),'Progress unchanged');
            } else session=initialize(config,inventory);
            save(file,session);show(session);return;
        }
        let session=readPrivate(file);
        check(session.version===1,'Unknown session version');
        if(command==='status'){check(args.length===0,usage);show(session);return;}
        if(command==='pair' || command==='recover') {
            const recover=command==='recover';
            const id=recover ? session.pending : Number(args.shift());
            check(args.length===3 && args[2]==='--physical-acceptance' && id!==null,usage);
            const [host,key]=args;
            const usbMode=key==='--console-idle';
            const wifi=wireless(host,key);
            const device=deviceForPair({...session,pending:recover ? null : session.pending},id);
            const label=`${device.name || device.role} (${device.model || device.type}, ID ${id})`;
            let next;
            if(recover) {
                check(usbMode===!session.boot,'Recover via the original admission transport');
                check(await confirm(`Confirm the same boot, no intervening window and only ${label} was reset. Type YES to inspect without opening: `),'Recovery cancelled');
                next=usbMode ? recordPair(session,board('recover',host,file)) : await wifi.recover(session);
            } else {
                const state=usbMode ? board('check',host,file) : await wifi.prepare(session,id);
                check(await confirm(`Pair only ${label}. Confirm spare tests passed, routing is stopped and you have exclusive access and a recovery plan. Type YES to open admission: `),'Cancelled before opening admission');
                if(usbMode) {
                    session={...session,network:state.network,previousJoin:state.previousJoin,pending:id};
                    save(file,session);
                    next=recordPair(session,board('pair',host,file));
                } else {
                    next=await wifi.enroll(state,pending=>save(file,pending),()=>{
                        console.error(`Admission open for up to 60 seconds. Reset only ${label} now following its model instructions.`);
                    });
                }
            }
            const {endpoint,profile}=next.paired.at(-1).lamp;
            check(await confirm(`Verified endpoint ${endpoint}, profile ${profile}. Confirm physical identity of ${label}. Type YES to record: `),'Mapping not confirmed; admission remains pending');
            save(file,next);show(next);return;
        }
        check(command==='candidate' ? args.length===0 : args.length===2,usage);
        const topology=candidate(session);
        save(out,topology);
        console.log(`Private candidate saved to ${out}`);
        console.log(`${outstanding(session).length} gateway devices not enrolled. ${topology.lamps.filter(l=>l.peer.type==='tradfri').length} roles still require the hub.`);
        if(command==='plan') {
            check(await confirm('Review the private candidate, verify physical mapping and ensure no other maintainer has a pending plan. Type YES to stage only: '),'Plan cancelled');
            const result=args[1]==='--console-idle' ? board('plan',args[0],file,out)
                : await wireless(...args).stage(session,out);
            console.log(JSON.stringify(result,null,2));
            console.log('Verify the effective color curve separately and review the plan digest. Apply against this revision separately; restart is a separate operation.');
        }
    } finally {rmdirSync(lock);}
}
try {await main(process.argv.slice(2));} catch(error) {
    // SDK, filesystem and parse errors can contain private payloads. Only emit
    // our own fixed messages, not external errors.
    console.error('Migration assistant stopped. No topology was applied. Inspect the private session before retrying.');
    console.error(error instanceof MigrationError ? error.message : 'Check private paths, controller and admission status before retrying. Do not reset another device.');
    process.exitCode=1;
}
