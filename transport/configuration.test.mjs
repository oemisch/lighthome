import assert from "node:assert/strict";
import { test } from "node:test";
import { hasPowerGroup, parseConfiguration, targetForEndpoint, targetsForEndpoint,
    wheelTargetIds } from "./configuration.mjs";

test("the built-in bathroom operation is preserved by an additional wheel and gateway lamp", () => {
    const { lamps, wheels, roles } = parseConfiguration({
        lamps: [{ id: "couch", name: "Couch", gatewayId: 1003, enabled: true }],
        wheels: [{ id: "wohnzimmer-dimmer", name: "Wohnzimmer Dimmer", positions: ["couch", null, "lampe"] }],
    });
    assert.equal(targetForEndpoint(wheels.get("rad"), 9), "lampe");
    assert.equal(targetForEndpoint(wheels.get("wohnzimmer-dimmer"), 1), "couch");
    assert.equal(targetForEndpoint(wheels.get("wohnzimmer-dimmer"), 4), null);
    assert.equal(targetForEndpoint(wheels.get("wohnzimmer-dimmer"), 9), "lampe");
    assert.equal(lamps.get("couch").gatewayId, 1003);
    assert.equal(roles.has("couch"), false);
    assert.equal(roles.get("wohnzimmer-dimmer").kind, "wheel");
    assert.throws(() => parseConfiguration({
        lamps: [{ id: "a", name: "A", gatewayId: 1003 }, { id: "b", name: "B", gatewayId: 1003 }],
    }));
});

test("a position can switch seasonal lights without including them in the dim group", () => {
    const raw = {
        lamps: [
            { id: "couch", name: "Couch", gatewayId: 1003, enabled: true },
            { id: "sessel", name: "Sessel", enabled: true },
            { id: "weihnachtsbaum", name: "Weihnachtsbaum", gatewayId: 65561, onOffOnly: true },
            { id: "weihnachtsstern", name: "Weihnachtsstern", peer: "matter-bridge", endpoint: 4, onOffOnly: true },
        ],
        wheels: [{ id: "wohnzimmer-dimmer", name: "Wohnzimmer Dimmer", positions: [{
            dim: ["couch", "sessel"], power: ["couch", "sessel", "weihnachtsbaum", "weihnachtsstern"],
        }, "couch", "sessel"] }],
    };
    const { roles, wheels } = parseConfiguration(raw);
    const wheel = wheels.get("wohnzimmer-dimmer");
    assert.deepEqual(targetsForEndpoint(wheel, 1), ["couch", "sessel"]);
    assert.deepEqual(targetsForEndpoint(wheel, 2), ["couch", "sessel"]);
    assert.deepEqual(targetsForEndpoint(wheel, 3), ["couch", "sessel", "weihnachtsbaum", "weihnachtsstern"]);
    assert.deepEqual(targetsForEndpoint(wheel, 6), ["couch"]);
    assert.deepEqual(targetsForEndpoint(wheel, 7), ["sessel"]);
    assert.deepEqual([...wheelTargetIds(wheel)], ["couch", "sessel", "weihnachtsbaum", "weihnachtsstern"]);
    assert.equal(hasPowerGroup(wheel), true);
    assert.equal(roles.has("weihnachtsbaum"), false);
    assert.equal(roles.get("matter-bridge").lamps[0].onOffOnly, true);

    raw.wheels[0].positions[0].dim = ["couch", "weihnachtsbaum"];
    assert.throws(() => parseConfiguration(raw), /Schaltgeräte/);
    raw.wheels[0].positions[0] = { power: "weihnachtsstern" };
    const powerOnly = parseConfiguration(raw).wheels.get("wohnzimmer-dimmer");
    assert.deepEqual(targetsForEndpoint(powerOnly, 1), []);
    assert.deepEqual(targetsForEndpoint(powerOnly, 3), ["weihnachtsstern"]);
    assert.equal(hasPowerGroup(powerOnly), false);
});

test("a wheel group maps all three events and leaves its other positions free", () => {
    const raw = {
        lamps: [
            { id: "couch", name: "Couch", gatewayId: 1003, enabled: true },
            { id: "sessel", name: "Sessel", enabled: true },
        ],
        wheels: [{ id: "wohnzimmer-dimmer", name: "Wohnzimmer Dimmer",
            positions: [["couch", "sessel"], null, null] }],
    };
    const wheel = parseConfiguration(raw).wheels.get("wohnzimmer-dimmer");
    for (const endpoint of [1, 2, 3]) assert.deepEqual(targetsForEndpoint(wheel, endpoint), ["couch", "sessel"]);
    for (const endpoint of [4, 5, 6, 7, 8, 9]) assert.deepEqual(targetsForEndpoint(wheel, endpoint), []);
    raw.wheels[0].positions[0] = ["couch", "couch"];
    assert.throws(() => parseConfiguration(raw));
    raw.wheels[0].positions[0] = ["couch", "unbekannt"];
    assert.throws(() => parseConfiguration(raw));
});

test("the built-in wheel may be edited and generic installs can start without bathroom defaults", () => {
    const defaults = parseConfiguration({ wheels: [{ id: "rad", name: "Bad", positions: ["lampe", null, null] }] });
    assert.equal(defaults.wheels.get("rad").positions[1], null);
    const fresh = parseConfiguration({ includeBathroomDefaults: false });
    assert.equal(fresh.lamps.size, 0);
    assert.equal(fresh.roles.size, 0);
});
