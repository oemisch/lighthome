import assert from "node:assert/strict";
import { test } from "node:test";
import { readColorHex, targetSelection } from "./menu.mjs";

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
