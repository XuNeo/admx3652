import { expect, test } from '@playwright/test';
import type { State } from '../src/types';

// Frontend-alone replay: a mock produces JSON min/max envelopes from an
// interleaved 12,500 sample/s synthetic ring. No server or instrument involved.
const rate = 12500, windowS = 10, ratePerChannel = rate / 2;
const record = 'replay-fps';
const buttonState: State = { state:'measuring', device:null, baud:921600, config:null, requested_config:null,
  record_id:record, received:125000, committed:125000, quality:{bad_frames:0,gaps:0,missing:0,out_of_order:0,unknown_config:0,app_dropped:0},
  storage:{directory:'mock',free_bytes:1024},control_owner:null,job:null,error:null };

test('12.5k SPS mock replay measures foreground waveform paint cadence', async ({page}, info) => {
  test.setTimeout(25000);
  await page.addInitScript(() => {
    const scope = window as typeof window & { measureScope: (ms: number) => Promise<{ draws: number; ms: number; vsyncs: number }> };
    let version = 0;
    const clear = CanvasRenderingContext2D.prototype.clearRect;
    CanvasRenderingContext2D.prototype.clearRect = function (...args) {
      if (this.canvas.closest('.chart-host')) version++;
      return clear.apply(this,args);
    };
    scope.measureScope = ms => new Promise(resolve => {
      let start = 0, last = version, draws = 0, vsyncs = 0;
      const check = (t: number) => {
        start ||= t; vsyncs++;
        if (version !== last) { draws++; last = version; }
        if (t-start >= ms) resolve({draws,ms:t-start,vsyncs});
        else requestAnimationFrame(check);
      };
      requestAnimationFrame(check);
    });
  });
  await page.route('**/api/**', route => route.fulfill({json: route.request().url().endsWith('/state') ? buttonState : []}));
  const errors: string[] = [];
  page.on('pageerror', error => errors.push(error.message));
  await page.addInitScript(({ratePerChannel, windowS}) => {
    const ringSize = 4 * windowS * ratePerChannel;
    const len = windowS * ratePerChannel;
    const ring = [0,1].map(ch => Float64Array.from({length:ringSize}, (_,i) =>
      ch + Math.sin(i * .00073) * .75 + Math.sin(i * .021) * .008));
    function snapshots(pixels: number, requested: number[]) {
      return Array.from({length: 48}, (_,frame) => {
        const start = 2 * ratePerChannel + Math.floor(frame * ratePerChannel / 30);
        const channels = requested.map(channel => {
          const x: number[] = [], y: number[] = [];
          for (let p = 0; p < pixels; p++) {
            const left = start + Math.floor(p * len / pixels), right = start + Math.floor((p+1) * len / pixels);
            let lo = left, hi = left;
            const data = ring[channel];
            for (let t = left+1; t < right; t++) {
              if (data[t % ringSize] < data[lo % ringSize]) lo = t;
              if (data[t % ringSize] > data[hi % ringSize]) hi = t;
            }
            for (const t of lo === hi ? [lo] : lo < hi ? [lo, hi] : [hi,lo]) {
              x.push((t+channel/2)/ratePerChannel); y.push(data[t % ringSize]);
            }
          }
          return {channel, unit:'V', segments:[{epoch:0,segment:0,x,y}]};
        });
        return JSON.stringify({start:start/ratePerChannel,end:(start+len)/ratePerChannel,channels,complete:true}).slice(1);
      });
    }
    const metrics = { revisions: 0, pixels: 0, outputPoints: 0 };
    Object.assign(window, { replayMetrics: metrics });
    class ReplaySocket {
      static readonly OPEN = 1;
      readyState = 1;
      onmessage: ((event: MessageEvent) => void) | null = null;
      private frames?: string[];
      send(text: string) {
        const q = JSON.parse(text);
        if (!this.frames || q.pixels !== metrics.pixels) {
          this.frames = snapshots(q.pixels,q.channels);
          metrics.pixels = q.pixels; metrics.outputPoints = 4*q.pixels;
        }
        const frame = this.frames[metrics.revisions % this.frames.length];
        const data = `{"revision":${++metrics.revisions},${frame}`;
        queueMicrotask(() => this.onmessage?.(new MessageEvent('message', {data})));
      }
      close() { this.readyState = 3; }
    }
    Object.assign(window, { WebSocket: ReplaySocket });
  }, {ratePerChannel,windowS});
  await page.goto('/');
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  await expect.poll(() => page.evaluate(() => (window as unknown as {replayMetrics:{revisions:number}}).replayMetrics.revisions)).toBeGreaterThanOrEqual(12);
  const { draws, ms, vsyncs, responses, outputPoints, pixels } = await page.evaluate(async () => {
    const replay = window as unknown as {
      replayMetrics: { revisions: number; outputPoints: number; pixels: number };
      measureScope: (ms: number) => Promise<{draws:number; ms:number; vsyncs:number}>;
    };
    const fromRevision = replay.replayMetrics.revisions;
    const result = await replay.measureScope(10000);
    return { ...result, ...replay.replayMetrics, responses: replay.replayMetrics.revisions - fromRevision };
  });
  const fps = draws * 1000 / ms;
  const result = { viewport: info.project.use.viewport, rate, windowS, pixels, outputPoints, draws, ms, vsyncs, responses, fps };
  console.log(`Frontend replay FPS: ${JSON.stringify(result)}`);
  await info.attach('mock-replay-fps', { body: JSON.stringify(result), contentType:'application/json' });
  expect(errors).toEqual([]);
  expect(outputPoints).toBe(4*pixels);
  // Network snapshots remain capped at 30/s; viewport motion follows the
  // display clock instead of equating received replies with rendered frames.
  expect(responses / (ms / 1000)).toBeLessThanOrEqual(30.5);
  expect(draws / vsyncs).toBeGreaterThanOrEqual(.85);
  expect(draws).toBeLessThanOrEqual(vsyncs);
});
