import { execFile } from "node:child_process";
import { createHash } from "node:crypto";
import { constants } from "node:fs";
import { link, lstat, mkdir, mkdtemp, open, readdir, rename, rm, rmdir } from "node:fs/promises";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";
import { parseConfiguration } from "./configuration.mjs";

const maxBytes = 256 * 1024;
const absentRevision = "missing";
const digestPattern = /^[a-f0-9]{64}$/;
const configurationFile = "devices.json";
const backupDirectory = "devices-backups";
const mutationLock = "devices-admin.lock";
const execFileAsync = promisify(execFile);

export class AdminError extends Error {
    constructor(code, message, details) {
        super(message);
        this.name = "AdminError";
        this.code = code;
        if (details) this.details = details;
    }
}

function revisionOf(bytes) {
    return createHash("sha256").update(bytes).digest("hex");
}

function serializableConfiguration(value) {
    return {
        lamps: [...value.lamps.values()],
        wheels: [...value.wheels.values()],
        roles: [...value.roles.entries()].map(([id, role]) => ({ id, ...role })),
        colorProfile: value.colorProfile,
    };
}

function sortedJsonValue(value) {
    if (Array.isArray(value)) return value.map(sortedJsonValue);
    if (!value || typeof value !== "object") return value;
    return Object.fromEntries(Object.keys(value).sort().map(key => [key, sortedJsonValue(value[key])]));
}

function serialize(candidate) {
    return Buffer.from(JSON.stringify(sortedJsonValue(candidate), null, 2) + "\n");
}

function decode(bytes) {
    let candidate;
    try {
        candidate = JSON.parse(bytes.toString("utf8"));
    } catch {
        throw new AdminError("invalid_config", "Die Konfiguration enthält kein gültiges JSON.");
    }
    return candidate;
}

export function validateConfiguration(candidate) {
    try {
        const effective = serializableConfiguration(parseConfiguration(candidate));
        return { valid: true, effective };
    } catch (error) {
        throw new AdminError("invalid_config", error.message);
    }
}

function prepareCandidate(candidate) {
    validateConfiguration(candidate);
    const bytes = serialize(candidate);
    if (bytes.length > maxBytes) {
        throw new AdminError("invalid_config", "Die Konfiguration ist zu groß.");
    }
    const raw = decode(bytes);
    const { effective } = validateConfiguration(raw);
    return { bytes, raw, effective, revision: revisionOf(bytes) };
}

async function readFileSafely(path) {
    let file;
    try {
        file = await open(path, constants.O_RDONLY | constants.O_NOFOLLOW | constants.O_NONBLOCK);
    } catch (error) {
        if (error.code === "ENOENT") return;
        throw error;
    }
    try {
        const stat = await file.stat();
        if (!stat.isFile() || stat.size > maxBytes) {
            throw new AdminError("unsafe_file", "Die Datei ist keine kleine reguläre Konfigurationsdatei.");
        }
        const bytes = await file.readFile();
        if (bytes.length > maxBytes) throw new AdminError("unsafe_file", "Die Datei ist zu groß.");
        return bytes;
    } finally {
        await file.close();
    }
}

async function snapshot(stateDirectory) {
    const bytes = await readFileSafely(join(stateDirectory, configurationFile));
    if (!bytes) {
        return { revision: absentRevision, raw: {}, effective: validateConfiguration({}).effective };
    }
    const revision = revisionOf(bytes);
    try {
        const raw = decode(bytes);
        return { bytes, revision, raw, effective: validateConfiguration(raw).effective };
    } catch (error) {
        if (error.code !== "invalid_config") throw error;
        return { revision, invalid: error.message };
    }
}

export async function readConfiguration(stateDirectory) {
    const current = await snapshot(stateDirectory);
    if (current.invalid) throw new AdminError("invalid_config", current.invalid, { revision: current.revision });
    return { revision: current.revision, raw: current.raw, effective: current.effective };
}

function diffById(before, after) {
    const previous = new Map(before.map(item => [item.id, item]));
    const next = new Map(after.map(item => [item.id, item]));
    return {
        added: after.filter(item => !previous.has(item.id)),
        removed: before.filter(item => !next.has(item.id)),
        changed: after.flatMap(item => {
            const old = previous.get(item.id);
            return old && !serialize(old).equals(serialize(item)) ? [{ id: item.id, before: old, after: item }] : [];
        }),
    };
}

function describeChange(current, proposed, exact = false) {
    const changed = exact ? current.revision !== proposed.revision :
        Boolean(current.invalid) || !serialize(current.raw).equals(serialize(proposed.raw));
    return {
        expectedRevision: current.revision,
        proposedRevision: changed ? proposed.revision : current.revision,
        changed,
        diff: current.invalid ? null : {
            lamps: diffById(current.effective.lamps, proposed.effective.lamps),
            wheels: diffById(current.effective.wheels, proposed.effective.wheels),
            colorProfile: serialize(current.effective.colorProfile).equals(serialize(proposed.effective.colorProfile)) ?
                null : { before: current.effective.colorProfile, after: proposed.effective.colorProfile },
        },
    };
}

export async function planConfiguration(stateDirectory, candidate) {
    return describeChange(await snapshot(stateDirectory), prepareCandidate(candidate));
}

function assertRevision(expected) {
    if (typeof expected !== "string" || (expected !== absentRevision && !digestPattern.test(expected))) {
        throw new AdminError("invalid_revision", "Die erwartete Revision fehlt oder ist ungültig.");
    }
}

function checkRevision(expected, actual) {
    if (expected !== actual) {
        throw new AdminError("revision_conflict", "Die Konfiguration wurde seit der Vorschau geändert.", {
            expectedRevision: expected, actualRevision: actual,
        });
    }
}

async function writePrivateFile(path, bytes) {
    const file = await open(path, "wx", 0o600);
    try {
        await file.writeFile(bytes);
        await file.sync();
    } finally {
        await file.close();
    }
}

async function ensureBackupDirectory(path) {
    try {
        await mkdir(path, { mode: 0o700 });
    } catch (error) {
        if (error.code !== "EEXIST") throw error;
    }
    if (!(await lstat(path)).isDirectory()) {
        throw new AdminError("unsafe_file", "Das Verzeichnis für Sicherungen ist ungültig.");
    }
}

async function saveBackup(stateDirectory, temporary, current) {
    if (!current.bytes) return null;
    const directory = join(stateDirectory, backupDirectory);
    await ensureBackupDirectory(directory);
    const path = join(directory, current.revision + ".json");
    const previous = join(temporary, "previous.json");
    await writePrivateFile(previous, current.bytes);
    try {
        await link(previous, path);
    } catch (error) {
        if (error.code !== "EEXIST") throw error;
        const existing = await readFileSafely(path);
        if (!existing || revisionOf(existing) !== current.revision) {
            throw new AdminError("corrupt_backup", "Eine vorhandene Sicherung stimmt nicht mit ihrer Revision überein.");
        }
    }
    return current.revision;
}

async function applyPrepared(stateDirectory, proposed, expectedRevision, exact = false) {
    assertRevision(expectedRevision);
    await mkdir(stateDirectory, { recursive: true, mode: 0o700 });
    const lock = join(stateDirectory, mutationLock);
    try {
        await mkdir(lock, { mode: 0o700 });
    } catch (error) {
        if (error.code !== "EEXIST") throw error;
        throw new AdminError("configuration_locked", "Die Konfiguration wird gerade geändert.");
    }
    let temporary;
    try {
        const current = await snapshot(stateDirectory);
        checkRevision(expectedRevision, current.revision);
        const plan = describeChange(current, proposed, exact);
        if (!plan.changed) return { ...plan, revision: current.revision, backupRevision: null };
        temporary = await mkdtemp(join(stateDirectory, ".devices-admin-"));
        const replacement = join(temporary, configurationFile);
        await writePrivateFile(replacement, proposed.bytes);
        const backupRevision = await saveBackup(stateDirectory, temporary, current);
        checkRevision(expectedRevision, (await snapshot(stateDirectory)).revision);
        await rename(replacement, join(stateDirectory, configurationFile));
        return { ...plan, revision: proposed.revision, backupRevision };
    } finally {
        try {
            if (temporary) await rm(temporary, { recursive: true, force: true });
        } finally {
            await rmdir(lock);
        }
    }
}

export async function applyConfiguration(stateDirectory, candidate, expectedRevision) {
    return applyPrepared(stateDirectory, prepareCandidate(candidate), expectedRevision);
}

async function readBackupDirectory(stateDirectory) {
    const directory = join(stateDirectory, backupDirectory);
    try {
        if (!(await lstat(directory)).isDirectory()) {
            throw new AdminError("unsafe_file", "Das Verzeichnis für Sicherungen ist ungültig.");
        }
        return directory;
    } catch (error) {
        if (error.code === "ENOENT") return;
        throw error;
    }
}

export async function listConfigurationBackups(stateDirectory) {
    const directory = await readBackupDirectory(stateDirectory);
    if (!directory) return [];
    const entries = await readdir(directory, { withFileTypes: true });
    const backups = [];
    for (const entry of entries) {
        const revision = entry.name.slice(0, -5);
        if (!entry.isFile() || !entry.name.endsWith(".json") || !digestPattern.test(revision)) continue;
        const info = await lstat(join(directory, entry.name));
        if (info.isFile() && info.size <= maxBytes) {
            backups.push({ revision, createdAt: info.mtime.toISOString() });
        }
    }
    return backups.sort((a, b) => b.createdAt.localeCompare(a.createdAt) || a.revision.localeCompare(b.revision));
}

export async function restoreConfiguration(stateDirectory, backupRevision, expectedRevision) {
    if (typeof backupRevision !== "string" || !digestPattern.test(backupRevision)) {
        throw new AdminError("invalid_revision", "Die Sicherungsrevision ist ungültig.");
    }
    const directory = await readBackupDirectory(stateDirectory);
    const bytes = directory && await readFileSafely(join(directory, backupRevision + ".json"));
    if (!bytes) throw new AdminError("missing_backup", "Die angegebene Sicherung wurde nicht gefunden.");
    if (revisionOf(bytes) !== backupRevision) {
        throw new AdminError("corrupt_backup", "Die gespeicherte Sicherung stimmt nicht mit ihrer Revision überein.");
    }
    const raw = decode(bytes);
    const { effective } = validateConfiguration(raw);
    return applyPrepared(stateDirectory, { bytes, raw, effective, revision: backupRevision }, expectedRevision, true);
}

function pidIsAlive(pid) {
    try {
        process.kill(pid, 0);
        return true;
    } catch (error) {
        return error.code === "EPERM";
    }
}

async function serviceState(stateDirectory) {
    if (process.platform === "linux") {
        try {
            const { stdout } = await execFileAsync("systemctl", ["--user", "show", "badlicht.service",
                "--property=LoadState,ActiveState,SubState,UnitFileState,MainPID"], { timeout: 2500, maxBuffer: 8192 });
            const fields = Object.fromEntries(stdout.trim().split("\n").map(line => line.split("=")));
            const known = (value, allowed) => allowed.includes(value) ? value : "unknown";
            return {
                manager: "systemd",
                load: known(fields.LoadState, ["loaded", "not-found", "error", "masked"]),
                state: known(fields.ActiveState, ["active", "inactive", "failed", "activating", "deactivating", "reloading"]),
                substate: known(fields.SubState, ["running", "dead", "failed", "start", "start-pre", "stop", "auto-restart", "exited"]),
                enabled: known(fields.UnitFileState, ["enabled", "enabled-runtime", "disabled", "static", "masked", "generated"]),
                pid: Number(fields.MainPID) || null,
            };
        } catch {
            return { manager: "systemd", state: "unknown", pid: null };
        }
    }
    try {
        const bytes = await readFileSafely(join(stateDirectory, "badlicht-in-betrieb", "PID"));
        const text = bytes?.toString("utf8").trim();
        const pid = /^\d{1,9}$/.test(text ?? "") ? Number(text) : 0;
        return { manager: "process", state: pid >= 2 && pidIsAlive(pid) ? "process_exists" : "not_running", pid: pid || null };
    } catch {
        return { manager: "process", state: "unknown", pid: null };
    }
}

function validDate(date) {
    if (typeof date !== "string" || !/^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{3})?Z$/.test(date)) return false;
    const time = Date.parse(date);
    return Number.isFinite(time) && new Date(time).toISOString() === date.replace(/(\d\d:\d\d:\d\d)Z$/, "$1.000Z");
}

function inRange(value, min, max) {
    return Number.isInteger(value) && value >= min && value <= max;
}

function validActionValue(kind, value) {
    switch (kind) {
        case "power": return inRange(value, 0, 1);
        case "level": return inRange(value, 2, 254);
        case "temperature": return inRange(value, 1, 65279);
        case "rgb": return Array.isArray(value) && value.length === 3 && value.every(v => inRange(v, 0, 255));
        default: return false;
    }
}

// Rebuild every nested object. A runtime snapshot may contain fields from another release.
function deviceTelemetry(device) {
    const telemetry = {};
    if (validDate(device.lastContactAt)) telemetry.lastContactAt = device.lastContactAt;
    if (validDate(device.statusChangedAt)) telemetry.statusChangedAt = device.statusChangedAt;
    if (device.kind === "wheel" && device.lastWheelEvent) {
        const { endpoint, kind, count, receivedAt, suppressed } = device.lastWheelEvent;
        if (inRange(endpoint, 1, 9) && [1, 5, 6].includes(kind) && inRange(count, 0, 255) &&
            validDate(receivedAt) && typeof suppressed === "boolean") {
            telemetry.lastWheelEvent = { endpoint, kind, count, receivedAt, suppressed };
        }
    }
    if (device.kind === "lamp" && device.lastLampAction) {
        const { kind, value, result, at } = device.lastLampAction;
        if (validActionValue(kind, value) && ["accepted", "failed"].includes(result) && validDate(at)) {
            telemetry.lastLampAction = { kind, value, result, at };
        }
    }
    return telemetry;
}

async function runtimeState(stateDirectory, current, service) {
    let data;
    try {
        const bytes = await readFileSafely(join(stateDirectory, "runtime-status.json"));
        if (!bytes) return null;
        data = JSON.parse(bytes.toString("utf8"));
    } catch {
        return null;
    }
    if (!data || data.schemaVersion !== 1 || !Number.isSafeInteger(data.pid) || data.pid < 2 ||
        !validDate(data.startedAt) || !validDate(data.updatedAt) || !Array.isArray(data.devices) ||
        (data.configRevision !== absentRevision &&
            (typeof data.configRevision !== "string" || !digestPattern.test(data.configRevision)))) return null;
    let staleReason = null;
    if (!["active", "process_exists"].includes(service.state) || data.pid !== service.pid) staleReason = "service_changed";
    else if (data.configRevision !== current.revision) staleReason = "configuration_changed";
    const devices = new Map();
    for (const { id, name, gatewayId } of current.effective?.lamps ?? []) {
        devices.set(id, { id, name, kind: "lamp", transport: gatewayId ? "tradfri" : "matter" });
    }
    for (const { id, name } of current.effective?.wheels ?? []) {
        devices.set(id, { id, name, kind: "wheel", transport: "matter" });
    }
    return {
        schemaVersion: 1, pid: data.pid, startedAt: data.startedAt, updatedAt: data.updatedAt,
        configRevision: data.configRevision, stale: staleReason !== null, staleReason,
        devices: data.devices.flatMap(device => {
            const expected = devices.get(device?.id);
            if (!expected || device.kind !== expected.kind || device.transport !== expected.transport ||
                !["connected", "waiting", "unpaired", "disabled"].includes(device.status)) return [];
            devices.delete(device.id);
            return [{ ...expected, status: device.status, ...deviceTelemetry(device) }];
        }),
    };
}

export async function configurationStatus(stateDirectory) {
    const [current, service] = await Promise.all([snapshot(stateDirectory), serviceState(stateDirectory)]);
    return {
        revision: current.revision,
        valid: !current.invalid,
        lamps: current.effective?.lamps.length ?? null,
        wheels: current.effective?.wheels.length ?? null,
        service,
        runtime: await runtimeState(stateDirectory, current, service),
    };
}

async function readCandidate() {
    const chunks = [];
    let length = 0;
    for await (const chunk of process.stdin) {
        length += chunk.length;
        if (length > maxBytes) throw new AdminError("invalid_config", "Die Konfiguration ist zu groß.");
        chunks.push(chunk);
    }
    return decode(Buffer.concat(chunks));
}

async function main(args) {
    const [command, revision, expectedRevision] = args;
    const stateDirectory = process.env.BADLICHT_STATE_DIR ??
        fileURLToPath(new URL("../.local/state/", import.meta.url));
    try {
        let result;
        if (args.length === 1 && command === "status") result = await configurationStatus(stateDirectory);
        else if (args.length === 1 && command === "config") result = await readConfiguration(stateDirectory);
        else if (args.length === 1 && command === "validate") result = validateConfiguration(await readCandidate());
        else if (args.length === 1 && command === "plan") result = await planConfiguration(stateDirectory, await readCandidate());
        else if (args.length === 2 && command === "apply") result = await applyConfiguration(stateDirectory, await readCandidate(), revision);
        else if (args.length === 1 && command === "backups") result = await listConfigurationBackups(stateDirectory);
        else if (args.length === 3 && command === "restore") result = await restoreConfiguration(stateDirectory, revision, expectedRevision);
        else throw new AdminError("usage", "Aufruf: status | config | validate | plan | apply REVISION | backups | restore SICHERUNG REVISION");
        console.log(JSON.stringify(result));
    } catch (error) {
        const reason = error instanceof AdminError ? error :
            new AdminError("io_error", "Der Zugriff auf die Konfiguration ist fehlgeschlagen.");
        console.log(JSON.stringify({ error: {
            code: reason.code, message: reason.message, ...reason.details,
        } }));
        process.exitCode = ["revision_conflict", "configuration_locked"].includes(reason.code) ? 3 : 2;
    }
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
    await main(process.argv.slice(2));
}
