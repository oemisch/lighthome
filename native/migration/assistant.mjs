#!/usr/bin/env node
// Trusted local maintenance host. No automatic apply or restart.
import { constants, mkdirSync, openSync, fstatSync, closeSync, fsyncSync, readFileSync, writeFileSync, renameSync, unlinkSync, rmdirSync, lstatSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { join,resolve } from 'node:path';
import { spawnSync } from 'node:child_process';
import { createInterface } from 'node:readline/promises';
import { approve,allowOutput,checkInventory,mappings,prepareControl,bind,verified } from './bindings.mjs';
import { interview } from './interview.mjs';
import { reviewTemplate } from './readiness.mjs';
import { diagnose,observeMotion } from './diagnose.mjs';
import { wireless } from './wifi.mjs';
import { administer } from '../esp32/admin.mjs';
import { check,MigrationError,snapshotGateway } from './inventory.mjs';
import { initialize,advance,deviceForPair,recordPair,candidate,outstanding } from './session.mjs';
const root=fileURLToPath(new URL('../../.local/',import.meta.url));
const usb=fileURLToPath(new URL('./esp-usb.py',import.meta.url));
const usage=`Usage (from repository root):
  node native/migration/assistant.mjs diagnose ESP_IP ADMIN_KEYFILE
  node native/migration/assistant.mjs observe-motion ESP_IP ADMIN_KEYFILE PRIVATE_SELECTION_JSON
  node native/migration/assistant.mjs begin SESSION ESP_IP ADMIN_KEYFILE TRADFRI_CREDENTIALS_FILE
  node native/migration/assistant.mjs review SESSION
  node native/migration/assistant.mjs approve SESSION ESP_IP ADMIN_KEYFILE TRADFRI_CREDENTIALS_FILE
  node native/migration/assistant.mjs control SESSION GATEWAY_ID ESP_IP ADMIN_KEYFILE --physical-acceptance
  node native/migration/assistant.mjs bind SESSION ESP_IP ADMIN_KEYFILE
  node native/migration/assistant.mjs verify SESSION ESP_IP ADMIN_KEYFILE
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
    const data=JSON.stringify(obj,null,2)+'\n';
    check(Buffer.byteLength(data)<=512*1024,'Private session capacity exceeded; stop before continuing');
    const temp=`${file}.${process.pid}.tmp`;
    const fd=openSync(temp,constants.O_WRONLY|constants.O_CREAT|constants.O_EXCL|constants.O_NOFOLLOW,0o600);
    try {writeFileSync(fd,data);fsyncSync(fd);} finally {closeSync(fd);}
    try {renameSync(temp,file);} catch(error){unlinkSync(temp);throw error;}
    const dirfd=openSync(join(file,'..'),constants.O_RDONLY|constants.O_DIRECTORY);
    try {fsyncSync(dirfd);} finally {closeSync(dirfd);}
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
    if(!session.authorized) console.log('BLOCKED until a complete physical census and spare tests are reviewed with approve.');
    const controls=session.authorized?.review.controls ?? reviewTemplate(session).controls;
    for(const c of controls) {
        const state=session.bindings?.some(b=>b.id===c.id)?'physically verified':
            session.control?.id===c.id ? (session.control.uncertain?'UNCERTAIN WRITE; stop':session.control.source?'check bind / verify':'recover'):'outstanding';
        console.log(`Control ${c.id} ${c.name} (${c.model}, ${c.firmware || 'unknown firmware'}) -> ${c.targets.join(', ') || 'unreviewed'}: ${state}`);
    }
    if(session.pending!==null && !session.control?.source) console.log(`Unresolved admission for gateway ID ${session.pending}. Recover before continuing.`);
    for (const d of session.applied ?? []) console.log(`${d.id} applied at revision ${d.revision} -> ${d.role} (do not reset)`);
    for (const d of session.devices) {
        if(controls.some(c=>c.id===d.id))continue;
        const state=done.has(d.id)?'paired':session.pending===d.id?'pending':d.profile?'waiting':'unsupported';
        console.log(`${d.id} ${state.padEnd(11)} ${d.name || '(unnamed)'} (${d.model || d.type}) -> ${d.role ?? 'manual migration'}${d.reachable?'':' [offline at snapshot]'}`);
    }
    for(const g of session.groups) console.log(`Group ${g.name || '(unnamed)'}: ${g.members.map(id=>session.devices.find(d=>d.id===id)?.name || session.applied?.find(d=>d.id===id)?.name || id).join(', ')}`);
    console.log('Gateway groups are archived for review; existing LightHome routing stays intact. Hub retirement is not authorized by this report.');
}
async function main([command,name,...args]) {
    if(command==='observe-motion') {
        check(name && args.length===2,usage);
        await observeMotion(request=>administer(name,args[0],request),readPrivate(args[1]),
            sample=>console.log(JSON.stringify(sample)));
        return;
    }
    if(command==='diagnose') {
        check(name && args.length===1,usage);
        const result=await diagnose(request=>administer(name,args[0],request));
        console.log(JSON.stringify(result,null,2));
        return;
    }
    check(['begin','review','approve','control','bind','verify','advance','status','pair','recover','candidate','plan'].includes(command) && /^[a-z0-9][a-z0-9-]{0,39}$/.test(name ?? ''),usage);
    privateDir(root,true);
    const base=join(root,'tradfri-migration');privateDir(base,true);
    const dir=join(base,name);
    privateDir(dir,command==='begin');
    const review=join(dir,'review.json');
    const file=join(dir,'session.json'),out=join(dir,'candidate.json'),lock=join(dir,'.lock');
    mkdirSync(lock,{mode:0o700});
    try {
        if(['begin','approve','advance'].includes(command)) {
            check(args.length===3,usage);
            // Refuse to overwrite an existing migration, even if it is incomplete.
            if(command==='begin') try{lstatSync(file);throw new MigrationError('Session exists');}catch(e){if(e.code!=='ENOENT')throw e;}
            const [host,key,credentials]=args;
            const config=await administer(host,key,['config']);
            const inventory=await snapshotGateway(credentials);
            const current=await administer(host,key,['config']);
            check(JSON.stringify(current)===JSON.stringify(config),'ESP changed while reading gateway inventory');
            let session;
            if(command==='approve') {
                const previous=readPrivate(file);
                check(previous.version===1 && previous.revision===config.revision &&
                    JSON.stringify(config.topology)===JSON.stringify(previous.baseline),'ESP changed since inventory');
                session=approve(previous,readPrivate(review),inventory);
                const wifi=wireless(host,key);
                await wifi.support(session);
                session.network=(await wifi.inspect(session)).network;
                session.authorized.gatewayPath=resolve(credentials);
                check(await confirm('Confirm all physical controls were inventoried, all assignments and spare tests passed, including coordinator outage and restart. Type YES to lock review: '),'Review cancelled');
            } else if(command==='advance') {
                const previous=readPrivate(file);
                check(previous.version===1,'Unknown session version');
                mappings(previous);
                checkInventory(previous,inventory);
                session=advance(previous,config,inventory);
                check(await confirm('Confirm separate apply, restart, masks and output tests passed. Pending control bindings still require verification. Type YES to advance this ledger: '),'Progress unchanged');
            } else {
                session=initialize(config,inventory);
                save(review,reviewTemplate(session));
                console.log(`Run review ${name} or edit ${review} privately before approve. No admission authorized.`);
            }
            save(file,session);show(session);return;
        }
        let session=readPrivate(file);
        check(session.version===1,'Unknown session version');
        if(command==='status'){check(args.length===0,usage);show(session);return;}
        if(command==='review') {
            check(!args.length && process.stdin.isTTY,'Interactive review required');
            show(session);
            const rl=createInterface({input:process.stdin,output:process.stderr});
            try {
                await interview(session,q=>rl.question(q),draft=>save(review,draft),console.log);
                console.log('Private review saved. Check it before approve. Admission is still blocked.');
            } finally {rl.close();}
            return;
        }
        if(command!=='recover')mappings(session);
        if(command==='bind' || command==='verify') {
            check(args.length===2 && session.control?.source && !session.control.uncertain,
                'Require an identified control with no uncertain writes');
            const wifi=wireless(...args);
            if(command==='bind') {
                check(await confirm('Confirm the control is awake, last admission is unchanged, and any fixed group was observed on this network and is conflict-free. Type YES to plan: '),'Binding cancelled');
                await bind(session,wifi,next=>save(file,next),confirm);
                console.log('Commands acknowledged. Restore routing separately, test all assigned and unaffected devices, then run verify.');
            } else {
                const next=verified(session);
                await wifi.running(session);
                check(await confirm('Confirm every target, unrelated lamps, timing, physical controls, controller outage, restart, restored masks and automations were tested. Type YES: '),'Physical acceptance outstanding');
                save(file,next);show(next);
            }
            return;
        }
        if(['pair','control','recover'].includes(command)) {
            const recover=command==='recover';
            const id=recover ? session.pending : Number(args.shift());
            check(args.length===3 && args[2]==='--physical-acceptance' && id!==null,usage);
            const [host,key]=args;
            const usbMode=key==='--console-idle';
            const wifi=wireless(host,key);
            if(command==='control')session=prepareControl(session,id);
            if(command==='pair')allowOutput(session,id);
            check(!session.control || (!usbMode && !session.control.source && command!=='pair'),
                'Control requires Wi-Fi, or already identified; inspect status');
            check(!usbMode || recover || !session.authorized.review.controls.length,
                'Use Wi-Fi to check binding support with steering devices');
            const device=session.control ? session.devices.find(d=>d.id===id) :
                deviceForPair({...session,pending:recover ? null : session.pending},id);
            const label=`${device.name || device.role} (${device.model || device.type}, ID ${id})`;
            let next;
            if(recover) {
                check(usbMode===!session.boot,'Recover via the original admission transport');
                check(await confirm(`Confirm the same boot, no intervening window and only ${label} was reset. Type YES to inspect without opening: `),'Recovery cancelled');
                next=usbMode ? recordPair(session,board('recover',host,file)) : await wifi.recover(session);
            } else {
                const state=usbMode ? board('check',host,file) : await wifi.prepare(session,id);
                check(await confirm(`Pair only ${label}. Confirm spare tests passed, routing is stopped and you have exclusive access and a recovery plan. Type YES to open admission: `),'Cancelled before opening admission');
                checkInventory(session,await snapshotGateway(session.authorized.gatewayPath));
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
            if(next.control) {
                check(await confirm(`Control endpoint ${next.control.source.endpoint}, output mask ${next.control.mask}. Confirm physical identity of ${label}. Type YES to record before binding: `),'Source not confirmed; recover before continuing');
                save(file,next);show(next);return;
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
    if(process.argv[2]==='observe-motion') console.error('Read-only observation stopped. Check the selection, receiver window and controller before requesting movement.');
    else console.error('Migration assistant stopped. Pairings or binding writes may already have changed. Inspect the private session before retrying.');
    console.error(error instanceof MigrationError ? error.message : 'Check private paths, controller and admission status before retrying. Do not reset another device.');
    process.exitCode=1;
}
