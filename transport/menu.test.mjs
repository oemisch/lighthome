import assert from "node:assert/strict";
import { test } from "node:test";
import { describeWheelEvent, readColorHex, targetSelection } from "./menu.mjs";

test("terminal selection uses the displayed indices and separates keep from clear", () => {
    const targets = [{ id: "couch" }, { id: "reading-lamp" }, { id: "outlet" }];
    assert.deepEqual(targetSelection("1, 3", targets, []), ["couch", "outlet"]);
    assert.deepEqual(targetSelection("", targets, ["reading-lamp"]), ["reading-lamp"]);
    assert.deepEqual(targetSelection("-", targets, ["reading-lamp"]), []);
    for (const invalid of ["0", "4", "1 1", "2e0", "foo"]) assert.throws(() => targetSelection(invalid, targets, []));
});


test("terminal color entry accepts a six-digit RGB hex value", () => {
    assert.deepEqual(readColorHex("#FF6812"), [255, 104, 18]);
    assert.deepEqual(readColorHex("ffb477"), [255, 180, 119]);
    assert.throws(() => readColorHex("orange"));
    assert.throws(() => readColorHex("#f80"));
});


test("the wheel preview uses separate rotary and press mappings", () => {
    const wheel = { positions: [{ dim: ["lamp"], power: ["lamp", "outlet"] }, null, "lamp"] };
    const names = new Map([["lamp", "Leseleuchte"], ["outlet", "Steckdose"]]);
    assert.match(describeWheelEvent({ endpoint: 2, kind: 1, count: 0 }, wheel, names),
        /Platz 1 · Drehen ↓ · Beginn · Endpunkt 2 · Ziele: Leseleuchte$/);
    assert.match(describeWheelEvent({ endpoint: 3, kind: 6, count: 1 }, wheel, names),
        /Platz 1 · Druck · abgeschlossen, Anzahl 1 · Endpunkt 3 · Ziele: Leseleuchte, Steckdose$/);
    assert.match(describeWheelEvent({ endpoint: 4, kind: 5, count: 2 }, wheel, names),
        /Platz 2 · Drehen ↑ · laufend, Anzahl 2 · Endpunkt 4 · Ziele: frei$/);
});
