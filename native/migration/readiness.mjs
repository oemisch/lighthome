// The gateway reports room membership, not Zigbee binding tables. No room ID
// is a Zigbee group address and no membership alone establishes an assignment.
import { createHash } from 'node:crypto';
import { check, isId } from './inventory.mjs';
import { deviceForPair } from './session.mjs';

const nonControls = new Set(['lightbulb','plug','signalRepeater','blind','airPurifier']);
function kindOf(type) {
    if (type === 'remote' || type === 'slaveRemote') return 'switch';
    if (type === 'motionSensor') return 'motion';
    return null;
}
function identified(value) {
    return typeof value === 'string' && value.length > 0 && value.length <= 160 &&
        value === value.trim() && !/[\p{Cc}\p{Cf}]/u.test(value);
}

export function reviewTemplate(session) {
    const {revision,baseline,devices,groups} = session;
    const inventoryDigest = createHash('sha256')
        .update(JSON.stringify({revision,baseline,devices,groups})).digest('hex');
    const controls = devices.filter(d=>!nonControls.has(d.type)).map(d=>({
        id:d.id, name:d.name, model:d.model, firmware:d.firmware || '',
        firmwareConfirmed:identified(d.firmware), kind:kindOf(d.type),
        mode:null, group:0, mask:1, targets:[], directCapacity:null,
        mappingConfirmed:false, spareTested:false, groupConfirmed:false,
    }));
    return {version:1,revision,inventoryDigest,censusComplete:false,offHub:[],controls};
}

function targetFor(session, id, mask) {
    const device = deviceForPair({...session,pending:null,paired:[]},id);
    check(['lightbulb','plug'].includes(device.type),
        'Binding target must be an inventoried, supported lamp or plug');
    const lamp = session.baseline.lamps.find(l=>l.id===device.role);
    check(!device.existing || (lamp?.peer.type==='tradfri' && lamp.peer.id===id && lamp.enabled!==false),
        'Binding target is disabled or has a different identity');
    // Reject impossible migrations before a reset. The ESP validates the actual
    // endpoints and their configured profiles before sending a binding request.
    const profiles = mask===1 ? ['outlet','level','white','rgb'] :
        mask===3 ? ['level','white','rgb'] : ['white','rgb'];
    check(profiles.includes(device.profile) && profiles.includes(device.expected),
        'Binding target does not cover the requested controls');
    return device;
}

// Always validate against the original snapshot, including previously migrated
// targets. Advancing a revision must not silently remove a required association.
export function validateReview(session,review) {
    const expected = reviewTemplate(session);
    check(review?.version===expected.version && review.revision===expected.revision &&
        review.inventoryDigest===expected.inventoryDigest,'Review belongs to another inventory');
    check(review.censusComplete===true && Array.isArray(review.offHub) && review.offHub.length===0,
        'Verify the complete physical census and resolve all off-hub controls before migration');
    check(Array.isArray(review.controls) && review.controls.length===expected.controls.length,
        'Review every steering device before migration');
    const reviewed = new Map(review.controls.map(c=>[c?.id,c]));
    const groups = new Set();
    const additions = new Set();
    return expected.controls.map(source=>{
        const row = reviewed.get(source.id);
        check(source.kind && identified(source.model), 'Unidentified or unsupported steering device');
        check(row && row.name===source.name && row.model===source.model && row.kind===source.kind &&
            identified(row.firmware) && row.firmwareConfirmed===true &&
            (!source.firmware || row.firmware===source.firmware), 'Verify steering identity, model and firmware');
        check(row.mappingConfirmed===true && row.spareTested===true,
            'Confirm original assignments and physical spare tests for each model, firmware and binding mode');
        const {id,kind,mode,group,mask,targets} = row;
        check(['direct','group','fixed'].includes(mode) && [1,3,5,7].includes(mask) &&
            (kind!=='motion' || mask===1), 'Unsupported steering mode or cluster selection');
        check(Array.isArray(targets) && targets.length>=1 && targets.length<=16 &&
            targets.every(isId) && new Set(targets).size===targets.length, 'Missing or duplicate binding target');
        if (mode==='direct') {
            check(group===0,'Direct binding cannot use a group');
            // Each direct destination consumes one entry per cluster. Available
            // entries must have been measured on the same model and firmware.
            if (targets.length>1 || row.directCapacity!=null) {
                const clusters = [1,2,4].filter(bit=>mask & bit).length;
                check(Number.isInteger(row.directCapacity) && row.directCapacity<=255 &&
                    row.directCapacity>=clusters*targets.length,
                    'Verify sufficient free direct binding entries on spare hardware');
            }
        } else {
            check(Number.isInteger(group) && group>=1 && group<=0xfff7 && !groups.has(group) &&
                row.groupConfirmed===true, 'Confirm a distinct, conflict-free Zigbee group for every group control');
            groups.add(group);
        }
        for (const target of targets) {
            if (!targetFor(session,target,mask).existing) additions.add(target);
        }
        check(session.baseline.lamps.length+additions.size<=16,
            'Insufficient ESP output slots to restore all steering assignments');
        return {id,kind,mode,group,mask,targets:[...targets]};
    });
}
