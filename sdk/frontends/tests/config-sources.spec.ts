import { expect, test, type Page } from '@playwright/test';
import type { ConfigInput, State } from '../src/types';

// SDK cli.py _CHANNEL_NAMES and device wire enum dvm_channel, in mask-bit order.
const names = ['CH0', 'CH1', 'AZ0', 'AZ1', 'PC0', 'PC1', 'REF0', 'REF1', 'DAC0', 'DAC1', 'GND0', 'GND1'];
const defaults: ConfigInput = {
  channels: 3, rate_mhz: 100000, ch0_gain: 'auto', ch1_gain: 'auto',
  auto_zero: true, pre_charge: true, dac_code: 128, raw: false,
};

async function instrument(page: Page, requestedMask = 3, actualMask = requestedMask) {
  const state: State = {
    state: 'idle', device: '/dev/mock', baud: 921600, record_id: null,
    requested_config: { ...defaults, channels: requestedMask },
    config: { ...defaults, channels: actualMask, rate_mhz: 99700, period_ns: 10030090,
      generation: 1, running: false, ch0_auto_gain: true, ch1_auto_gain: true, ch0_gain: 0, ch1_gain: 0 },
    received: 0, committed: 0,
    quality: { bad_frames: 0, gaps: 0, missing: 0, out_of_order: 0, unknown_config: 0, app_dropped: 0 },
    storage: { directory: '/mock/recordings', free_bytes: 1024000000 },
    control_owner: null, job: null, error: null,
  };
  const sent: ConfigInput[] = [], errors: string[] = [];
  page.on('pageerror', e => errors.push(e.message));
  await page.route('**/api/**', async route => {
    const req = route.request(), path = new URL(req.url()).pathname;
    if (path === '/api/rates') return route.fulfill({ json: [{ request_mhz: 100000, actual_mhz: 100000 }] });
    if (path === '/api/state') return route.fulfill({ json: state });
    if (path === '/api/control') {
      state.control_owner = req.postDataJSON().client_id;
      return route.fulfill({ json: { control_owner: state.control_owner } });
    }
    if (path === '/api/actions') {
      const data = req.postDataJSON();
      expect(data.action).toBe('configure');
      expect(req.headers()['x-dvm-client']).toBe(state.control_owner);
      expect(data.request_id).toMatch(/^[a-f0-9-]{36}$/);
      sent.push(data.config);
      state.requested_config = data.config;
      state.config!.channels = data.config.channels;
      return route.fulfill({ json: { id: data.request_id, kind: 'configure', status: 'succeeded',
        stage: 'complete', elapsed_s: 0, result: null, error: null, saved: null } });
    }
    return route.fulfill({ status: 404, json: { detail: 'Unexpected mock API request' } });
  });
  await page.goto('/#config');
  await expect(page.getByRole('heading', { name: '采集配置', exact: true })).toBeVisible();
  await page.getByRole('button', { name: '申请控制权' }).click();
  return { sent, errors };
}

test('configuration distinguishes two physical inputs from ten internal sources', async ({ page }) => {
  const m = await instrument(page);
  await expect(page.getByRole('checkbox', { name: /^CH(?:[2-9]|10|11)$/ })).toHaveCount(0);
  const physical = page.getByRole('group', { name: '物理输入', exact: true });
  const internal = page.getByRole('group', { name: '内部源', exact: true });
  await expect(physical.getByRole('checkbox')).toHaveCount(2);
  await expect(internal.getByRole('checkbox')).toHaveCount(10);
  for (const name of names) {
    const group = name.startsWith('CH') ? physical : internal;
    await expect(group.getByRole('checkbox', { name, exact: true })).toBeVisible();
  }
  await expect(internal).toContainText('参考地');
  await expect(internal).toContainText('REF_GND');
  await expect(page.getByRole('checkbox', { name: 'CH0', exact: true })).toBeChecked();
  await expect(page.getByRole('checkbox', { name: 'CH1', exact: true })).toBeChecked();
  expect(m.sent).toEqual([]);
  expect(m.errors).toEqual([]);
});

test('each internal source preserves the SDK bit and accepts internal-only masks', async ({ page }) => {
  const m = await instrument(page);
  const submit = page.getByRole('button', { name: '提交完整配置' });
  for (let bit = 2; bit < names.length; bit++) {
    const input = page.getByRole('checkbox', { name: names[bit], exact: true });
    await input.check();
    await submit.click();
    await expect.poll(() => m.sent.length).toBe(bit - 1);
    expect(m.sent.at(-1)).toEqual({ ...defaults, channels: 3 | (1 << bit) });
    await input.uncheck();
  }
  await page.getByRole('checkbox', { name: 'CH0', exact: true }).uncheck();
  await page.getByRole('checkbox', { name: 'CH1', exact: true }).uncheck();
  await expect(submit).toBeDisabled(); // The existing zero-mask validation is unchanged.
  await page.getByRole('checkbox', { name: 'AZ0', exact: true }).check();
  await submit.click();
  await expect.poll(() => m.sent.length).toBe(11);
  expect(m.sent.at(-1)).toEqual({ ...defaults, channels: 4 });
  expect(m.errors).toEqual([]);
});

test('requested and effective snapshots show source names without losing the numeric mask', async ({ page }) => {
  const m = await instrument(page, 0x885, 0x51a);
  const sourceRow = page.getByRole('row').filter({ has: page.getByRole('rowheader', { name: '采集源', exact: true }) });
  await expect(sourceRow.getByRole('cell').nth(0)).toHaveText('CH0、AZ0、REF1、GND1');
  await expect(sourceRow.getByRole('cell').nth(1)).toHaveText('CH1、AZ1、PC0、DAC0、GND0');
  const maskRow = page.getByRole('row').filter({ has: page.getByRole('rowheader', { name: '通道掩码', exact: true }) });
  await expect(maskRow.getByRole('cell').nth(0)).toHaveText('0x885');
  await expect(maskRow.getByRole('cell').nth(1)).toHaveText('0x51A');
  await page.getByRole('checkbox', { name: 'AZ0', exact: true }).uncheck();
  await page.getByRole('button', { name: '提交完整配置' }).click();
  await expect.poll(() => m.sent.length).toBe(1);
  expect(m.sent[0].channels).toBe(0x881); // Unrelated source bits stay intact.
  expect(m.errors).toEqual([]);
});
