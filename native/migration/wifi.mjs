// Only the authenticated admin client handles credentials and wire formats.
import { isDeepStrictEqual as same } from 'node:util';
import { setTimeout as delay } from 'node:timers/promises';
import { createHash } from 'node:crypto';
import { administer } from '../esp32/admin.mjs';
import { check } from './inventory.mjs';
import { recordSource, mappings } from './bindings.mjs';
import { candidate, deviceForPair, recordPair } from './session.mjs';

export function wireless(host, key, send = args => administer(host,key,args), wait = delay) {
    async function read(session, command, ...extra) {
        const {revision} = session;
        const args = ['config','status'].includes(command) ? [command] : [command,revision,...extra];
        const reply = await send(args);
        check(reply.revision === revision, 'ESP revision changed');
        return reply;
    }
    async function baseline(session) {
        const status = await read(session,'status');
        check(status.running === false && status.pending === false,
            'Require stopped routing and confirmed firmware');
        check(same((await read(session,'config')).topology,session.baseline),'ESP topology changed');
        if (session.boot) {
            check(status.slot === session.boot.slot && status.uptime_ms >= session.boot.uptime,
                'Possible restart during admission; inspect manually');
        }
        return {slot:status.slot, uptime:status.uptime_ms};
    }
    async function inspect(session) {
        const boot = await baseline(session);
        const state = await read(session,'zigbee-status');
        check(state.ready && !state.failure && state.remaining_ms === 0 &&
            ['none','empty','one'].includes(state.result),'Coordinator unavailable or admission unresolved');
        const {network,previousJoin} = await read(session,'zigbee-inventory');
        check(!session.network || same(network,session.network),'Zigbee network changed');
        return {boot,network,previousJoin,result:state.result};
    }
    async function support(session) {
        const controls=mappings(session);
        if(controls.length) {
            const info=await read(session,'binding-support');
            check(info.bindingVersion===1,'Binding firmware required before migration');
        }
    }
    async function prepare(session,id) {
        if(!session.control)deviceForPair(session,id);
        else check(session.control.id===id && session.pending===null,'Wrong control');
        await support(session);
        const {boot,network,previousJoin} = await inspect(session);
        return {...session,pending:id,boot,network,previousJoin};
    }
    async function enroll(session, persist, opened) {
        await support(session);
        const before = await inspect(session);
        check(before.previousJoin === session.previousJoin,'Another admission occurred');
        if(!session.control)deviceForPair({...session,pending:null},session.pending);
        else check(session.control.id===session.pending,'Wrong pending control');
        persist(session);
        let state;
        try {
            state = await read(session,'zigbee-open');
            check(state.ready && state.remaining_ms > 0 && state.result === 'empty',
                'Unexpected admission state; do not reset');
            opened();
            const deadline = performance.now() + state.remaining_ms;
            while (state.remaining_ms && state.result === 'empty' && performance.now() < deadline) {
                await wait(Math.min(1000,state.remaining_ms));
                state = await read(session,'zigbee-status');
                check(state.ready && !state.failure,'Coordinator unavailable');
            }
        } finally {
            // Even a lost open response can mean admission is active. Never retry open.
            const closed = await read(session,'zigbee-close');
            check(closed.remaining_ms === 0 && closed.ready,'Check admission status before recovery');
            if (state) check(closed.result === 'one','No unique closed admission; inspect before recovery');
        }
        check(['empty','one'].includes(state.result),'Unresolved admission; inspect manually');
        return recover(session);
    }
    async function recover(session) {
        check(session.pending !== null && session.boot && session.network &&
            Object.hasOwn(session,'previousJoin'),'Missing wireless admission baseline');
        const before = await inspect(session);
        check(before.result === 'one' && before.previousJoin && before.previousJoin !== session.previousJoin,
            'No new unique announcement; do not reset another device');
        const probe = await read(session,session.control?'zigbee-source':'zigbee-probe');
        check((session.control?probe.source.ieee:probe.lamp.peer.ieee) === before.previousJoin,'Probe does not match announcement');
        const after = await inspect(session);
        check(after.result === 'one' && after.previousJoin === before.previousJoin,
            'Admission changed during probe');
        if(session.control)return recordSource(session,probe);
        const next = recordPair(session,probe);
        delete next.boot;
        return next;
    }
    async function stage(session,file) {
        await support(session);
        const topology = candidate(session);
        const digest = createHash('sha256').update(JSON.stringify(topology)).digest('hex');
        await inspect(session);
        const plan = await read(session,'plan',file);
        check(plan.changed === true && plan['diff.colorProfile'] === false &&
            plan.lamps === topology.lamps.length && plan.wheels === topology.wheels.length &&
            plan.digest === digest,'Unexpected staged plan; do not apply');
        return plan;
    }
    async function binding(session,command,step) {
        const state=await inspect(session);
        check(state.result==='one' && state.previousJoin===session.control.source.ieee,
            'Admission changed before binding');
        return read(session,command,step);
    }
    async function running(session) {
        const status=await read(session,'status');
        check(status.running && !status.pending && same((await read(session,'config')).topology,session.baseline),
            'Restore the reviewed topology and running controller first');
        const state=await read(session,'zigbee-status');
        check(state.ready && !state.remaining_ms && !state.failure,'Coordinator unavailable or admission open');
    }
    return {prepare,enroll,recover,stage,binding,support,inspect,running};
}
