// The private review records human evidence. Zigbee device rules and the
// authoritative check against live output endpoints stay on the ESP.
import { isDeepStrictEqual as same } from 'node:util';
import { check } from './inventory.mjs';
import { validateReview } from './readiness.mjs';

export function approve(session,review,inventory) {
    check(!session.authorized && !session.pending && !session.paired.length && !session.applied?.length,
        'Start a fresh inventory before any migration');
    const {revision,baseline,devices,groups}=session;
    const original={revision,baseline,devices,groups};
    validateReview(original,review);
    check(same(groups,inventory.groups),'Gateway groups changed; inventory again');
    const approved={...session,authorized:{original,review},bindings:[]};
    checkInventory(approved,inventory);
    return approved;
}

export function checkInventory(session,inventory) {
    const {original}=session.authorized;
    const moved=new Set([...(session.applied??[]),...session.paired,...session.bindings].map(d=>d.id));
    const remaining=devices=>devices.filter(d=>!moved.has(d.id))
        .map(({id,type,name,model,firmware,profile})=>({id,type,name,model,firmware,profile}));
    const activeGroups=groups=>groups.map(({id,members})=>({id,members:members.filter(i=>!moved.has(i))}))
        .filter(g=>g.members.length>0);
    check(same(activeGroups(original.groups),activeGroups(inventory.groups)),
        'Gateway memberships changed; review outstanding controls before continuing');
    check(same(remaining(original.devices),remaining(inventory.devices)),
        'Gateway inventory changed; stop and reconcile before continuing');
}

export function mappings(session) {
    check(session.authorized,'Migration blocked. Complete the private steering review and run approve first');
    const {original,review}=session.authorized;
    const controls=validateReview(original,review);
    checkInventory(session,session);
    check(!controls.some(c=>c.mode==='group'),
        'This SDK cannot assign a new Zigbee group binding; review alternative hardware or a tested fixed group');
    return controls;
}

export function targetRoles(session,mapping) {
    return mapping.targets.map(id=>{
        const moved=session.applied?.find(d=>d.id===id);
        const role=session.baseline.lamps.find(l=>l.id===moved?.role);
        check(role?.peer.type==='zigbee' && role.enabled!==false,
            'Apply and advance every reviewed target before admitting its control');
        return role;
    });
}

export function prepareControl(session,id) {
    const mapping=mappings(session).find(c=>c.id===id);
    check(mapping && session.pending===null && !session.paired.length && !session.control &&
        !session.bindings.some(b=>b.id===id),'Control unavailable or previous batch incomplete');
    targetRoles(session,mapping);
    return {...session,control:{id,completed:[]}};
}

export function recordSource(session,probe) {
    const {id}=session.control;
    const mapping=mappings(session).find(c=>c.id===id);
    const {source,network,mask}=probe;
    check(session.pending===id && same(network,session.network) && mapping &&
        (mask & mapping.mask)===mapping.mask && source.ieee!==session.previousJoin &&
        !session.bindings.some(b=>b.source.ieee===source.ieee) &&
        !session.baseline.lamps.some(l=>l.peer.ieee?.toLowerCase()===source.ieee),
        'Control capability or identity mismatch');
    return {...session,control:{...session.control,source,mask}};
}

export function stepsFor(session) {
    const control=session.control;
    check(control?.source && session.pending===control.id && !control.uncertain,
        'No confirmed source or unresolved write. Inspect before continuing');
    const mapping=mappings(session).find(m=>m.id===control.id);
    check(mapping,'Missing original mapping');
    const {kind,group,mask}=mapping;
    const clusters=group?[4]:[6,...(mask&2?[8]:[]),...(mask&4?[768]:[])];
    return targetRoles(session,mapping).flatMap(role=>clusters.map(cluster=>({
        network:session.network,source:control.source,target:{ieee:role.peer.ieee,endpoint:role.endpoint},
        kind,group,mask,cluster,
    })));
}

// One acknowledgement per operation, persisted before proceeding to another.
// A disconnect during apply leaves uncertainty even if a device accepted it.
export async function bind(session,wifi,persist,confirm) {
    const steps=stepsFor(session);
    check(steps.length>session.control.completed.length,'All commands acknowledged; verify physically');
    for(const step of steps.slice(session.control.completed.length)) {
        const plan=await wifi.binding(session,'binding-plan',step);
        const index=session.control.completed.length+1;
        const role=session.baseline.lamps.find(l=>l.peer.ieee===step.target.ieee && l.endpoint===step.target.endpoint);
        check(await confirm(`Step ${index}/${steps.length}, ${role.id}, cluster ${step.cluster}, group ${step.group || 'direct'}, digest ${plan.digest}. Confirm target, wake the control and type YES: `),'Binding paused before write');
        const control={...session.control,uncertain:plan.digest};
        persist({...session,control});
        const result=await wifi.binding(session,'binding-apply',step);
        check(result.acknowledged===true && result.digest===plan.digest,'Binding write uncertain');
        session={...session,control:{...session.control,completed:[...control.completed,result.digest]}};
        persist(session);
    }
    return session;
}

export function verified(session) {
    const steps=stepsFor(session);
    const {control}=session;
    check(steps.length===control.completed.length,'Complete every binding before physical verification');
    const next={...session,pending:null,bindings:[...session.bindings,{...control,revision:session.revision}]};
    delete next.boot;
    delete next.control;
    return next;
}

export function allowOutput(session,id) {
    const controls=mappings(session);
    const reserved=new Set(controls.flatMap(c=>c.targets));
    for(const {id:paired} of session.paired)reserved.add(paired);
    reserved.add(id);
    const needed=session.devices.filter(d=>reserved.has(d.id) && !d.existing).length;
    check(session.baseline.lamps.length+needed<=16,'Keep slots reserved for all binding targets');
    check(!controls.some(c=>!session.bindings.some(b=>b.id===c.id) &&
        c.targets.every(target=>session.applied?.some(a=>a.id===target))),
        'Bind and physically verify controls for the previous batch before another lamp');
}
