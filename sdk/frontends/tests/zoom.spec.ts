import { expect, test, type Page } from '@playwright/test';

// Inspect the real uPlot canvas tick labels, not just whether pixels changed.
async function setup(page: Page, mixed = false) {
  await page.addInitScript(() => {
    const proto = CanvasRenderingContext2D.prototype;
    const original = proto.fillText;
    const clear = proto.clearRect;
    const labels = new WeakMap<HTMLCanvasElement, {text: string; x: number; y: number}[]>();
    proto.clearRect = function (...args) { labels.set(this.canvas, []); return clear.apply(this, args); };
    proto.fillText = function (text, x, y, maxWidth) {
      const list = labels.get(this.canvas) ?? []; list.push({text, x, y}); labels.set(this.canvas, list);
      return maxWidth === undefined ? original.call(this, text, x, y) : original.call(this, text, x, y, maxWidth);
    };
    Object.assign(window, {plotLabels: (canvas: HTMLCanvasElement) => labels.get(canvas) ?? []});
  });
  const frames: {window_s: number}[] = [];
  let revision = 1;
  const wave = (start: number, end: number) => ({ revision: revision++, start, end, complete: true,
    channels: [{channel: 0, unit: 'V', raw: false, segments: [{epoch: 0, segment: 0,
      x: [start, start + (end-start)/2, end - .000001], y: [9.9999972,10,10.0000084]}]},
      ...(mixed ? [{channel:1,unit:'code',raw:true,segments:[{epoch:0,segment:0,
        x:[start,start+(end-start)/2,end-.000001],y:[8388600,8388608,8388615]}]}] : [])] });
  await page.route('**/api/**', route => {
    const path = new URL(route.request().url()).pathname;
    if (path === '/api/state') return route.fulfill({json: {state: 'measuring', record_id: 'a'.repeat(32),
      received: 100, committed: 100, quality: {}, jobs: [], storage: {directory:'/tmp/mock',free_bytes:1e9}, baud: 921600,
      config: {rate_mhz: 5000, channels: 1, running: true, raw: false}}});
    if (path.endsWith('/waveform')) { const r = route.request().postDataJSON(); return route.fulfill({json: wave(r.start,r.end)}); }
    if (path.endsWith('/statistics')) return route.fulfill({json: {revision: 1, channels: []}});
    return route.fulfill({json: []});
  });
  await page.routeWebSocket('**/api/live', ws => ws.onMessage(data => {
    const req = JSON.parse(String(data)); frames.push(req);
    ws.send(JSON.stringify(wave(20-req.window_s,20)));
  }));
  await page.goto('/');
  await expect.poll(() => frames.length).toBeGreaterThan(2);
  return frames;
}
async function yTicks(page: Page, right = false) {
  return page.locator('.u-wrap canvas').evaluate((canvas, right) => {
    const list = (window as unknown as {plotLabels: (canvas: HTMLCanvasElement) => {text:string;x:number;y:number}[]}).plotLabels(canvas as HTMLCanvasElement);
    return list.filter(p => (right ? p.x > (canvas as HTMLCanvasElement).width - 84 * devicePixelRatio : p.x < 89 * devicePixelRatio) && /^[-+\d.]+(?:e[-+]?\d+)?$/.test(p.text)).map(p => Number(p.text));
  }, right);
}

test('Shift wheel changes microvolt Y ticks and keeps the scale through live frames', async ({page}) => {
  const frames = await setup(page);
  await page.getByRole('button', {name:'冻结视图'}).click();
  const before = await yTicks(page);
  expect(before.length).toBeGreaterThan(2);
  const plot = page.locator('.u-over'); const box = (await plot.boundingBox())!;
  await page.mouse.move(box.x+box.width/2,box.y+box.height/2);
  await page.keyboard.down('Shift'); await page.mouse.wheel(0,-240); await page.keyboard.up('Shift');
  await expect.poll(() => yTicks(page)).not.toEqual(before);
  const after = await yTicks(page);
  expect(Math.max(...after)-Math.min(...after)).toBeLessThan(Math.max(...before)-Math.min(...before));
  await page.getByRole('button',{name:'跟随',exact:true}).click();
  const count = frames.length; await expect.poll(() => frames.length).toBeGreaterThan(count+3);
  expect(await yTicks(page)).toEqual(after);
  await page.getByRole('button',{name:'Y 自动',exact:true}).click();
  await expect.poll(() => yTicks(page)).toEqual(before);
});

test('time zoom preserves follow and the chosen span survives freeze and follow', async ({page}) => {
  const frames = await setup(page);
  const plot = page.locator('.u-over'); const box = (await plot.boundingBox())!;
  await page.mouse.move(box.x+box.width/2,box.y+box.height/2);
  await page.mouse.wheel(0,-240);
  await expect(page.getByRole('button',{name:'跟随',exact:true})).toHaveAttribute('aria-pressed','true');
  await expect.poll(() => frames.at(-1)!.window_s).toBeLessThan(10);
  const span = frames.at(-1)!.window_s;
  await page.getByRole('button',{name:'冻结视图'}).click();
  await page.mouse.move(box.x+box.width/2,box.y+box.height/2);
  await page.mouse.wheel(0,-240);
  await expect.poll(async () => +(await page.getByLabel('结束 / s').inputValue()) - +(await page.getByLabel('起始 / s').inputValue())).toBeLessThan(span * .9);
  const freezeSpan = await page.getByLabel('结束 / s').inputValue().then(async end => +end - +(await page.getByLabel('起始 / s').inputValue()));
  expect(freezeSpan).toBeLessThan(span);
  await page.getByRole('button',{name:'跟随',exact:true}).click();
  await expect.poll(() => frames.at(-1)!.window_s).toBeCloseTo(freezeSpan,6);
});

test('Shift wheel on the visible Y axis zooms during live acquisition', async ({page}) => {
  const frames = await setup(page);
  const before = await yTicks(page);
  expect(before.length).toBeGreaterThan(2);
  const box = (await page.locator('.u-over').boundingBox())!;
  await page.mouse.move(box.x-35,box.y+box.height/2);
  await page.keyboard.down('Shift'); await page.mouse.wheel(0,-240); await page.keyboard.up('Shift');
  await expect.poll(() => yTicks(page)).not.toEqual(before);
  const after = await yTicks(page);
  expect(Math.max(...after)-Math.min(...after)).toBeLessThan(Math.max(...before)-Math.min(...before));
  const count = frames.length; await expect.poll(() => frames.length).toBeGreaterThan(count+3);
  expect(await yTicks(page)).toEqual(after);
  await expect(page.getByRole('button',{name:'跟随',exact:true})).toHaveAttribute('aria-pressed','true');
  expect(frames.at(-1)!.window_s).toBe(10);
});


test('Shift horizontal wheel keeps both voltage and RAW scales until automatic reset', async ({page}) => {
  await setup(page, true);
  const left = await yTicks(page), right = await yTicks(page, true);
  expect(left.length).toBeGreaterThan(2); expect(right.length).toBeGreaterThan(2);
  // Some platforms turn Shift+wheel into deltaX instead of deltaY.
  await page.locator('.u-over').dispatchEvent('wheel', {shiftKey:true, deltaX:-180, deltaY:0, bubbles:true});
  await expect.poll(() => yTicks(page)).not.toEqual(left);
  await expect.poll(() => yTicks(page,true)).not.toEqual(right);
  const zoomedLeft = await yTicks(page), zoomedRight = await yTicks(page,true);
  await page.setViewportSize({width:1280,height:900});
  expect(await yTicks(page)).toEqual(zoomedLeft);
  expect(await yTicks(page,true)).toEqual(zoomedRight);
  await page.getByRole('button',{name:'Y 自动',exact:true}).click();
  await expect.poll(() => yTicks(page)).toEqual(left);
  await expect.poll(() => yTicks(page,true)).toEqual(right);
});


test('an explicit follow window selected while frozen is honored', async ({page}) => {
  const frames = await setup(page);
  await page.getByRole('button',{name:'冻结视图'}).click();
  await page.getByLabel('跟随窗口').selectOption('30');
  await page.getByRole('button',{name:'跟随',exact:true}).click();
  await expect.poll(() => frames.at(-1)!.window_s).toBe(30);
  await page.getByRole('button',{name:'冻结视图'}).click();
  await page.getByText('显示与范围设置',{exact:true}).click();
  await page.getByLabel('起始 / s').fill('5');
  await page.getByLabel('结束 / s').fill('12');
  await page.getByRole('button',{name:'定位',exact:true}).click();
  await page.getByRole('button',{name:'跟随',exact:true}).click();
  await expect.poll(() => frames.at(-1)!.window_s).toBe(7);
});
