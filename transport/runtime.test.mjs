import assert from "node:assert/strict";
import { test } from "node:test";
import { fileURLToPath } from "node:url";
import { parseConfiguration, profileCommand } from "./configuration.mjs";
import { Engine } from "./engine.mjs";
import { GroupControl, Runtime } from "./runtime.mjs";

const binary = process.env.BADLICHT_BINARY ?? fileURLToPath(new URL("../target/debug/badlicht", import.meta.url));

test("Rust and transport gate Matter catch-up, increment the wheel and follow observed brightness", async () => {
    const commands = [];
    let state = { on: false, level: 50, mired: 333 };
    const fail = () => assert.fail("Lokaler Dienst ist fehlgeschlagen");
    const engine = new Engine(binary, fail);
    const runtime = new Runtime({
        active: true, engine, fatal: fail,
        readLamp: () => state,
        refreshLamp: async () => state,
        writeLamp: async command => { commands.push(command); },
        log: () => {},
    });
    const report = (endpoint, kind, number, count) => runtime.wheelReport({ endpoint, kind, number, count });
    try {
        runtime.lampConnection(true);
        report(3, 6, 8n, 1);
        runtime.wheelConnection(true);
        await runtime.queue;
        assert.deepEqual(commands, []);

        report(1, 1, 9n, 0);
        await runtime.queue;
        assert.deepEqual(commands, [{ kind: "level", value: 13 }]);
        report(1, 5, 10n, 2);
        report(1, 6, 11n, 2);
        await runtime.queue;
        assert.deepEqual(commands.splice(0), [
            { kind: "level", value: 13 },
            { kind: "level", value: 26 },
        ]);

        state = { on: true, level: 26, mired: 333 };
        runtime.lampReport();
        await runtime.queue;
        assert.deepEqual(commands.splice(0), [{ kind: "temperature", value: 445 }]);

        state = { on: true, level: 254, mired: 445 };
        runtime.lampReport();
        await runtime.queue;
        assert.deepEqual(commands.splice(0), [{ kind: "temperature", value: 333 }]);

        state = { ...state, mired: 400 };
        runtime.lampReport();
        runtime.lampConnection(false);
        runtime.wheelConnection(false);
        report(6, 6, 12n, 1);
        runtime.lampConnection(true);
        runtime.wheelConnection(true);
        report(6, 6, 12n, 1);
        await runtime.queue;
        assert.deepEqual(commands, []);

        report(6, 6, 13n, 1);
        await runtime.queue;
        assert.deepEqual(commands, [{ kind: "power", value: 0 }]);
    } finally {
        await runtime.stop();
        await engine.close();
    }
});

test("a mixed group switches off together and dims relative to each member", async () => {
    const fail = () => assert.fail("Lokaler Dienst ist fehlgeschlagen");
    const groupEngine = new Engine(binary, fail);
    const group = new GroupControl(groupEngine, () => {}, fail);
    const make = ({ on, level, onOffOnly = false, dimmable = true }) => {
        let state = { on, level, mired: 0, dimmable };
        const commands = [];
        const engine = new Engine(binary, fail);
        const runtime = new Runtime({
            active: true, engine, fatal: fail, onOffOnly,
            readLamp: () => state,
            refreshLamp: async () => state,
            writeLamp: async command => {
                commands.push(command);
                state = command.kind === "power" ? { ...state, on: Boolean(command.value) } :
                    { ...state, on: true, level: command.value };
                runtime.lampReport();
            },
            log: () => {},
        });
        runtime.lampConnection(true);
        runtime.wheelConnection(true, 1);
        return { engine, runtime, commands };
    };
    const lamps = [
        make({ on: true, level: 50 }),
        make({ on: false, level: 100 }),
        make({ on: false, level: 0, onOffOnly: true }),
        make({ on: false, level: 0, dimmable: false }),
    ];
    const targets = lamps.map(lamp => lamp.runtime);
    try {
        await group.toggle(targets, () => true);
        for (const lamp of lamps) assert.deepEqual(lamp.commands.splice(0), [{ kind: "power", value: 0 }]);
        await group.toggle(targets, () => true);
        for (const lamp of lamps) assert.deepEqual(lamp.commands.splice(0), [{ kind: "power", value: 1 }]);

        for (const runtime of targets) {
            runtime.wheelReport({ endpoint: 1, kind: 1, number: 1n, count: 0 }, 1);
        }
        await Promise.all(targets.map(runtime => runtime.queue));
        assert.deepEqual(lamps[0].commands.splice(0), [{ kind: "level", value: 63 }]);
        assert.deepEqual(lamps[1].commands.splice(0), [{ kind: "level", value: 113 }]);
        assert.deepEqual(lamps[2].commands, []);
        assert.deepEqual(lamps[3].commands, []);

        targets[1].lampConnection(false);
        await group.toggle(targets, () => true);
        for (const lamp of lamps) assert.deepEqual(lamp.commands, []);
    } finally {
        await Promise.all(targets.map(runtime => runtime.stop()));
        await Promise.all([groupEngine, ...lamps.map(lamp => lamp.engine)].map(engine => engine.close()));
    }
});

test("the configured RGB and white curves reach the Rust worker", async () => {
    const engine = new Engine(binary, () => assert.fail("Rust worker stopped unexpectedly"));
    try {
        const { colorProfile } = parseConfiguration({
            colorProfile: { brightKelvin: 2900, rgb: [[250, 110, 30], [249, 160, 80], [255, 195, 160]] },
        });
        assert.equal(await engine.ask(profileCommand(colorProfile)), undefined);
        assert.equal(await engine.ask("lamp 0 2 0 rgb 0 0 -"), undefined);
        assert.deepEqual(await engine.ask("lamp 1 2 0 rgb 0 0 -"), { kind: "rgb", value: [250, 110, 30] });
        assert.deepEqual(await engine.ask("lamp 1 254 0 rgb 0 0 -"), { kind: "rgb", value: [255, 195, 160] });
        await engine.ask("disconnect");
        assert.equal(await engine.ask("lamp 0 13 440 ct 250 454 -"), undefined);
        assert.deepEqual(await engine.ask("lamp 1 254 440 ct 250 454 -"), { kind: "temperature", value: 345 });
    } finally {
        await engine.close();
    }
});
