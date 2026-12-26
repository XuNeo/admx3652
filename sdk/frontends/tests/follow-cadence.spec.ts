import { expect, test } from '@playwright/test';

// A real canvas with a bursty network: distinguish movement from repainting
// the same snapshot 30 times per second. No instrument or disk writer is used.
test('batched live snapshots scroll between replies, stop at known data and freeze exactly', async ({page}) => {
  await page.addInitScript(() => {
    const original = CanvasRenderingContext2D.prototype.fillText;
    const clear = CanvasRenderingContext2D.prototype.clearRect;
    const labels = new WeakMap<HTMLCanvasElement, {text: string; x: number; y: number}[]>();
    CanvasRenderingContext2D.prototype.clearRect = function (...args) {
      labels.set(this.canvas, []); return clear.apply(this, args);
    };
    CanvasRenderingContext2D.prototype.fillText = function (text, x, y, maxWidth) {
      const list = labels.get(this.canvas) ?? [];
      list.push({text, x, y}); labels.set(this.canvas, list);
      return maxWidth === undefined ? original.call(this, text, x, y) : original.call(this, text, x, y, maxWidth);
    };
    const state = { end: 20, revision: 1 };
    class Socket {
      static OPEN = 1; readyState = 1;
      onmessage: ((event: MessageEvent) => void) | null = null;
      send(text: string) {
        const q = JSON.parse(text);
        const start = state.end - q.window_s;
        const x = Array.from({length: 101}, (_,i) => start + i * q.window_s / 101);
        queueMicrotask(() => this.onmessage?.(new MessageEvent('message', {data: JSON.stringify({
          start, end: state.end, revision: state.revision, complete: true,
          channels: [{channel: 0, unit: 'V', segments: [{epoch: 0, segment: 0, x, y: x.map(t => Math.sin(t))}]}],
        })})));
      }
      close() { this.readyState = 3; }
    }
    Object.assign(window, { WebSocket: Socket, burst: state, axisPosition: () => {
      const canvas = document.querySelector<HTMLCanvasElement>('.chart-host canvas');
      if (!canvas) return null;
      const plot = document.querySelector<HTMLElement>('.u-over')!;
      const ticks = (labels.get(canvas) ?? []).filter(p => p.y > plot.offsetHeight * devicePixelRatio && /^\d+(\.\d+)?$/.test(p.text));
      if (ticks.length < 2) return null;
      const [a,b] = ticks;
      const perPixel = (Number(b.text)-Number(a.text))/(b.x-a.x);
      return Number(a.text) + (plot.offsetLeft * devicePixelRatio-a.x) * perPixel;
    }});
  });
  await page.route('**/api/**', route => {
    const path = new URL(route.request().url()).pathname;
    if (path === '/api/state') return route.fulfill({json: {state:'measuring',record_id:'burst',quality:{},
      received:1,committed:1,storage:{directory:'mock',free_bytes:1e9}}});
    if (path.endsWith('/waveform')) {
      const r = route.request().postDataJSON();
      return route.fulfill({json:{...r,revision:3,channels:[],complete:true}});
    }
    return route.fulfill({json:[]});
  });
  await page.goto('/');
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  const result = await page.evaluate(async () => {
    const w = window as unknown as {burst:{end:number;revision:number};axisPosition:()=>number|null};
    await new Promise(resolve => setTimeout(resolve,250));
    w.burst.end += .25; w.burst.revision++;
    const positions: number[] = [];
    await new Promise<void>(resolve => {
      const from = performance.now();
      const frame = () => {
        const p = w.axisPosition(); if (p != null) positions.push(p);
        if (performance.now()-from < 600) requestAnimationFrame(frame); else resolve();
      };
      requestAnimationFrame(frame);
    });
    return positions;
  });
  const unique = new Set(result.map(x => x.toFixed(4)));
  console.log(`Batched UI: ${unique.size} distinct positions; ${result[0]} -> ${result.at(-1)}`);
  expect(unique.size).toBeGreaterThan(6);
  // Labels are rounded to canvas pixels: allow one pixel, not extra time.
  expect(Math.max(...result)).toBeLessThanOrEqual(10.26);
  expect(result.slice(-6).every(x => Math.abs(x - result.at(-1)!) < .001)).toBe(true);
  expect(result.at(-1)!).toBeCloseTo(10.25,2);
  // Freeze while the next scroll is still running, not after it has settled.
  await page.evaluate(() => {
    const w = window as unknown as {burst:{end:number;revision:number}};
    w.burst.end += .25; w.burst.revision++;
  });
  await page.waitForTimeout(70);
  await page.getByRole('button',{name:'冻结视图',exact:true}).click();
  const start = await page.getByLabel('起始 / s').inputValue();
  expect(+start).toBeLessThan(10.5);
  const axis = await page.evaluate(() => (window as unknown as {axisPosition:()=>number}).axisPosition());
  await page.evaluate(() => { (window as unknown as {burst:{end:number;revision:number}}).burst.end += 1; });
  await page.waitForTimeout(300);
  expect(await page.getByLabel('起始 / s').inputValue()).toBe(start);
  expect(await page.evaluate(() => (window as unknown as {axisPosition:()=>number}).axisPosition())).toBeCloseTo(axis,3);
});
