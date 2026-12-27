import { randomUUID } from "node:crypto";
import { renameSync, writeFileSync, unlinkSync } from "node:fs";
import { chmod, lstat, unlink } from "node:fs/promises";
import { createConnection, createServer } from "node:net";
import { join } from "node:path";

const socketName = "wheel-test.sock";
const eventLimit = 64;
const minimumTtl = 5;
const maximumTtl = 60;
const maximumWait = 5;
// A completion report can bring the cumulative count from a test rotation.
// Discard continuations of that gesture briefly after releasing its lease.
const continuationMillis = 1_350;

class WheelTestError extends Error {
    constructor(code, message) {
        super(message);
        this.code = code;
    }
}

const unavailable = () => new WheelTestError("wheel_test_unavailable", "Der Rad-Test ist beim laufenden Dienst nicht verfügbar.");
const invalid = () => new WheelTestError("wheel_test_request_invalid", "Die Rad-Test-Anfrage ist ungültig.");
const expired = () => new WheelTestError("wheel_test_expired", "Der Rad-Test ist abgelaufen oder beendet.");

function isInteger(value, min, max) {
    return Number.isInteger(value) && value >= min && value <= max;
}

function recordedAction(command, result, at) {
    if (!["accepted", "failed"].includes(result)) return;
    const { kind, value } = command;
    const valid = kind === "power" ? isInteger(value, 0, 1)
        : kind === "level" ? isInteger(value, 2, 254)
        : kind === "temperature" ? isInteger(value, 1, 65279)
        : kind === "rgb" && Array.isArray(value) && value.length === 3 && value.every(v => isInteger(v, 0, 255));
    if (valid) return { kind, value: Array.isArray(value) ? [...value] : value, result, at };
}

function wheelTests(rows, onTestChange, timers) {
    const leases = new Map();
    const continuations = new Map();
    const now = () => timers.clock();
    const wall = () => timers.wall();
    let closed = false;

    async function clear(id, lease, notify = true) {
        if (leases.get(id) !== lease) return;
        leases.delete(id);
        timers.cancel(lease.timer);
        for (const waiter of lease.waiters) waiter(false);
        if (notify) return onTestChange(id, false);
    }

    function active(id) {
        const lease = leases.get(id);
        if (lease && lease.deadline > now()) return lease;
        if (lease) void Promise.resolve(clear(id, lease)).catch(() => {});
    }

    function shouldSuppress(id, event, receivedAt) {
        const lease = active(id);
        let endpoints = continuations.get(id);
        if (!lease) {
            const deadline = endpoints?.get(event.endpoint);
            if (deadline === undefined) return false;
            if (event.kind === 6 || deadline <= now()) endpoints.delete(event.endpoint);
            return deadline > now();
        }

        if (!endpoints) continuations.set(id, endpoints = new Map());
        if (event.kind === 6) endpoints.delete(event.endpoint);
        else endpoints.set(event.endpoint, now() + continuationMillis);
        lease.events.push({ sequence: ++lease.sequence, ...event, receivedAt });
        if (lease.events.length > eventLimit) lease.events.shift();
        for (const waiter of lease.waiters) waiter(true);
        return true;
    }

    function waitForEvent(lease, seconds, signal) {
        return new Promise(resolve => {
            if (signal.aborted) {
                resolve(false);
                return;
            }
            const timer = timers.schedule(() => done(true), seconds * 1_000);
            const abort = () => done(false);
            function done(ok) {
                timers.cancel(timer);
                lease.waiters.delete(done);
                signal.removeEventListener("abort", abort);
                resolve(ok);
            }
            lease.waiters.add(done);
            signal.addEventListener("abort", abort, { once: true });
        });
    }

    async function request(body, signal) {
        if (closed) throw unavailable();
        if (!body || typeof body !== "object" || typeof body.wheelId !== "string") throw invalid();
        const { wheelId, operation, leaseId } = body;
        if (operation === "start") {
            if (!isInteger(body.ttlSeconds, minimumTtl, maximumTtl)) throw invalid();
            const row = rows.get(wheelId);
            if (row?.kind !== "wheel" || !["connected", "waiting"].includes(row.status)) {
                throw new WheelTestError("wheel_not_available", "Das gewählte Rad ist in diesem Dienst nicht gekoppelt.");
            }
            if (active(wheelId)) {
                throw new WheelTestError("wheel_test_busy", "Für dieses Rad läuft bereits ein Test.");
            }
            const ttl = body.ttlSeconds * 1_000;
            const lease = {
                id: randomUUID(), deadline: now() + ttl, expiresAt: new Date(wall() + ttl).toISOString(),
                events: [], sequence: 0, waiters: new Set(),
            };
            leases.set(wheelId, lease);
            lease.timer = timers.schedule(() => void Promise.resolve(clear(wheelId, lease)).catch(() => {}), ttl);
            lease.timer.unref?.();
            try {
                await onTestChange(wheelId, true);
            } catch {
                await clear(wheelId, lease);
                throw unavailable();
            }
            if (active(wheelId) !== lease) throw expired();
            if (signal.aborted) {
                await clear(wheelId, lease);
                throw expired();
            }
            return { wheelId, leaseId: lease.id, expiresAt: lease.expiresAt };
        }

        if (typeof leaseId !== "string") throw invalid();
        const lease = active(wheelId);
        if (operation === "release") {
            if (!lease || lease.id !== leaseId) return { released: false };
            await clear(wheelId, lease);
            return { released: true };
        }
        if (operation !== "read" || !isInteger(body.after, 0, Number.MAX_SAFE_INTEGER) ||
            !isInteger(body.waitSeconds, 0, maximumWait)) throw invalid();
        if (!lease || lease.id !== leaseId) throw expired();
        if (body.after >= lease.sequence && body.waitSeconds) {
            if (!await waitForEvent(lease, body.waitSeconds, signal) || active(wheelId) !== lease) throw expired();
        }
        return { wheelId, expiresAt: lease.expiresAt, events: lease.events.filter(event => event.sequence > body.after) };
    }

    return {
        request, shouldSuppress,
        close() {
            closed = true;
            for (const [id, lease] of leases) clear(id, lease, false);
            continuations.clear();
        },
    };
}

async function clearStaleSocket(path) {
    try {
        const info = await lstat(path);
        if (!info.isSocket() || info.uid !== process.getuid()) throw unavailable();
        // The life of this socket is covered by the same run lock as the service.
        await unlink(path);
    } catch (error) {
        if (error.code !== "ENOENT") throw error;
    }
}

async function listen(path, request) {
    await clearStaleSocket(path);
    const clients = new Set();
    const server = createServer(socket => {
        clients.add(socket);
        const controller = new AbortController();
        socket.setTimeout(8_000, () => socket.destroy());
        socket.on("error", () => socket.destroy());
        socket.once("close", () => {
            clients.delete(socket);
            controller.abort();
        });
        let input = "";
        const receive = chunk => {
            input += chunk;
            if (input.length > 512) {
                socket.destroy();
                return;
            }
            const end = input.indexOf("\n");
            if (end < 0) return;
            socket.off("data", receive);
            void (async () => {
                let response;
                try {
                    const body = JSON.parse(input.slice(0, end));
                    response = { value: await request(body, controller.signal) };
                } catch (error) {
                    const reason = error instanceof WheelTestError ? error :
                        error instanceof SyntaxError ? invalid() : unavailable();
                    response = { error: { code: reason.code, message: reason.message } };
                }
                if (!socket.destroyed) socket.end(JSON.stringify(response) + "\n");
            })();
        };
        socket.setEncoding("utf8");
        socket.on("data", receive);
    });
    server.maxConnections = 16;
    await new Promise((resolve, reject) => {
        server.once("error", reject);
        server.listen(path, () => {
            server.off("error", reject);
            server.on("error", () => {});
            resolve();
        });
    });
    try {
        await chmod(path, 0o600);
    } catch {
        for (const socket of clients) socket.destroy();
        server.close();
        throw unavailable();
    }
    server.unref();
    return () => {
        for (const socket of clients) socket.destroy();
        server.close();
    };
}

// Publish only bounded device activity. Pairing and gateway credentials do not enter this snapshot.
export function runtimeHealth(directory, configRevision, devices, { onTestChange = () => {}, timers } = {}) {
    timers = {
        clock: () => performance.now(), wall: () => Date.now(),
        schedule: (callback, delay) => setTimeout(callback, delay), cancel: timer => clearTimeout(timer),
        ...timers,
    };
    const stamp = () => new Date(timers.wall()).toISOString();
    const startedAt = stamp();
    const rows = new Map(devices.map(({ id, name, kind, transport, status }) =>
        [id, { id, name, kind, transport, status, statusChangedAt: startedAt }]));
    const target = join(directory, "runtime-status.json");
    const temporary = join(directory, `runtime-status.${process.pid}.tmp`);
    const tests = wheelTests(rows, onTestChange, timers);
    let timer;
    let closeSocket;
    let closed = false;
    function write() {
        timers.cancel(timer);
        timer = undefined;
        try {
            const snapshot = {
                schemaVersion: 1, pid: process.pid, startedAt, updatedAt: stamp(),
                configRevision, devices: [...rows.values()],
            };
            writeFileSync(temporary, JSON.stringify(snapshot) + "\n", { mode: 0o600 });
            renameSync(temporary, target);
        } catch {
            // Diagnostics must never interrupt running lights.
            try { unlinkSync(temporary); } catch { /* No temporary file to clean up. */ }
        }
    }
    function scheduleWrite() {
        if (closed || timer) return;
        timer = timers.schedule(write, 500);
        timer.unref?.();
    }
    write();

    return {
        async listen() {
            closeSocket = await listen(join(directory, socketName), tests.request);
        },
        update(id, status) {
            const row = rows.get(id);
            if (!row || row.status === status || closed) return;
            row.status = status;
            row.statusChangedAt = stamp();
            if (status === "connected") row.lastContactAt = row.statusChangedAt;
            scheduleWrite();
        },
        contact(id) {
            const row = rows.get(id);
            if (!row || closed) return;
            row.lastContactAt = stamp();
            scheduleWrite();
        },
        wheelEvent(id, { endpoint, kind, count }) {
            const row = rows.get(id);
            if (row?.kind !== "wheel" || closed || !isInteger(endpoint, 1, 9) ||
                ![1, 5, 6].includes(kind) || !isInteger(count, 0, 255)) return false;
            const receivedAt = stamp();
            const event = { endpoint, kind, count };
            const suppressed = tests.shouldSuppress(id, event, receivedAt);
            row.lastWheelEvent = { ...event, receivedAt, suppressed };
            row.lastContactAt = receivedAt;
            scheduleWrite();
            return suppressed;
        },
        lampAction(id, command, result) {
            const row = rows.get(id);
            if (row?.kind !== "lamp" || closed) return;
            const action = recordedAction(command, result, stamp());
            if (!action) return;
            row.lastLampAction = action;
            if (result === "accepted") row.lastContactAt = action.at;
            scheduleWrite();
        },
        close() {
            if (closed) return;
            closed = true;
            tests.close();
            closeSocket?.();
            if (timer) write();
        },
    };
}

function requestWheelTest(directory, body, timeout) {
    return new Promise((resolve, reject) => {
        const socket = createConnection(join(directory, socketName));
        let input = "";
        let done = false;
        function finish(value, error) {
            if (done) return;
            done = true;
            socket.destroy();
            if (error) reject(error);
            else resolve(value);
        }
        socket.setTimeout(timeout, () => finish(undefined, unavailable()));
        socket.once("error", () => finish(undefined, unavailable()));
        socket.once("close", () => finish(undefined, unavailable()));
        socket.once("connect", () => socket.write(JSON.stringify(body) + "\n"));
        socket.setEncoding("utf8");
        socket.on("data", chunk => {
            input += chunk;
            if (input.length > 16_384) {
                finish(undefined, unavailable());
                return;
            }
            const end = input.indexOf("\n");
            if (end < 0) return;
            try {
                const response = JSON.parse(input.slice(0, end));
                if (response.error) {
                    finish(undefined, new WheelTestError(response.error.code, response.error.message));
                } else {
                    finish(response.value);
                }
            } catch {
                finish(undefined, unavailable());
            }
        });
    });
}

export function startWheelTest(directory, wheelId, ttlSeconds = 20) {
    return requestWheelTest(directory, { operation: "start", wheelId, ttlSeconds }, 7_000);
}

export function readWheelTest(directory, wheelId, leaseId, { after = 0, waitSeconds = 0 } = {}) {
    return requestWheelTest(directory, { operation: "read", wheelId, leaseId, after, waitSeconds }, 7_000);
}

export function releaseWheelTest(directory, wheelId, leaseId) {
    return requestWheelTest(directory, { operation: "release", wheelId, leaseId }, 7_000);
}
