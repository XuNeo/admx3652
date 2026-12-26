import assert from 'node:assert/strict';
import { test } from 'node:test';
import { rateLabel, rateSps } from '../src/rates.ts';

test('rates display SPS without rounding requests to actual values', () => {
  const fifty = { request_mhz: 50000, actual_mhz: 49960 };
  assert.equal(rateLabel(fifty), '50 SPS（实际 49.96 SPS）');
  assert.equal(fifty.request_mhz, 50000);
  assert.equal(rateLabel({ request_mhz: 16667, actual_mhz: 16661 }), '16.667 SPS（实际 16.661 SPS）');
  assert.equal(rateLabel({ request_mhz: 397500, actual_mhz: 397500 }), '397.5 SPS');
  assert.equal(rateSps(12500000), '12500');
  assert.equal(rateSps(undefined), '—');
  assert.equal(rateSps(null), '—');
});
