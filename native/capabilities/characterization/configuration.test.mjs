import { test } from 'node:test';
import assert from 'node:assert/strict';
import { parseConfiguration } from '../../../transport/configuration.mjs';

const lamp = (id, flags) => ({ id, name: id, ...flags });
const config = (lamps, position) => ({ includeBathroomDefaults: false, lamps,
  wheels: [{ id: 'wheel', name: 'wheel', positions: [position, null, null] }] });

test('legacy config accepts assignments based on capability, not enabled', () => {
  for (const onOffOnly of [undefined, false, true]) {
    for (const enabled of [undefined, false, true]) {
      for (const action of ['dim', 'power']) {
        const flags = {};
        if (onOffOnly !== undefined) flags.onOffOnly = onOffOnly;
        if (enabled !== undefined) flags.enabled = enabled;
        const raw = config([lamp('fixture', flags)], { [action]: 'fixture' });
        if (action === 'dim' && onOffOnly) {
          assert.throws(() => parseConfiguration(raw));
        } else {
          const parsed = parseConfiguration(raw);
          assert.equal(parsed.lamps.get('fixture').enabled, enabled ?? false);
          assert.equal(parsed.lamps.get('fixture').onOffOnly, onOffOnly ?? false);
        }
      }
    }
  }
});

test('legacy config supports enabled/disabled mixed groups but not outlet dimming', () => {
  const lamps = [lamp('white', {enabled:true}), lamp('outlet', {enabled:true,onOffOnly:true}),
    lamp('disabled', {enabled:false})];
  const position = {dim:['white','disabled'],power:['white','outlet','disabled']};
  assert.deepEqual(parseConfiguration(config(lamps, position)).wheels.get('wheel').positions[0], position);
  assert.throws(() => parseConfiguration(config(lamps, {dim:['white','outlet']})));
  assert.throws(() => parseConfiguration(config(lamps, {power:['white','missing']})));
});
