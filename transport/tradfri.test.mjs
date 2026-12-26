import assert from "node:assert/strict";
import { EventEmitter, once } from "node:events";
import { chmod, mkdtemp, rm, symlink, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import sdk from "node-tradfri-client";
import { connectTradfri, loadTradfriCredentials, tradfriDeviceType, tradfriLampState, tradfriOperation } from "./tradfri.mjs";

const credentials = { version: 1, host: "gateway.local", identity: "test-id", psk: "test-psk" };
const white = { 9003: 65537, 5750: 2, 9019: 1, 3311: [{ 9003: 0, 5850: 1, 5851: 127, 5711: 333 }] };
const whiteState = { on: true, level: 127, mired: 333, minMired: 250, maxMired: 454 };
const plug = { 9003: 65539, 5750: 3, 9019: 1, 3312: [{ 9003: 0, 5850: 1 }] };
const plugState = { on: true, level: 0, mired: 0, dimmable: false };
const parse = data => new sdk.Accessory().parse(data).fixBuggedProperties().createProxy();

test("the installed SDK parses gateway brightness, white spectrum, and RGB state", () => {
    assert.deepEqual(tradfriLampState(parse(white)), whiteState);
    const rgb = parse({ ...white, 3311: [{ 9003: 0, 5850: 1, 5851: 64, 5707: 0, 5708: 65279 }] });
    assert.deepEqual(tradfriLampState(rgb), { on: true, level: 64, mired: 0, rgb: true, color: [255, 0, 0] });
    const fixed = parse({ ...white, 3311: [{ 9003: 0, 5850: 0, 5851: 64 }] });
    assert.deepEqual(tradfriLampState(fixed), { on: false, level: 64, mired: 0 });
    assert.equal(tradfriLampState(parse({ ...white, 9019: 0 })), undefined);
    assert.equal(tradfriLampState(parse({ ...white, 5750: 3 })), undefined);
    assert.equal(tradfriDeviceType(parse(plug)), "plug");
    assert.deepEqual(tradfriLampState(parse(plug)), plugState);
});

test("writes use the SDK scales and match each light's capabilities", () => {
    assert.deepEqual(tradfriOperation(whiteState, { kind: "temperature", value: 500 }), {
        colorTemperature: 100, transitionTime: 0,
    });
    assert.deepEqual(tradfriOperation(whiteState, { kind: "level", value: 127 }), {
        onOff: true, dimmer: 50, transitionTime: 0,
    });
    assert.deepEqual(tradfriOperation({ rgb: true }, { kind: "rgb", value: [255, 77, 12] }), {
        color: "ff4d0c", transitionTime: 0,
    });
    assert.throws(() => tradfriOperation(whiteState, { kind: "rgb", value: [255, 77, 12] }));
    assert.throws(() => tradfriOperation({ mired: 0 }, { kind: "temperature", value: 333 }));
});

test("independent gateway lamps publish, accept commands, and rearm only from fresh state", async () => {
    const reports = new EventEmitter();
    const client = new EventEmitter();
    client.connect = async () => {};
    client.observeDevices = async () => {
        client.emit("device updated", parse(white));
        client.emit("device updated", parse({ ...white, 9003: 65538 }));
    };
    client.request = async path => ({ code: "2.05", payload: { ...white, 9003: Number(path.split("/").at(-1)) } });
    const commands = [];
    client.operateLight = async (device, operation, force) => commands.push({ id: device.instanceId, operation, force });
    client.destroy = () => { client.destroyed = true; };
    const gateway = connectTradfri({ credentials, createClient: () => client,
        onReport: (id, state) => reports.emit(String(id), state) });
    try {
        assert.deepEqual(await once(reports, "65538"), [whiteState]);
        assert.deepEqual(gateway.readLamp(65537), whiteState);
        assert.deepEqual(await gateway.refreshLamp(65538), whiteState);
        await gateway.writeLamp(65538, { kind: "level", value: 127 });
        assert.deepEqual(commands, [{ id: 65538, operation: { onOff: true, dimmer: 50, transitionTime: 0 }, force: true }]);
        const lost = once(reports, "65537");
        client.emit("connection lost");
        assert.deepEqual(await lost, [undefined]);
        assert.equal(gateway.readLamp(65538), undefined);
        await assert.rejects(() => gateway.writeLamp(65538, { kind: "power", value: 1 }));
        const recovered = once(reports, "65538");
        client.emit("connection alive");
        assert.deepEqual(await recovered, [whiteState]);
        client.emit("device removed", 65538);
        assert.equal(gateway.readLamp(65538), undefined);
        assert.deepEqual(gateway.readLamp(65537), whiteState);
    } finally {
        gateway.close();
    }
    assert.equal(client.destroyed, true);
});

test("a gateway outlet uses operatePlug and rejects brightness or color commands", async () => {
    const report = new EventEmitter();
    const client = new EventEmitter();
    client.connect = async () => {};
    client.observeDevices = async () => { client.emit("device updated", parse(plug)); };
    client.destroy = () => {};
    client.operateLight = () => assert.fail("outlet routed through light API");
    const writes = [];
    client.operatePlug = async (device, operation, force) => writes.push({ id: device.instanceId, operation, force });
    const gateway = connectTradfri({ credentials, createClient: () => client,
        onReport: (id, state) => report.emit(String(id), state) });
    try {
        assert.deepEqual(await once(report, "65539"), [plugState]);
        await assert.rejects(() => gateway.writeLamp(65539, { kind: "level", value: 127 }));
        await assert.rejects(() => gateway.writeLamp(65539, { kind: "temperature", value: 333 }));
        await gateway.writeLamp(65539, { kind: "power", value: 0 });
        assert.deepEqual(writes, [{ id: 65539, operation: { onOff: false }, force: true }]);
    } finally {
        gateway.close();
    }
});

test("gateway credentials require a private file and never follow a symbolic link", async () => {
    const directory = await mkdtemp(join(tmpdir(), "badlicht-tradfri-"));
    try {
        const privateFile = join(directory, "private.json");
        await writeFile(privateFile, JSON.stringify(credentials), { mode: 0o600 });
        assert.deepEqual(await loadTradfriCredentials(privateFile), credentials);
        const publicFile = join(directory, "public.json");
        await writeFile(publicFile, JSON.stringify(credentials), { mode: 0o644 });
        await chmod(publicFile, 0o644);
        await assert.rejects(() => loadTradfriCredentials(publicFile));
        const alias = join(directory, "symlink.json");
        await symlink(privateFile, alias);
        await assert.rejects(() => loadTradfriCredentials(alias));
    } finally {
        await rm(directory, { recursive: true, force: true });
    }
});
