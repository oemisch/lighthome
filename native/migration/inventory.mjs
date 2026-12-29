// Read-only inventory of the original gateway via the supported local SDK.
import sdk from 'node-tradfri-client';
import { createTradfriClient, loadTradfriCredentials, tradfriDeviceType, withTradfriTimeout } from '../../transport/tradfri.mjs';
const { Accessory, Group, AccessoryTypes } = sdk;
export class MigrationError extends Error {}
export const check = (ok, message) => { if (!ok) throw new MigrationError(message); };
export const isId = id => Number.isInteger(id) && id > 0 && id <= 0xffffffff;
const label = value => typeof value === 'string' ? value.replace(/[\p{Cc}\p{Cf}]/gu, '').slice(0, 160) : '';
// Never turn a truncated or sanitized identifier into a match for tested hardware.
const identification = value => typeof value === 'string' && value === label(value) ? value.trim() : '';
function ids(value) {
    check(Array.isArray(value) && value.length <= 512 && value.every(isId) && new Set(value).size === value.length, 'Invalid gateway inventory IDs');
    return [...value].sort((a,b) => a-b);
}
const sameIds = (a,b) => a.length === b.length && a.every((id,i) => id === b[i]);
async function get(client, resource) {
    const response = await withTradfriTimeout(client.request(resource, 'get'));
    check(response.code === '2.05' && response.payload != null, 'Incomplete gateway inventory');
    return response.payload;
}
export async function readGatewayInventory(client) {
    const deviceIds = ids(await get(client,'15001'));
    const groupIds = ids(await get(client,'15004'));
    const devices = [];
    for (const id of deviceIds) {
        const raw = await get(client,`15001/${id}`);
        check(raw && raw['9003'] === id && Number.isInteger(raw['5750']), 'Invalid gateway device');
        const item = new Accessory().parse(raw).fixBuggedProperties().createProxy();
        const type = tradfriDeviceType(item);
        const category = AccessoryTypes[raw['5750']] ?? 'unknown';
        check(!(item.switchList?.length && !['remote','slaveRemote','soundRemote','motionSensor','unknown'].includes(category)) &&
            !((item.lightList?.length || item.plugList?.length) && ['remote','slaveRemote','motionSensor'].includes(category)),
            'Ambiguous gateway steering device');
        const profile = type === 'plug' ? 'outlet' : type === 'light' ? ({rgb:'rgb',white:'white',none:'level'})[item.lightList[0].spectrum] : null;
        devices.push({id, name:label(item.name), model:identification(item.deviceInfo?.modelNumber),
            firmware:identification(item.deviceInfo?.firmwareVersion),
            type:category, profile:profile ?? null, reachable:item.alive === true});
    }
    const groups = [];
    for (const id of groupIds) {
        const raw = await get(client,`15004/${id}`);
        check(raw && raw['9003'] === id, 'Invalid gateway group');
        const group = new Group().parse(raw);
        const members = ids(group.deviceIDs);
        check(members.every(member => deviceIds.includes(member)), 'Gateway group membership changed or is incomplete');
        groups.push({id,name:label(group.name),members});
    }
    check(sameIds(deviceIds,ids(await get(client,'15001'))) && sameIds(groupIds,ids(await get(client,'15004'))), 'Gateway inventory changed during collection');
    return {devices,groups};
}
export async function snapshotGateway(credentialsPath, makeClient = createTradfriClient) {
    const credentials = await loadTradfriCredentials(credentialsPath);
    const client = makeClient(credentials.host,false);
    try {
        await withTradfriTimeout(client.connect(credentials.identity, credentials.psk),12000);
        return await readGatewayInventory(client);
    } finally { client.destroy(); }
}
