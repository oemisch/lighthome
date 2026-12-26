import assert from "node:assert/strict";
import { test } from "node:test";
import { ColorControlClient } from "@matter/main/behaviors/color-control";
import { LevelControlClient } from "@matter/main/behaviors/level-control";
import { OnOffClient } from "@matter/main/behaviors/on-off";
import { freshStateOf, lampEndpoint, rgbToXy, stateOf, writeLamp } from "./devices.mjs";

function endpoint({ number = 1, color, commands = {} } = {}) {
    const clusters = new Map([
        [OnOffClient, { onOff: true }],
        [LevelControlClient, { currentLevel: 117 }],
    ]);
    if (color) clusters.set(ColorControlClient, color);
    return {
        number, behaviors: clusters, stateOf: cluster => clusters.get(cluster),
        commandsOf: cluster => cluster === ColorControlClient ? commands : {},
    };
}

test("Matter endpoints preserve brightness-only devices and separate bridged lamps", () => {
    const fixed = endpoint();
    const variable = endpoint({ number: 2, color: {
        colorCapabilities: { colorTemperature: true }, colorMode: 2,
        colorTemperatureMireds: 390, colorTempPhysicalMinMireds: 220, colorTempPhysicalMaxMireds: 480,
    } });
    assert.equal(lampEndpoint({ endpoints: [fixed, variable] }), undefined);
    assert.equal(lampEndpoint({ endpoints: [fixed, variable] }, 2), variable);
    assert.deepEqual(stateOf(fixed), { on: true, level: 117, mired: 0 });
    assert.deepEqual(stateOf(variable), {
        on: true, level: 117, mired: 390, rgb: false, minMired: 220, maxMired: 480, colorKey: undefined,
    });
});

test("an on/off-only Matter endpoint can be selected, read and switched without LevelControl", async () => {
    const actions = [];
    const socket = {
        number: 7,
        behaviors: new Set([OnOffClient]),
        stateOf(cluster) {
            assert.equal(cluster, OnOffClient);
            return { onOff: true };
        },
        async get(selector) {
            assert.deepEqual(selector, { onOff: ["onOff"] });
            return { onOff: { onOff: false } };
        },
        commandsOf(cluster) {
            assert.equal(cluster, OnOffClient);
            return { on: () => actions.push("on"), off: () => actions.push("off") };
        },
    };
    assert.equal(lampEndpoint({ endpoints: [socket] }, 7), undefined);
    assert.equal(lampEndpoint({ endpoints: [socket] }, 7, true), socket);
    assert.deepEqual(stateOf(socket, true), { on: true, level: 0, mired: 0 });
    assert.deepEqual(await freshStateOf(socket, true), { on: false, level: 0, mired: 0 });
    await writeLamp(socket, { kind: "power", value: 0 }, true);
    await writeLamp(socket, { kind: "power", value: 1 }, true);
    await assert.rejects(() => writeLamp(socket, { kind: "level", value: 40 }, true), /An\/Aus/);
    assert.deepEqual(actions, ["off", "on"]);
});

test("Matter XY color does not assume white capability and approximates 3000 K at full light", async () => {
    const requests = [];
    const light = endpoint({
        color: { colorCapabilities: { xy: true, colorTemperature: false }, colorMode: 1,
            colorTemperatureMireds: 390, currentX: 28400, currentY: 25700 },
        commands: { moveToColor(request) { requests.push(request); } },
    });
    const state = stateOf(light);
    assert.equal(state.rgb, true);
    assert.equal(state.mired, 0);
    assert.equal(state.maxMired, 0);
    const warmWhite = [255, 180, 119];
    await writeLamp(light, { kind: "rgb", value: warmWhite });
    assert.equal(requests.length, 1);
    const { colorX, colorY } = rgbToXy(warmWhite);
    assert.deepEqual([requests[0].colorX, requests[0].colorY], [colorX, colorY]);
    assert.ok(Math.abs(colorX / 65536 - 0.432) < 0.003);
    assert.ok(Math.abs(colorY / 65536 - 0.392) < 0.003);
});
