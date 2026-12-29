import { check } from './inventory.mjs';
import { reviewTemplate, validateReview } from './readiness.mjs';

// This interview is offline. Never infer a binding from an IKEA room or
// identify a battery-powered device from reachability alone.
export async function interview(session,ask,save,show) {
    check(!session.authorized && !session.pending && !session.paired.length && !session.applied?.length,
        'Review must precede the first admission');
    const review=reviewTemplate(session);
    const yes=async question=>(await ask(question+' Type YES: ')).trim()==='YES';
    show('Compare every room with the physical switches, remotes, dimmers and motion sensors, including sleeping or standalone controls.');
    review.censusComplete=await yes('Are ALL controls present in this inventory?');
    check(review.censusComplete,'Resolve missing and off-hub controls first');
    for(const c of review.controls) {
        show(`Control ${c.id} · ${c.name} · ${c.model} · ${c.firmware || 'unknown firmware'}`);
        check(c.kind && c.model,'Unsupported or unidentified control; migration blocked');
        if(!c.firmware)c.firmware=(await ask('Verified firmware version: ')).trim();
        c.firmwareConfirmed=await yes('Does this match the physical model and firmware?');
        const rooms=session.groups.filter(g=>g.members.includes(c.id));
        for(const room of rooms)show(`Room only: ${room.name} (${room.members.join(', ')})`);
        c.targets=(await ask('List every controlled gateway output ID, separated by commas: ')).split(',').map(s=>Number(s.trim()));
        for(const id of c.targets){
            const d=session.devices.find(d=>d.id===id);
            check(d?.role && d.profile,'Unrecognized output');
            show(`  ${id} · ${d.name} → ${d.role}`);
        }
        c.mappingConfirmed=await yes('Do these exactly match the original assignments?');
        c.mode=(await ask('Tested mode (direct or fixed): ')).trim();
        check(['direct','fixed'].includes(c.mode),'Unsupported mode; do not guess a group');
        if(c.kind==='switch')c.mask=Number(await ask('Controls (1 power, 3 power + level, 5 power + color, 7 all): '));
        if(c.mode==='fixed') {
            c.group=Number(await ask('Verified sender group in decimal (never an IKEA room ID): '));
            c.groupConfirmed=await yes('Have you verified the fixed group and excluded conflicting senders and receivers?');
        } else if(c.targets.length>1) {
            c.directCapacity=Number(await ask('Measured available binding table entries: '));
        }
        c.spareTested=await yes('Did matching spare hardware pass every requested action, including sleep, timing, power loss and recovery?');
    }
    validateReview(session,review);
    save(review);
    return review;
}
