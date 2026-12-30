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
