// Read-only integration smoke against a running backend with a supplied synthetic recording.
import { chromium, expect } from '@playwright/test';
import { existsSync } from 'node:fs';

const [baseURL, name, screenshot] = process.argv.slice(2);
if (!baseURL || !name || !screenshot) throw Error('Usage: node tests/live-backend.mjs URL RECORD_NAME SCREENSHOT_PATH');
const chrome = '/opt/google/chrome/chrome';
const browser = await chromium.launch({executablePath: process.env.CHROME_BIN || (existsSync(chrome) ? chrome : undefined)});
try {
  const page = await browser.newPage({viewport:{width:1440,height:1050}});
  const errors = [];
  page.on('pageerror', e => errors.push(e.message));
  await page.goto(`${baseURL}/#history`);
  await expect(page.getByText('设备离线',{exact:true})).toBeVisible();
  await page.getByRole('row').filter({hasText:name}).getByRole('button',{name:'回放'}).click();
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  await expect(page.getByText('CH0 · V（左轴） / CH1 · V（左轴）',{exact:true})).toBeVisible();
  const rect = await page.locator('.u-over').boundingBox();
  expect(rect.width).toBeGreaterThan(500);
  const x = rect.x, w = rect.width, y = rect.y + 82;
  const stats = (transform, roi) => page.waitForResponse(r => {
    if (!r.url().endsWith('/statistics') || !r.ok()) return false;
    const q = r.request().postDataJSON();
    return q.transform.id === transform && (roi ? q.start === roi.start && q.end === roi.end : q.start > 2 && q.end < 18);
  });
  const wave = () => page.waitForResponse(r => r.url().endsWith('/waveform') && r.ok());
  let stat = stats('voltage');
  await page.mouse.move(x+w*.2,y); await page.mouse.down(); await page.mouse.move(x+w*.65,y,{steps:10}); await page.mouse.up();
  const roiResponse = await stat;
  const selection = await roiResponse.json();
  const roi = roiResponse.request().postDataJSON();
  expect(selection.channels).toHaveLength(2);
  expect(selection.channels[0].count).toBeGreaterThan(10000);
  expect(selection.channels[0].std).toBeGreaterThan(0);
  await expect(page.getByText(/^选区：/)).toBeVisible();
  let view = wave();
  stat = stats('current', roi);
  await page.getByLabel('映射', {exact:false}).selectOption('current');
  const wv = await (await view).json(), current = await (await stat).json();
  expect(wv.channels.map(ch => ch.unit)).toEqual(['A','A']);
  expect(current.channels[0].mean).toBeCloseTo(selection.channels[0].mean / 100, 12);
  await expect(page.getByText('CH0 · A（左轴） / CH1 · A（左轴）',{exact:true})).toBeVisible();
  view = wave();
  await page.mouse.move(x+w*.45,y); await page.mouse.wheel(0,-130);
  const zoomed = (await view).request().postDataJSON();
  expect(zoomed.end-zoomed.start).toBeLessThan(20);
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  let requests = 0;
  page.on('request', r => { if (r.url().endsWith('/waveform')) requests++; });
  const canvasBefore = await page.locator('.chart-host canvas').evaluate(c => c.toDataURL());
  await page.keyboard.down('Shift'); await page.mouse.wheel(0,-170); await page.keyboard.up('Shift');
  await expect.poll(() => page.locator('.chart-host canvas').evaluate(c => c.toDataURL())).not.toEqual(canvasBefore);
  expect(requests).toBe(0);
  await page.getByRole('button',{name:'Y 自动'}).click();
  await page.getByRole('heading',{name:'双通道波形'}).scrollIntoViewIfNeeded();
  await page.screenshot({path:screenshot,fullPage:true});
  for (const [label, magic] of [['CSV 全记录', 'sequence,epoch,segment,'], ['SQLite 快照', 'SQLite format 3\0']]) {
    const pending = page.waitForEvent('download');
    await page.getByRole('link', {name:label}).click();
    const download = await pending;
    expect(await download.failure()).toBeNull();
    const stream = await download.createReadStream();
    const first = await new Promise((resolve, reject) => { stream.once('data', resolve); stream.once('error', reject); });
    stream.destroy();
    expect(first.subarray(0, magic.length).toString('utf8')).toBe(magic);
  }
  expect(errors).toEqual([]);
  console.log(`Read-only history integration passed: ${selection.channels.map(ch=>ch.count).join('/')} ROI records; ${zoomed.start}..${zoomed.end} s; ${screenshot}`);
} finally { await browser.close(); }
