import { test } from 'node:test';
import assert from 'node:assert/strict';
import { aligned, clipRange, duration, recordedRange, visibleEndpoints, WaveCache, zoom } from '../src/plot/model.ts';
import type { Waveform } from '../src/types';
const wave: Waveform = { start: 0, end: 8, revision: 1, complete: false, channels: [
  { channel: 0, unit: 'V', raw: false, segments: [{ epoch: 0, segment: 1, x: [1,2], y: [1,2] }, { epoch: 1, segment: 2, x: [4], y: [4] }] },
  { channel: 0, unit: 'code', raw: true, segments: [{ epoch: 1, segment: 2, x: [4,5], y: [30000,30001] }] },
  { channel: 1, unit: 'V', segments: [{ epoch: 0, segment: 1, x: [2,6], y: [10,-10] }] },
] };

test('shared X does not interpolate missing channel samples, bridge gaps or mix RAW and V', () => {
  const [x, v0, v1, raw0, raw1] = aligned(wave);
  assert.deepEqual(x, [1,2,3,4,5,6]);
  assert.deepEqual(v0, [1,2,null,4,undefined,undefined]);
  assert.deepEqual(v1, [undefined,10,undefined,undefined,undefined,-10]);
  assert.deepEqual(raw0, [undefined,undefined,undefined,30000,30001,undefined]);
  assert.deepEqual(raw1, Array(6).fill(undefined));
});

test('anchored zoom preserves cursor fraction and minimum zoom', () => {
  const before = { start: 10, end: 30 }, f = .23;
  const after = zoom(before, f, -120);
  assert.ok(after.start > before.start && after.end < before.end);
  assert.ok(Math.abs(before.start + f * duration(before) - (after.start + f * duration(after))) < 1e-12);
  assert.ok(duration(zoom({start:0,end:.001}, f, -1200, .0005)) >= .0005);
});

test('cache is byte bounded, LRU and rejects oversized entries', () => {
  const cache = new WaveCache(2700);
  cache.put('a', wave);
  assert.equal(cache.get('a'), wave);
  cache.put('b', {...wave, revision: 2});
  assert.equal(cache.get('a'), undefined);
  assert.equal(cache.get('b')?.revision, 2);
  const bigger = { ...wave, channels: [...wave.channels, ...wave.channels] };
  cache.put('too big', bigger);
  assert.equal(cache.get('too big'), undefined);
  assert.equal(cache.get('b')?.revision, 2);
  assert.ok(cache.bytes <= 2700);
});

test('alignment padding from another channel does not trim a real gap', () => {
  const [time, ch] = aligned({ ...wave, channels: [wave.channels[0], { channel: 1, unit: 'V', segments: [{epoch:0,segment:1,x:[2.25,3.75],y:[1,2]}] }] });
  assert.deepEqual(time, [1,2,2.25,3,3.75,4]);
  assert.deepEqual(ch, [1,2,null,null,null,4]);
});

test('visible readout selects each channel independently, over domains and half-open viewport', () => {
  assert.deepEqual(visibleEndpoints(wave, {start: 0,end: 6.1}), [
    { at: 5, value: 30001, unit: 'code', source: 'envelope' }, { at: 6, value: -10, unit: 'V', source: 'envelope' },
  ]);
  assert.deepEqual(visibleEndpoints(wave, {start: 2.5,end: 5}), [
    { at: 4, value: 4, unit: 'V', source: 'envelope' }, null,
  ]);
  assert.deepEqual(visibleEndpoints(wave, {start: 7,end: 8}), [null,null]);
});

test('backend latest is authoritative even when the envelope endpoint has a different value', () => {
  const data: Waveform = { ...wave, channels: [
    { ...wave.channels[0], latest: { time: 4.8, value: 1.23456789123 } },
    { ...wave.channels[1], latest: { time: 5.2, value: 34567 } },
    { ...wave.channels[2], latest: { time: 6.3, value: -2.34567891234 } },
  ] };
  assert.deepEqual(visibleEndpoints(data, {start:0,end:7}), [
    { at:5.2, value:34567, unit:'code', source:'saved' },
    { at:6.3, value:-2.34567891234, unit:'V', source:'saved' },
  ]);
  assert.deepEqual(visibleEndpoints(data, {start:4,end:5.2}), [
    { at:4.8, value:1.23456789123, unit:'V', source:'saved' }, null,
  ]);
});

test('explicitly empty or out-of-view latest never falls back to min/max', () => {
  for (const latest of [null, {time:7,value:10}, {time:-1,value:10}, {time:5,value:NaN}]) {
    const data: Waveform = { ...wave, channels: [{ ...wave.channels[0], latest }] };
    assert.deepEqual(visibleEndpoints(data, {start:0,end:7}), [null,null]);
  }
});

test('a guaranteed sample wins over legacy envelope within one channel', () => {
  const data: Waveform = { ...wave, channels: [
    { ...wave.channels[0], latest: {time:4.8,value:2.125} }, wave.channels[1],
  ] };
  assert.deepEqual(visibleEndpoints(data, {start:0,end:7}), [
    {at:4.8,value:2.125,unit:'V',source:'saved'}, null,
  ]);
});

test('analysis clips an open-ended viewport to the last committed sample of the selected channel', () => {
  const data: Waveform = { ...wave, start:-1, end:17, channels:[
    { ...wave.channels[0], latest:{ time:1.000000002, value:10 } },
    { ...wave.channels[1], latest:null },
    { ...wave.channels[2], latest:{ time:15, value:11 } },
  ] };
  assert.deepEqual(clipRange({start:-0.5,end:17},recordedRange(data,0)), {start:0,end:1.000000003});
  assert.deepEqual(clipRange({start:2,end:16},recordedRange(data,1)), {start:2,end:15.000000001});
  assert.equal(clipRange({start:2,end:17},recordedRange(data,0)), null);
  assert.equal(recordedRange({...data, channels:[{...data.channels[0],latest:null}]},0), null);
});
