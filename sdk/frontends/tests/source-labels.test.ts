import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { SOURCE_GROUPS, sourceNames } from '../src/source-labels.ts';

const sources = SOURCE_GROUPS.flatMap(group => group.sources);

test('source labels match the SDK CLI and device wire bit order', () => {
  const cli = readFileSync(new URL('../../sdk/dvm_sdk/cli.py', import.meta.url), 'utf8');
  const wire = readFileSync(new URL('../../../src/wire/dvm_wire.h', import.meta.url), 'utf8');
  const cliTuple = /_CHANNEL_NAMES\s*=\s*\(([^)]+)\)/.exec(cli);
  const wireEnum = /enum dvm_channel\s*\{([^}]+)\}/.exec(wire);
  assert.ok(cliTuple && wireEnum);
  const cliNames = [...cliTuple[1].matchAll(/'([^']+)'/g)].map(match => match[1].toUpperCase());
  const wireNames = [...wireEnum[1].matchAll(/DVM_(\w+)/g)].map(match => match[1]).filter(name => name !== 'CHANNEL_COUNT');
  assert.equal(cliNames.length, 12);
  assert.deepEqual(sources.map(source => source.name), cliNames);
  assert.deepEqual(sources.map(source => source.name), wireNames);
  assert.deepEqual(sources.map(source => source.bit), Array.from({ length: 12 }, (_, bit) => bit));
  assert.deepEqual(SOURCE_GROUPS[0].sources.map(source => source.name), ['CH0', 'CH1']);
  assert.ok(SOURCE_GROUPS[1].sources.every(source => !source.name.startsWith('CH')));
});

test('source snapshot names preserve single bits, compound masks and absent configuration', () => {
  for (const source of sources) assert.equal(sourceNames(1 << source.bit), source.name);
  assert.equal(sourceNames(0x885), 'CH0、AZ0、REF1、GND1');
  assert.equal(sourceNames(0x51a), 'CH1、AZ1、PC0、DAC0、GND0');
  assert.equal(sourceNames(0xfff), sources.map(source => source.name).join('、'));
  assert.equal(sourceNames(undefined), '—');
  assert.equal(sourceNames(null), '—');
  assert.equal(sourceNames(0), '无');
});
