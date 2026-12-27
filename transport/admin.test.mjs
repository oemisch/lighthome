import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdir, mkdtemp, readFile, readdir, rm, stat, symlink, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import {
    applyConfiguration, configurationStatus, listConfigurationBackups, planConfiguration,
    readConfiguration, restoreConfiguration, validateConfiguration,
} from "./admin.mjs";

const initial = {
    lamps: [{ id: "couch", name: "Couch", gatewayId: 1003, enabled: true }],
    wheels: [{ id: "wohnzimmer-dimmer", name: "Wohnzimmer Dimmer", positions: ["couch", null, null] }],
};
const updated = {
    lamps: [...initial.lamps, { id: "sessel", name: "Sessel", enabled: true }],
    wheels: [{ ...initial.wheels[0], positions: [{ dim: ["couch", "sessel"], power: "sessel" }, null, null] }],
};
const hash = bytes => createHash("sha256").update(bytes).digest("hex");

async function stateDirectory(t) {
    const dir = await mkdtemp(join(tmpdir(), "badlicht-admin-"));
    t.after(() => rm(dir, { force: true, recursive: true }));
    return dir;
}

function runCli(dir, args, candidate) {
    const script = new URL("./admin.mjs", import.meta.url);
    const child = spawn(process.execPath, [script.pathname, ...args], {
        env: { ...process.env, BADLICHT_STATE_DIR: dir }, stdio: ["pipe", "pipe", "pipe"],
    });
    let stdout = "";
    let stderr = "";
    child.stdout.on("data", chunk => { stdout += chunk; });
    child.stderr.on("data", chunk => { stderr += chunk; });
    child.stdin.end(candidate);
    return new Promise((resolve, reject) => {
        child.on("error", reject);
        child.on("close", code => {
            try {
                resolve({ code, stderr, output: JSON.parse(stdout) });
            } catch (error) {
                reject(error);
            }
        });
    });
}

test("administration can plan without storing and applies the same revision", async t => {
    const dir = await stateDirectory(t);
    const current = await readConfiguration(dir);
    assert.deepEqual(current.raw, {});
    assert.equal(current.revision, "missing");
    assert.equal(current.effective.lamps[0].id, "lampe");
    assert.equal(current.effective.wheels[0].id, "rad");
    assert.equal(validateConfiguration(initial).valid, true);

    const proposed = await planConfiguration(dir, initial);
    assert.equal(proposed.expectedRevision, "missing");
    assert.equal(proposed.changed, true);
    assert.equal(proposed.diff.lamps.added[0].id, "couch");
    assert.equal(proposed.diff.wheels.added[0].id, "wohnzimmer-dimmer");
    assert.deepEqual(await readdir(dir), []);

    const applied = await applyConfiguration(dir, initial, proposed.expectedRevision);
    const configPath = join(dir, "devices.json");
    const bytes = await readFile(configPath);
    assert.equal(applied.revision, hash(bytes));
    assert.equal(applied.revision, proposed.proposedRevision);
    assert.equal(applied.backupRevision, null);
    assert.equal((await stat(configPath)).mode & 0o777, 0o600);
    assert.deepEqual((await readConfiguration(dir)).raw, initial);

    const noChange = await planConfiguration(dir, { wheels: initial.wheels, lamps: initial.lamps });
    assert.equal(noChange.changed, false);
    assert.equal(noChange.proposedRevision, applied.revision);
});

test("configuration changes make immutable backups and require the expected revision on restore", async t => {
    const dir = await stateDirectory(t);
    const configPath = join(dir, "devices.json");
    const originalBytes = Buffer.from(JSON.stringify(initial));
    await writeFile(configPath, originalBytes, { mode: 0o600 });
    const base = (await readConfiguration(dir)).revision;
    assert.equal(base, hash(originalBytes));
    const plan = await planConfiguration(dir, updated);
    assert.equal(plan.diff.wheels.changed[0].id, "wohnzimmer-dimmer");
    assert.equal(plan.diff.lamps.added[0].id, "sessel");
    await assert.rejects(() => applyConfiguration(dir, updated, "missing"), { code: "revision_conflict" });
    const result = await applyConfiguration(dir, updated, base);
    assert.equal(result.backupRevision, base);
    assert.equal((await listConfigurationBackups(dir))[0].revision, base);
    const stored = join(dir, "devices-backups", base + ".json");
    assert.deepEqual(await readFile(stored), originalBytes);
    await assert.rejects(() => restoreConfiguration(dir, base, base), { code: "revision_conflict" });
    const restored = await restoreConfiguration(dir, base, result.revision);
    assert.equal(restored.revision, base);
    assert.equal(restored.backupRevision, result.revision);
    assert.deepEqual(await readFile(configPath), originalBytes);
    assert.equal((await listConfigurationBackups(dir)).length, 2);
    await assert.rejects(() => restoreConfiguration(dir, "../devices", base), { code: "invalid_revision" });
});

test("overlapping applies can produce only one update against the same revision", async t => {
    const dir = await stateDirectory(t);
    const contenders = await Promise.allSettled([
        applyConfiguration(dir, initial, "missing"),
        applyConfiguration(dir, updated, "missing"),
    ]);
    const applied = contenders.find(item => item.status === "fulfilled");
    const refused = contenders.find(item => item.status === "rejected");
    assert.ok(applied);
    assert.ok(["configuration_locked", "revision_conflict"].includes(refused.reason.code));
    assert.equal((await readConfiguration(dir)).revision, applied.value.revision);
    assert.deepEqual(await readdir(dir), ["devices.json"]);
});

test("an invalid stored configuration can be repaired without displaying or backing up sensitive fields", async t => {
    const dir = await stateDirectory(t);
    const bytes = Buffer.from('{"lamps":[],"password":"do-not-return"}');
    await writeFile(join(dir, "devices.json"), bytes);
    await assert.rejects(() => readConfiguration(dir), { code: "invalid_config" });
    const plan = await planConfiguration(dir, initial);
    assert.equal(plan.expectedRevision, hash(bytes));
    assert.equal(plan.diff, null);
    assert.equal(plan.changed, true);
    assert.ok(!JSON.stringify(plan).includes("do-not-return"));
    const applied = await applyConfiguration(dir, initial, plan.expectedRevision);
    assert.equal(applied.backupRevision, null);
    assert.deepEqual(await listConfigurationBackups(dir), []);
});

test("configuration paths never read symlinks", async t => {
    const dir = await stateDirectory(t);
    const source = join(dir, "source.json");
    await writeFile(source, JSON.stringify(initial));
    await symlink(source, join(dir, "devices.json"));
    await assert.rejects(() => readConfiguration(dir), { code: "ELOOP" });
    assert.equal((await runCli(dir, ["config"])).output.error.code, "io_error");
});

test("machine status discards unrecognized runtime data and marks unmatched revisions", async t => {
    const dir = await stateDirectory(t);
    const applied = await applyConfiguration(dir, initial, "missing");
    await mkdir(join(dir, "badlicht-in-betrieb"));
    await writeFile(join(dir, "badlicht-in-betrieb", "PID"), String(process.pid));
    const now = new Date().toISOString();
    await writeFile(join(dir, "runtime-status.json"), JSON.stringify({
        schemaVersion: 1, pid: process.pid, startedAt: now, updatedAt: now, configRevision: "missing",
        devices: [
            { id: "couch", name: "ignore-this-name", kind: "lamp", transport: "tradfri", status: "connected",
                credential: "do-not-return" },
            { id: "other", name: "ignore-this-name", kind: "lamp", transport: "matter", status: "connected" },
            { id: "rad", name: "ignore-this-name", kind: "wheel", transport: "matter", status: "unexpected" },
        ],
    }));
    const status = await configurationStatus(dir);
    assert.equal(status.valid, true);
    assert.equal(status.revision, applied.revision);
    assert.equal(status.runtime.stale, true);
    assert.deepEqual(status.runtime.devices, [{ id: "couch", name: "Couch", kind: "lamp",
        transport: "tradfri", status: "connected" }]);
    assert.ok(!JSON.stringify(status).includes("do-not-return"));
});

test("the command returns structured JSON without candidate secrets", async t => {
    const dir = await stateDirectory(t);
    const result = await runCli(dir, ["validate"], '{"password":"do-not-return"}');
    assert.equal(result.code, 2);
    assert.equal(result.stderr, "");
    assert.equal(result.output.error.code, "invalid_config");
    assert.ok(!JSON.stringify(result.output).includes("do-not-return"));
    const plan = await runCli(dir, ["plan"], JSON.stringify(initial));
    assert.equal(plan.code, 0);
    assert.equal(plan.output.expectedRevision, "missing");
    assert.equal((await runCli(dir, ["apply", plan.output.expectedRevision], JSON.stringify(initial))).code, 0);
    const conflicting = await runCli(dir, ["apply", "missing"], JSON.stringify(updated));
    assert.equal(conflicting.code, 3);
    assert.equal(conflicting.output.error.code, "revision_conflict");
});

test("the agent previews and restores a color profile without changing device assignments", async t => {
    const dir = await stateDirectory(t);
    const base = await applyConfiguration(dir, initial, "missing");
    assert.equal((await readConfiguration(dir)).effective.colorProfile.brightKelvin, 3000);
    const raw = { ...initial, colorProfile: { brightKelvin: 2900 } };
    const plan = await planConfiguration(dir, raw);
    assert.equal(plan.diff.colorProfile.before.brightKelvin, 3000);
    assert.equal(plan.diff.colorProfile.after.brightKelvin, 2900);
    assert.deepEqual(plan.diff.lamps.changed, []);
    assert.deepEqual(plan.diff.wheels.changed, []);
    assert.equal((await readConfiguration(dir)).effective.colorProfile.brightKelvin, 3000);
    const applied = await applyConfiguration(dir, raw, base.revision);
    assert.equal((await readConfiguration(dir)).effective.colorProfile.brightKelvin, 2900);
    await restoreConfiguration(dir, base.revision, applied.revision);
    assert.equal((await readConfiguration(dir)).effective.colorProfile.brightKelvin, 3000);
});

test("machine status exposes only the latest typed telemetry per configured device", async t => {
    const dir = await stateDirectory(t);
    const { revision } = await applyConfiguration(dir, initial, "missing");
    const now = new Date().toISOString();
    const lamp = { id: "couch", kind: "lamp", transport: "tradfri", status: "connected" };
    const wheel = { id: "wohnzimmer-dimmer", kind: "wheel", transport: "matter", status: "waiting" };
    const event = { endpoint: 9, kind: 1, count: 0, receivedAt: now, suppressed: false };
    const action = { kind: "rgb", value: [0, 120, 255], result: "accepted", at: now };
    async function readDevices(devices) {
        await writeFile(join(dir, "runtime-status.json"), JSON.stringify({
            schemaVersion: 1, pid: process.pid, startedAt: now, updatedAt: now, configRevision: revision, devices,
        }));
        const { runtime } = await configurationStatus(dir);
        assert.ok(!JSON.stringify(runtime).includes("do-not-return"));
        return runtime.devices;
    }
    const cleanLamp = { ...lamp, name: "Couch" };
    const cleanWheel = { ...wheel, name: "Wohnzimmer Dimmer" };
    assert.deepEqual(await readDevices([
        { ...lamp, transport: "matter" }, { ...wheel, kind: "lamp" },
        { ...lamp, lastLampAction: { ...action, raw: "do-not-return" }, lastWheelEvent: event, lastContactAt: now },
        { ...wheel, lastWheelEvent: { ...event, raw: "do-not-return" }, lastLampAction: action, statusChangedAt: now },
        lamp, wheel,
    ]), [
        { ...cleanLamp, lastLampAction: action, lastContactAt: now },
        { ...cleanWheel, lastWheelEvent: event, statusChangedAt: now },
    ]);
    for (const [kind, value] of [["power", 0], ["level", 254], ["temperature", 400]]) {
        const lastLampAction = { kind, value, result: "failed", at: now };
        assert.deepEqual(await readDevices([{ ...lamp, lastLampAction }]), [{ ...cleanLamp, lastLampAction }]);
    }
    for (const invalid of [{ value: [0, 1, 256] }, { value: [0, 1, 2, 3] }, { kind: "power", value: 2 },
        { kind: "level", value: 1 }, { kind: "temperature", value: 65280 }, { result: "do-not-return" },
        { kind: "do-not-return" }, { at: "2026-02-31T12:00:00.000Z" }]) {
        assert.deepEqual(await readDevices([{ ...lamp, lastLampAction: { ...action, ...invalid },
            lastContactAt: "do-not-return", statusChangedAt: now + "do-not-return" }]), [cleanLamp]);
    }
    for (const invalid of [{ count: 256 }, { kind: 3 }, { endpoint: 10 }, { count: 1.5 },
        { receivedAt: "do-not-return" }, { suppressed: "false" }]) {
        assert.deepEqual(await readDevices([{ ...wheel, lastWheelEvent: { ...event, ...invalid } }]), [cleanWheel]);
    }
});
