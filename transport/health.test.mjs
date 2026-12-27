import assert from "node:assert/strict";
import { mkdtemp, readFile, readdir, rm, stat } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import { readWheelTest, releaseWheelTest, runtimeHealth, startWheelTest } from "./health.mjs";
import { Runtime } from "./runtime.mjs";

const devices = [
    { id: "rad", name: "Drehrad", kind: "wheel", transport: "matter", status: "waiting", extra: "ignore" },
    { id: "other-wheel", name: "Zweites Rad", kind: "wheel", transport: "matter", status: "connected" },
    { id: "not-paired", name: "Ohne Kopplung", kind: "wheel", transport: "matter", status: "unpaired" },
    { id: "lampe", name: "Lampe", kind: "lamp", transport: "tradfri", status: "connected" },
];
const report = (kind = 1, count = 0, endpoint = 1) => ({ kind, count, endpoint, number: 123n });

function clock() {
    const epoch = Date.parse("2025-01-01T10:00:00Z");
    let time = 0;
    const queue = new Map();
    const timers = {
        clock: () => time, wall: () => epoch + time,
        schedule(callback, millis) {
            const handle = {};
            queue.set(handle, { due: time + millis, callback });
            return handle;
        },
        cancel: handle => { queue.delete(handle); },
    };
    return {
        timers,
        stamp: () => new Date(epoch + time).toISOString(),
        tick(ms) {
            const until = time + ms;
            while (true) {
                const next = [...queue].filter(([, entry]) => entry.due <= until)
                    .sort((a, b) => a[1].due - b[1].due)[0];
                if (!next) break;
                const [handle, entry] = next;
                time = entry.due;
                queue.delete(handle);
                entry.callback();
            }
            time = until;
        },
    };
}

async function fixture(t, options = {}) {
    const dir = await mkdtemp(join(tmpdir(), "lh-"));
    const fake = clock();
    const health = runtimeHealth(dir, "missing", devices, { timers: fake.timers, ...options });
    t.after(async () => {
        health.close();
        await rm(dir, { force: true, recursive: true });
    });
    async function snapshot() {
        return JSON.parse(await readFile(join(dir, "runtime-status.json"), "utf8"));
    }
    return { dir, health, fake, snapshot };
}

test("health only retains bounded latest contact, device events and transport result", async t => {
    const { health, fake, snapshot, dir } = await fixture(t);
    const initial = await snapshot();
    assert.equal(initial.schemaVersion, 1);
    assert.equal(initial.configRevision, "missing");
    assert.equal(initial.devices[0].statusChangedAt, fake.stamp());
    assert.equal(initial.devices[0].extra, undefined);

    fake.tick(1);
    health.update("rad", "connected");
    const connectedAt = fake.stamp();
    fake.tick(2);
    health.wheelEvent("rad", report());
    fake.tick(3);
    health.wheelEvent("rad", report(6, 3));
    const receivedAt = fake.stamp();
    health.contact("lampe");
    health.lampAction("lampe", { kind: "rgb", value: [255, 104, 18], password: "ignore-me" }, "accepted");
    fake.tick(1);
    health.lampAction("lampe", { kind: "power", value: 1, password: "ignore-me" }, "failed");
    const failedAt = fake.stamp();
    health.lampAction("lampe", { kind: "arbitrary", value: "invalid" }, "accepted");
    fake.tick(500);

    const data = await snapshot();
    const wheel = data.devices.find(device => device.id === "rad");
    assert.equal(wheel.statusChangedAt, connectedAt);
    assert.equal(wheel.lastContactAt, receivedAt);
    assert.deepEqual(wheel.lastWheelEvent, { endpoint: 1, kind: 6, count: 3, receivedAt, suppressed: false });
    const lamp = data.devices.find(device => device.id === "lampe");
    assert.equal(lamp.lastContactAt, receivedAt);
    assert.deepEqual(lamp.lastLampAction, { kind: "power", value: 1, result: "failed", at: failedAt });
    assert.ok(!JSON.stringify(data).includes("ignore-me"));
    assert.deepEqual(await readdir(dir), ["runtime-status.json"]);
});

test("a lease passively captures one wheel and release discards the rest of the same gesture", async t => {
    const transitions = [];
    const { dir, health, snapshot, fake } = await fixture(t, {
        onTestChange: (id, testing) => transitions.push({ id, testing }),
    });
    await health.listen();
    assert.equal((await stat(join(dir, "wheel-test.sock"))).mode & 0o777, 0o600);
    const testMode = await startWheelTest(dir, "rad");
    assert.equal(testMode.wheelId, "rad");
    assert.equal(testMode.expiresAt, "2025-01-01T10:00:20.000Z");
    await assert.rejects(() => startWheelTest(dir, "rad"), { code: "wheel_test_busy" });
    await assert.rejects(() => startWheelTest(dir, "not-paired"), { code: "wheel_not_available" });
    await assert.rejects(() => startWheelTest(dir, "lampe"), { code: "wheel_not_available" });
    await assert.rejects(() => startWheelTest(dir, "rad", 61), { code: "wheel_test_request_invalid" });

    assert.equal(health.wheelEvent("other-wheel", report()), false);
    assert.equal(health.wheelEvent("rad", report()), true);
    assert.equal(health.wheelEvent("rad", report(5, 2)), true);
    const read = await readWheelTest(dir, "rad", testMode.leaseId, { after: 1 });
    assert.deepEqual(read.events, [{ sequence: 2, endpoint: 1, kind: 5, count: 2, receivedAt: fake.stamp() }]);
    assert.deepEqual(await releaseWheelTest(dir, "rad", "wrong-lease"), { released: false });
    assert.deepEqual(await releaseWheelTest(dir, "rad", testMode.leaseId), { released: true });
    assert.equal(health.wheelEvent("rad", report(6, 2)), true);
    assert.equal(health.wheelEvent("rad", report()), false);
    await assert.rejects(() => readWheelTest(dir, "rad", testMode.leaseId), { code: "wheel_test_expired" });
    assert.deepEqual(transitions, [{ id: "rad", testing: true }, { id: "rad", testing: false }]);
    fake.tick(500);
    assert.ok(!JSON.stringify(await snapshot()).includes(testMode.leaseId));
});

test("expiry resumes normal input and the service drops outstanding test connections at shutdown", async t => {
    const { dir, health, fake } = await fixture(t);
    await health.listen();
    const first = await startWheelTest(dir, "rad", 5);
    fake.tick(4_000);
    assert.equal(health.wheelEvent("rad", report()), true);
    fake.tick(1_000);
    await assert.rejects(() => readWheelTest(dir, "rad", first.leaseId), { code: "wheel_test_expired" });
    assert.equal(health.wheelEvent("rad", report(6, 3)), true);
    assert.equal(health.wheelEvent("rad", report()), false);

    const second = await startWheelTest(dir, "rad", 5);
    const outstanding = assert.rejects(() => readWheelTest(dir, "rad", second.leaseId, { waitSeconds: 5 }),
        { code: "wheel_test_unavailable" });
    health.close();
    await outstanding;
    assert.equal(health.wheelEvent("rad", report()), false);
});

test("passive test long-poll exposes fresh events and has a fixed queue limit", async t => {
    const { dir, health } = await fixture(t);
    await health.listen();
    const scope = await startWheelTest(dir, "rad");
    const next = readWheelTest(dir, "rad", scope.leaseId, { waitSeconds: 2 });
    health.wheelEvent("rad", report(6, 1, 3));
    assert.equal((await next).events[0].endpoint, 3);
    for (let i = 0; i < 80; i++) health.wheelEvent("rad", report());
    const results = await readWheelTest(dir, "rad", scope.leaseId);
    assert.equal(results.events.length, 64);
    assert.equal(results.events.at(-1).sequence, 81);
    assert.notEqual(results.events[0].sequence, 1);
});

test("starting a test waits for invalidated pre-test actions and never dispatches their stale writes", async t => {
    const started = Promise.withResolvers();
    const cancellation = Promise.withResolvers();
    const preparation = Promise.withResolvers();
    const writes = [];
    const runtime = new Runtime({
        active: true, fatal: error => assert.fail(String(error)), log: () => {},
        readLamp: () => ({ on: true, level: 50, mired: 0 }),
        refreshLamp: async () => ({ on: true, level: 50, mired: 0 }),
        writeLamp: async command => { writes.push(command); },
        engine: {
            async ask(command) {
                if (command.startsWith("wheel ")) {
                    started.resolve();
                    return preparation.promise;
                }
            },
        },
    });
    const { dir, health } = await fixture(t, {
        onTestChange(id, isTesting) {
            assert.equal(id, "rad");
            if (isTesting) cancellation.resolve();
            return runtime.resetWheelInput(0);
        },
    });
    await health.listen();
    runtime.lampConnection(true);
    runtime.wheelConnection(true);
    runtime.wheelReport({ ...report(), number: 1n });
    await started.promise;

    const scope = startWheelTest(dir, "rad");
    await cancellation.promise;
    assert.equal(health.wheelEvent("rad", report(6, 2)), true);
    preparation.resolve({ kind: "level", value: 63 });
    await scope;
    assert.deepEqual(writes, []);
    await runtime.stop();
});
