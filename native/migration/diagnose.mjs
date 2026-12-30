// Decode transport observations only. Never infer a binding from a successful read.
import { setTimeout as delay } from 'node:timers/promises';
import { check } from './inventory.mjs';

const reasons=['none','address','timeout','stale','status','attribute','age','mismatch','dispatch'];
const phases=['idle','power','level','color'];

export async function diagnose(send, wait=delay) {
    const start=await send(['status']);
    check(start.running && !start.pending,'Require running controller with confirmed firmware');
    const {revision,topology}=await send(['config']);
    check(start.revision===revision,'ESP revision changed');
    const outputs=new Map();
    topology.lamps.forEach((lamp,slot)=>{
        if(lamp.enabled && lamp.peer?.type==='zigbee') outputs.set(slot,{slot,windows:[]});
    });
    check(outputs.size,'No enabled direct Zigbee outputs');
    // Exclude the first interval because it may span a previous configuration.
    await wait(35000);
    const {radio}=await send(['radio']);
    const end=await send(['status']);
    check(end.running && !end.pending && end.slot===start.slot && end.revision===revision &&
        end.uptime_ms>=start.uptime_ms+34000,'Controller changed or restarted during observation');
    for(const [ms,event,slot,packed] of radio) {
        if(event!=='zb_cycles' || !outputs.has(slot) || ms<=start.uptime_ms || ms>end.uptime_ms)continue;
        check(Number.isInteger(packed) && packed>=0 && packed<0x04000000,'Invalid cycle summary');
        const completed=packed&255, failed=(packed>>>8)&255;
        const reason=reasons[(packed>>>16)&255], phase=phases[packed>>>24];
        check(reason && (completed||failed) && (failed ? reason!=='none' : reason==='none' && phase==='idle'),
            'Inconsistent cycle summary');
        outputs.get(slot).windows.push({ms,completed,failed,lastError:reason,phase});
    }
    for(const output of outputs.values()) {
        output.windows.shift();
        output.fresh=Boolean(end.lamps & (1<<output.slot));
        output.evidence=output.windows.length?'observed':'insufficient';
    }
    return {revision,outputs:[...outputs.values()]};
}

// Observe an already armed receiver. Never reset a window, write power,
// infer a binding or claim that a particular packet caused a power change.
export async function observeMotion(send, {revision,network,source,target}, emit, wait=delay) {
    const start=await send(['status']);
    check(start.running && !start.pending && start.revision===revision,'Require confirmed running revision');
    const config=await send(['config']);
    check(config.revision===revision,'ESP revision changed');
    const slot=config.topology.lamps.findIndex(l=>l.enabled===true && l.peer?.type==='zigbee' &&
        l.peer.ieee===target.ieee && l.endpoint===target.endpoint);
    check(slot>=0,'Check the selected direct lamp before testing');
    const motion=mode=>send(['zigbee-motion',revision,{network,source,target,mode}]);
    const keys=['verified','frames','valid','count','dropped'];
    let last=await motion('air-read');
    let uptime=start.uptime_ms;
    for(let i=0;i<60;i++) {
        await wait(5000);
        const {on}=await send(['zigbee-power',revision,{slot,ieee:target.ieee,endpoint:target.endpoint,operation:'read'}]);
        const now=await motion('air-read');
        const delta=Object.fromEntries(keys.map(k=>[k,now[k]-last[k]]));
        const header=delta.valid>0 ? await motion('air-header') : null;
        const status=await send(['status']);
        check(status.running && !status.pending && status.revision===revision &&
            status.slot===start.slot && status.uptime_ms>uptime,'Controller changed during observation');
        check(keys.every(k=>delta[k]>=0 && now[k]<65535) && !delta.dropped &&
            !now.ambiguous,'Window reset, saturated, dropped frames or mixed destinations. Inspect before repeating');
        const sample={uptimeMs:status.uptime_ms,on,delta};
        // The header can be sticky or race a second frame. Report it separately.
        if(header) {
            const {aps,destination,group,cluster,profile,source:endpoint,flags,command,valid}=header;
            sample.lastHeader={aps,destination,cluster,profile,endpoint,flags,command,
                group:(aps&15)===12 ? group : null,sameCount:valid===now.valid};
        }
        if(delta.count) sample.lastTimed={ctrl:now.ctrl,ontime:now.ontime};
        if(!i) {
            sample.baseline=delta.verified>0 && !on && !delta.frames ? 'ready' : 'inconclusive';
            emit(sample);
            if(sample.baseline!=='ready')return;
        } else emit(sample);
        last=now;
        uptime=status.uptime_ms;
        if(uptime-start.uptime_ms>=300000)break;
    }
}
