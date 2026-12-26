import { expect, test, type Page } from '@playwright/test';
import type { Job, State, View } from '../src/types';

const id = 'a'.repeat(32);
const requested = { channels: 3, rate_mhz: 100000, ch0_gain: 'x1', ch1_gain: 'auto', auto_zero: true, pre_charge: true, dac_code: 128, raw: false } as const;
const base: State = {
  state: 'idle', device: '/dev/mock', baud: 921600, requested_config: requested, config: { ...requested, rate_mhz: 99700,
    ch0_gain: 0, ch1_gain: 2, ch0_auto_gain: false, ch1_auto_gain: true, generation: 5, running: true, period_ns: 10030090 },
  record_id: null, received: 0, committed: 0, quality: { bad_frames:0,gaps:0,missing:0,out_of_order:0,unknown_config:0,app_dropped:0 },
  storage: { directory: '/mock/recordings', free_bytes: 1024000000 }, control_owner: null, job: null, error: null,
};
const calibration = { external: [{ channel: 0, gain: 0, zero_ready: true, valid: true, zero_code: 100, reference_code: 2100,
  reference_uv: 2000000, az_code: 102, points: [{slot: 0,code: 700,uv: 600123}] }], self: [{ channel: 0, rate_mhz: 59920, valid: true, fp: 413, points: [[100*256,101*256],[200*256,199*256]] }], rates: [[59920,59920]], updated_ns: 1000000000, error: null };
const record = { id, name: '离线历史样本', created_ns: 1000000000, bytes: 8192, records: 100, status: 'complete' };
const completed = (id: string, kind: string, saved: boolean | null = null): Job => ({ id, kind, status: 'succeeded', elapsed_s: 2, result: null, saved, stage: 'complete', error: null });

function wave(view: View, revision = 15) {
  const t = (view.end - view.start) / 8;
  const channels = view.channels.map(channel => ({ channel, raw: false, unit: view.transform.id === 'current' ? view.transform.unit || 'A' : 'V', segments: [
    { epoch: 1, segment: 1, x: [view.start + t, view.start + 2*t], y: [-.03, .02] },
    { epoch: 2, segment: 2, x: [view.start + 6*t], y: [.03] },
  ] }));
  return { revision, start: view.start, end: view.end, channels: [...channels,
    ...(view.channels.includes(0) ? [{ channel:0, raw:true, unit:'code', segments:[{epoch:1,segment:1,x:[view.start+t, view.start+3*t],y:[123456,125000]}] }] : [])], complete: false };
}

async function mock(page: Page, override: Partial<State> = {}, auth = false) {
  let state = { ...structuredClone(base), ...override };
  let authenticated = !auth;
  const posts: { path: string; body: Record<string, unknown>; client?: string }[] = [];
  const queries: View[] = [];
  const statQueries: View[] = [];
  const jobs = new Map<string, Job>();
  let records = [record];
  let nextMutation: 'lose' | 'lose-before-admit' | null = null;
  let nextWaveRevision = 15;
  let nextWaveDelay = 0;
  const failures: string[] = [];
  page.on('pageerror', e => failures.push(e.message));
  await page.route('**/api/**', async route => {
    const req = route.request(), path = new URL(req.url()).pathname;
    const json = (data: unknown, status = 200) => route.fulfill({ status, json: data });
    if (path === '/api/login') { authenticated = req.postDataJSON().token === 'mock-login'; return json({}, authenticated ? 200 : 401); }
    if (!authenticated) return json({ detail: 'authentication required' }, 401);
    if (path === '/api/state') return json(state);
    if (path === '/api/control') {
      const body = req.postDataJSON(); posts.push({path,body});
      if (state.control_owner && !body.takeover) return json({ detail: 'owned' }, 409);
      state = { ...state, control_owner: body.client_id }; return json({control_owner: body.client_id});
    }
    if (path.endsWith('/stop-after-current')) { posts.push({ path, body: req.postDataJSON(), client: req.headers()['x-dvm-client'] }); return json({}); }
    if (path.startsWith('/api/jobs/')) {
      const job = jobs.get(path.split('/').at(-1)!);
      return json(job ?? { detail: 'unknown job' }, job ? 200 : 404);
    }
    if (path === '/api/rates') return json([{ request_mhz: 50000, actual_mhz: 49960 }, { request_mhz: 59920, actual_mhz: 59920 }, { request_mhz: 100000, actual_mhz: 100000 }]);
    if (path === '/api/calibration' && req.method() === 'GET') return json(calibration);
    if (path === '/api/actions' || path === '/api/calibration' || req.method() === 'DELETE') {
      const body = req.postDataJSON(), key = body.request_id;
      posts.push({ path, body, client: req.headers()['x-dvm-client'] });
      if (nextMutation === 'lose-before-admit') { nextMutation = null; return route.abort(); }
      if (jobs.has(key)) return json(jobs.get(key));
      const result = completed(key, req.method() === 'DELETE' ? 'delete_record' : path === '/api/calibration' ? 'calibration' : body.action);
      const isDelete = req.method() === 'DELETE';
      const allRates = body.action === 'self' && body.all_rates;
      jobs.set(key, (isDelete || allRates) ? { ...result, status: 'running', stage: allRates ? 'Self-calibration 1/10: ch0' : 'deleting' } : result);
      if (isDelete) setTimeout(() => { records = []; jobs.set(key,result); }, 1000);
      if (nextMutation === 'lose') { nextMutation = null; return route.abort(); }
      return json(jobs.get(key));
    }
    if (path === '/api/records') return json(records);
    if (path === `/api/records/${id}`) return json({ ...record, display_end: 20, segments: [{ segment: 1, start: 0, end: 20 }], epochs: [{ epoch: 0 }] });
    if (path.endsWith('/waveform')) {
      const view = req.postDataJSON() as View; queries.push(view);
      const rev = nextWaveRevision;
      if (nextWaveDelay) { const delay = nextWaveDelay; nextWaveDelay = 0; await new Promise(r => setTimeout(r,delay)); }
      return json(wave(view, rev));
    }
    if (path.endsWith('/statistics')) {
      const view = req.postDataJSON() as View; statQueries.push(view);
      return json({ revision: 15, channels: view.channels.map(channel => ({ channel, unit: 'V', count: 103, min:-.05,max:.05,mean:.001,std:.01,rms:.011,span_s:9,segments:2,gaps:1,complete:false })) });
    }
    if (path === '/api/extensions') return json([{ id:'installed',version:'2.3',name:'测试扩展',unit:'test',parameters:{ factor: {type:'number', required:true,default:2}} }]);
    if (path.endsWith('/csv') || path.endsWith('/download')) return route.fulfill({ body: 'test', headers: {'content-disposition': 'attachment; filename="record.dat"'} });
    return json({ detail: 'mock: missing route' }, 404);
  });
  return { posts, queries, statQueries, failures, lose: (before: boolean) => { nextMutation = before ? 'lose-before-admit' : 'lose'; },
    revision: (r: number, d: number) => { nextWaveRevision = r; nextWaveDelay = d; } };
}

const claim = (page: Page) => page.getByRole('button', { name: '申请控制权' }).click();

test('cookie login, confirmed takeover, requested/effective split and full config', async ({ page }) => {
  const m = await mock(page, {control_owner:'other'}, true);
  await page.goto('/');
  await page.getByLabel('访问令牌').fill('mock-login');
  await page.getByRole('button', {name:'登录',exact:true}).click();
  await expect(page.getByText('设备正在输出但未录制。', {exact:false})).toBeVisible();
  page.once('dialog', dialog => dialog.dismiss());
  await page.getByRole('button', {name:'接管控制权'}).click();
  expect(m.posts).toHaveLength(0);
  page.once('dialog', dialog => dialog.accept());
  await page.getByRole('button', {name:'接管控制权'}).click();
  await page.getByRole('link', {name:/配置/}).click();
  await expect(page.getByText('99.7', {exact:true})).toBeVisible();
  await expect(page.getByLabel('请求采样率')).toHaveValue('100000');
  await page.getByLabel('请求采样率').selectOption('59920');
  await page.getByLabel('自动归零').uncheck();
  await expect(page.getByLabel('预充电')).toBeDisabled();
  await page.getByRole('button', {name:'提交完整配置'}).click();
  await page.locator('.operation-history > summary').click();
  await expect(page.getByLabel('任务状态')).toContainText('成功');
  expect(m.posts[0].body.takeover).toBe(true);
  expect(m.posts[1].client).toBe(m.posts[0].body.client_id);
  expect(m.posts[1].body.config).toEqual({...requested,rate_mhz:59920,auto_zero:false,pre_charge:false});
  expect(m.posts[1].body.request_id).toMatch(/^[\da-f-]{36}$/);
  expect(m.failures).toEqual([]);
});

test('lost reply and reload preserve operation path, body and ID; 404 never generates another ID', async ({page}) => {
  const m = await mock(page);
  await page.goto('/#config'); await claim(page);
  m.lose(true);
  await page.getByRole('button', {name:'提交完整配置'}).click();
  await expect(page.getByText('操作结果未知')).toBeVisible();
  const first = m.posts.find(p => p.path === '/api/actions')!;
  const data = await page.evaluate(() => JSON.parse(sessionStorage.getItem('dvm.pending-mutation')!));
  expect(data.id).toBe(first.body.request_id);
  expect(data.path).toBe(first.path);
  expect(data.body.config).toEqual(requested);
  await page.reload();
  await expect(page.getByText('未查到任务不表示未执行。', {exact:false})).toBeVisible();
  await expect(page.getByRole('button', {name:'提交完整配置'})).toBeDisabled();
  expect(m.posts.filter(p => p.path === '/api/actions')).toHaveLength(1);
  await page.getByRole('button', {name:'用原请求 ID 重试'}).click();
  await page.locator('.operation-history > summary').click();
  await expect(page.getByLabel('任务状态')).toContainText('成功');
  expect(m.posts.filter(p => p.path === '/api/actions')).toEqual([first,first]);
  m.lose(false);
  await page.getByRole('button', {name:'提交完整配置'}).click();
  await expect.poll(() => m.posts.filter(p => p.path === '/api/actions').length).toBe(3);
  await expect(page.getByRole('button', {name:'提交完整配置'})).toBeEnabled();
  expect(m.posts.at(-1)?.body.request_id).not.toBe(first.body.request_id);
  await expect.poll(() => page.evaluate(() => sessionStorage.getItem('dvm.pending-mutation'))).toBeNull();
  expect(m.failures).toEqual([]);
});

test('offline instrument history: viewport, resize ROI, separate channels, current units, downloads and async deletion', async ({ page }) => {
  const m = await mock(page, {state:'offline',device:null,config:null});
  await page.goto('/#history');
  await expect(page.getByText('设备离线')).toBeVisible();
  await claim(page);
  await page.getByRole('button', {name:'回放',exact:true}).click();
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  await expect(page.getByText(/CH0 · V（左轴）.*CH0 · code（右轴，虚线）/)).toBeVisible();
  await expect(page.getByRole('cell', {name:'103',exact:true}).first()).toBeVisible();
  expect(m.queries[0]).toMatchObject({start:0,end:20,channels:[0,1]});
  const rect = await page.locator('.u-over').boundingBox();
  const x = rect!.x, y = rect!.y + 90, w = rect!.width;
  await page.mouse.move(x+w*.2,y); await page.mouse.down(); await page.mouse.move(x+w*.55,y,{steps:8}); await page.mouse.up();
  await expect(page.getByText(/^选区：/)).toBeVisible();
  const previous = m.statQueries.length;
  await page.mouse.move(x+w*.55,y); await page.mouse.down(); await page.mouse.move(x+w*.7,y,{steps:8}); await page.mouse.up();
  await expect.poll(() => m.statQueries.length).toBeGreaterThan(previous);
  expect(m.statQueries.at(-1)?.end).toBeCloseTo(14,0);
  await page.getByRole('button', {name:'CH1',exact:true}).click();
  await expect.poll(() => m.queries.at(-1)?.channels).toEqual([0]);
  await page.getByText('显示与范围设置',{exact:true}).click();
  await page.getByLabel('映射', {exact:false}).selectOption('current');
  await page.getByLabel('R / ohm').fill('47');
  await page.getByLabel('电流倍率').fill('1000');
  await page.getByLabel('单位标签').fill('mA');
  await expect.poll(() => m.queries.at(-1)?.transform).toEqual({ id:'current', parameters:{resistance_ohm:47,output_scale:1000}, unit:'mA' });
  await page.getByLabel('映射').selectOption('installed');
  await page.getByLabel('单位标签').fill('custom');
  await expect.poll(() => m.queries.at(-1)?.transform).toEqual({ id:'installed', version:'2.3', parameters:{factor:2}, unit:'custom' });
  const download = page.waitForEvent('download');
  await page.getByRole('link', {name:'CSV 全记录'}).click();
  expect(new URL((await download).url()).pathname).toBe(`/api/records/${id}/csv`);
  await expect(page.getByRole('link',{name:'SQLite 快照'})).toHaveAttribute('href', `/api/records/${id}/download`);
  page.once('dialog', dialog => dialog.dismiss()); await page.getByRole('button',{name:'删除',exact:true}).click();
  expect(m.posts.filter(p => p.path.includes('/records/'))).toHaveLength(0);
  page.once('dialog', dialog => dialog.accept()); await page.getByRole('button',{name:'删除',exact:true}).click();
  await expect(page.getByLabel('任务状态')).toContainText('执行中');
  await expect(page.getByText('记录库为空。')).toBeVisible();
  expect(m.failures).toEqual([]);
});

test('live pull is paced, freeze does not mutate acquisition, old revisions are discarded', async ({ page }) => {
  const m = await mock(page, {state:'measuring',record_id:id, config:{...base.config!,running:true}});
  let outstanding = false, messages = 0;
  const stalls: string[] = [];
  await page.routeWebSocket('**/api/live', ws => ws.onMessage(data => {
    if (outstanding) stalls.push('overlapping requests');
    const req = JSON.parse(String(data)); messages++;
    if (req.type !== 'view' || !req.follow || req.window_s !== 10) stalls.push('invalid message');
    outstanding = true;
    setTimeout(() => { outstanding = false; try { ws.send(JSON.stringify(wave({ ...req, start: 7, end: 17 }))); } catch { /* closed on freeze */ } }, 90);
  }));
  await page.goto('/');
  await expect.poll(() => messages).toBeGreaterThanOrEqual(3);
  await page.getByRole('button',{name:'冻结视图'}).click();
  await expect.poll(() => m.queries.at(-1)).toMatchObject({start:7,end:17});
  await expect(page.getByText('采集中',{exact:true})).toBeVisible();
  expect(m.posts).toEqual([]);
  expect(stalls).toEqual([]);
  await page.getByText('显示与范围设置',{exact:true}).click();
  m.revision(4, 0);
  await page.getByRole('button',{name:'查询当前范围'}).click();
  await expect(page.getByText('已丢弃旧版本的波形')).toBeVisible();
  const rect = (await page.locator('.u-over').boundingBox())!;
  await page.mouse.move(rect.x+rect.width*.3, rect.y+50);
  const q = m.queries.length;
  await page.keyboard.down('Shift'); await page.mouse.wheel(0,-150); await page.keyboard.up('Shift');
  // Use the scope's next manual query as a barrier: Shift+wheel did not issue a second viewport request.
  await page.getByRole('button',{name:'查询当前范围'}).click();
  await expect.poll(() => m.queries.length).toBe(q+1);
  await page.mouse.move(rect.x+rect.width*.3, rect.y+50); await page.mouse.wheel(0,-150);
  await expect.poll(() => m.queries.at(-1)!.end - m.queries.at(-1)!.start).toBeLessThan(10);
  const v = m.queries.at(-1)!;
  expect(v.start + .3 * (v.end - v.start)).toBeCloseTo(10,1);
  expect(m.failures).toEqual([]);
});

test('calibration overview uses readback only; multi-rate workflow supports stopping after the current rate', async ({ page }) => {
  const m = await mock(page);
  await page.goto('/#calibration');
  await expect(page.getByText('有效 · 1 点')).toBeVisible();
  await expect(page.getByRole('img',{name:'外校准传递曲线 · 分段线性'})).toBeVisible();
  await expect(page.getByRole('img',{name:'自校准 · 高速码到低速码'})).toBeVisible();
  expect(m.posts).toEqual([]);
  await claim(page);
  await page.getByLabel('全部速率', {exact:true}).check();
  await page.getByRole('button',{name:'执行自校准'}).click();
  await expect(page.getByText('保存：未知')).toBeVisible();
  await page.getByRole('button',{name:'当前频点完成后停止'}).click();
  await expect(page.getByRole('button',{name:'已请求在当前频点后停止'})).toBeDisabled();
  expect(m.posts[1].body).toMatchObject({action:'self',all_rates:true,channel:0});
  expect(m.posts[1].body).not.toHaveProperty('rate_mhz');
  expect(m.posts[2].path).toBe(`/api/jobs/${m.posts[1].body.request_id}/stop-after-current`);
  expect(m.posts[2].client).toBe(m.posts[1].client);
  expect(m.failures).toEqual([]);
});

test('changes coalesce while a waveform is in flight; transport loss is visible', async ({ page }) => {
  const m = await mock(page, {state:'offline',device:null,config:null});
  await page.goto('/#history');
  await page.getByRole('button', {name:'回放',exact:true}).click();
  await expect(page.getByText('已更新', {exact:true})).toBeVisible();
  const n = m.queries.length;
  await page.getByText('显示与范围设置',{exact:true}).click();
  m.revision(15, 500);
  await page.getByRole('button', {name:'查询当前范围'}).click();
  await expect.poll(() => m.queries.length).toBe(n + 1);
  await page.getByLabel('起始 / s').fill('4');
  await page.getByRole('button', {name:'定位',exact:true}).click();
  await page.getByLabel('起始 / s').fill('6');
  await page.getByRole('button', {name:'定位',exact:true}).click();
  expect(m.queries).toHaveLength(n + 1);
  await expect.poll(() => m.queries.length).toBe(n + 2);
  expect(m.queries.at(-1)?.start).toBe(6);
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  await page.route('**/api/state', route => route.abort());
  await expect(page.getByText('服务断开',{exact:true})).toBeVisible();
  await expect(page.getByText(/^服务连接中断/)).toBeVisible();
  expect(m.failures).toEqual([]);
});

test('scope uses a right axis only for mixed domains and labels envelope readouts', async ({page}) => {
  const m = await mock(page, {state:'measuring',record_id:id});
  let domain: 'voltage' | 'mixed' | 'raw' = 'voltage';
  await page.routeWebSocket('**/api/live', ws => ws.onMessage(data => {
    const req = JSON.parse(String(data));
    const response = wave({ ...req, start: 7, end: 17 });
    // A committed domain change increments the server recording revision.
    response.revision = { voltage: 1, mixed: 2, raw: 3 }[domain];
    if (domain !== 'mixed') response.channels = response.channels.filter(ch => ch.raw === (domain === 'raw'));
    ws.send(JSON.stringify(response));
  }));
  await page.goto('/');
  const readout = page.getByLabel('通道读数');
  await expect(readout.getByRole('heading',{name:'包络末点'})).toBeVisible();
  await expect(readout.getByLabel('CH0 读数')).toContainText('0.03V');
  await expect(readout.getByLabel('CH1 读数')).toContainText('记录时间 14.5 s');
  await expect(readout.getByText('旧响应未提供真实末样本',{exact:false})).toContainText('不代表最后采集样本');
  await expect(readout.getByText('界面更新：',{exact:false})).toHaveText(/界面更新：\d{2}:\d{2}:\d{2}/);
  const width = () => page.locator('.u-over').evaluate(el => el.clientWidth);
  const single = await width();
  domain = 'mixed';
  await expect(page.getByText('右轴，虚线',{exact:false})).toBeVisible();
  await expect.poll(width).toBeLessThan(single - 40);
  domain = 'raw';
  await expect(readout.getByLabel('CH0 读数')).toContainText('125000code');
  await expect(readout.getByLabel('CH1 读数')).toContainText('CH1—');
  await expect.poll(width).toBe(single);
  await expect(page.getByText('CH0 · code（左轴，虚线）',{exact:false})).toBeVisible();
  await page.getByRole('button',{name:'冻结视图'}).click();
  await expect(readout.getByRole('heading',{name:'包络末点'})).toBeVisible();
  await page.getByRole('button',{name:'CH0',exact:true}).click();
  await expect(readout.getByLabel('CH0 读数')).toContainText('已隐藏');
  expect(m.failures).toEqual([]);
});

test('error recovery requires control and confirmation; resume is blocked', async ({page}) => {
  const m = await mock(page, {state:'error',error:'calibration save unknown'});
  await page.goto('/');
  await expect(page.getByText('设备异常',{exact:true})).toBeVisible();
  await expect(page.getByRole('button',{name:'开始采集',exact:true})).toBeDisabled();
  await expect(page.getByRole('button',{name:'确认停机并恢复'})).toBeDisabled();
  await claim(page);
  const recover = page.getByRole('button',{name:'确认停机并恢复'});
  page.once('dialog', d => d.dismiss()); await recover.click();
  expect(m.posts.filter(p => p.path === '/api/actions')).toHaveLength(0);
  page.once('dialog', d => d.accept()); await recover.click();
  await expect.poll(() => m.posts.find(p => p.path === '/api/actions')?.body.action).toBe('finish');
  expect(m.failures).toEqual([]);
});

test('history restores exact offline cached range and labels an uncached view', async ({page}) => {
  const m = await mock(page, {state:'offline',device:null,config:null});
  await page.goto('/#history');
  await page.getByRole('button',{name:'回放'}).click();
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  await page.getByText('显示与范围设置',{exact:true}).click();
  const end = page.getByLabel('结束 / s');
  await end.fill('12'); await page.getByRole('button',{name:'定位',exact:true}).click();
  const ch0 = page.getByLabel('CH0 读数');
  await expect(ch0).toContainText('记录时间 9 s');
  await page.route('**/api/state', route => route.abort());
  await expect(page.getByText('服务连接中断 · 离线缓存',{exact:true})).toBeVisible();
  const requests = m.queries.length;
  await end.fill('20'); await page.getByRole('button',{name:'定位',exact:true}).click();
  await expect(ch0).toContainText('记录时间 15 s');
  await expect(page.getByText('离线缓存：与当前视窗匹配',{exact:false})).toBeVisible();
  await end.fill('17'); await page.getByRole('button',{name:'定位',exact:true}).click();
  await expect(page.getByText('当前视窗未缓存',{exact:false})).toBeVisible();
  expect(m.queries).toHaveLength(requests);
  expect(m.failures).toEqual([]);
});

test('history distinguishes cached calibration metadata from unread and legacy records', async ({page}) => {
  const m = await mock(page, {state:'offline', device:null, config:null});
  let metadata: unknown = {calibration:{source:'not_read', updated_ns:null}};
  await page.route(`**/api/records/${id}`, route => route.fulfill({json:{...record, display_end:20, metadata}}));
  await page.goto('/#history');
  const openRecord = async () => {
    await page.getByRole('button',{name:'回放'}).click();
    await expect(page.getByText('查看采集轮次与分段元数据')).toBeVisible();
  };
  await openRecord();
  await expect(page.getByText('校准：未回读。',{exact:false})).toBeVisible();
  const updated_ns = 1_700_000_000_000_000_000;
  metadata = {calibration:{source:'cached', updated_ns}};
  await page.reload();
  await openRecord();
  const label = page.getByText('不是开采时重新核验的结果。',{exact:false});
  const expected = await page.evaluate(ns => new Date(ns / 1e6).toLocaleString('zh-CN', {hour12:false}), updated_ns);
  await expect(label).toContainText(expected);
  metadata = {calibration:{updated_ns}};
  await page.reload();
  await openRecord();
  await expect(label).toHaveCount(0);
  await expect(page.getByText('校准：未回读。',{exact:false})).toHaveCount(0);
  expect(m.failures).toEqual([]);
});

test('latest committed samples override envelope readouts in follow and history', async ({page}) => {
  const m = await mock(page, {state:'measuring',record_id:id});
  const withLatest = (view: View) => ({ ...wave(view), channels: wave(view).channels.filter(ch => !ch.raw).map(ch => ({
    ...ch, latest: ch.channel === 0 ? {time:view.end - 0.1,value:1.23456789} : null,
  })) });
  await page.routeWebSocket('**/api/live', ws => ws.onMessage(data => {
    const req = JSON.parse(String(data));
    ws.send(JSON.stringify(withLatest({...req,start:7,end:17})));
  }));
  await page.route('**/api/records/*/waveform', route => route.fulfill({json:withLatest(route.request().postDataJSON())}));
  await page.goto('/');
  const readout = page.getByLabel('通道读数');
  await expect(readout.getByRole('heading',{name:'最新已存样本'})).toBeVisible();
  await expect(readout.getByLabel('CH0 读数')).toContainText('1.23456789V');
  await expect(readout.getByLabel('CH0 读数')).toContainText('已存有效样本 · 记录时间 16.9 s');
  await expect(readout.getByLabel('CH1 读数')).toContainText('CH1—');
  await expect(readout.getByText('旧响应未提供真实末样本',{exact:false})).toHaveCount(0);
  await page.getByRole('button',{name:'冻结视图'}).click();
  await expect(readout.getByRole('heading',{name:'历史视窗末样本'})).toBeVisible();
  await expect(readout.getByLabel('CH0 读数')).toContainText('1.23456789V');
  expect(m.failures).toEqual([]);
});

test('sampling presets show SPS while configuration sends canonical millihertz', async ({page}) => {
  const m = await mock(page, {
    requested_config: {...requested,rate_mhz:50000}, config:{...base.config!,rate_mhz:49960},
  });
  await page.goto('/#config');
  const select = page.getByRole('combobox',{name:'请求采样率',exact:true});
  await expect(select).toHaveValue('50000');
  await expect(select.getByRole('option',{name:'50 SPS（实际 49.96 SPS）',exact:true})).toHaveCount(1);
  await expect(page.getByRole('row',{name:'采样率 / SPS 50 49.96',exact:true})).toBeVisible();
  await expect(page.getByText(/mHz/)).toHaveCount(0);
  await claim(page);
  await page.getByRole('button',{name:'提交完整配置'}).click();
  await expect.poll(() => m.posts.find(p => p.path === '/api/actions')?.body.config).toEqual({...requested,rate_mhz:50000});
  expect(m.failures).toEqual([]);
});

test('non-preset configuration request survives display and resubmission', async ({page}) => {
  const m = await mock(page, {
    requested_config: {...requested,rate_mhz:123456}, config:{...base.config!,rate_mhz:100000},
  });
  await page.goto('/#config');
  const select = page.getByRole('combobox',{name:'请求采样率',exact:true});
  await expect(select).toHaveValue('123456');
  await expect(select.getByRole('option',{name:'123.456 SPS（当前请求）',exact:true})).toHaveCount(1);
  await claim(page);
  await page.getByRole('button',{name:'提交完整配置'}).click();
  await expect.poll(() => m.posts.find(p => p.path === '/api/actions')?.body.config).toEqual({...requested,rate_mhz:123456});
  expect(m.failures).toEqual([]);
});

test('self calibration displays discovered SPS but run uses request and clear uses actual', async ({page}) => {
  const m = await mock(page);
  await page.route('**/api/calibration', route => route.request().method() === 'GET'
    ? route.fulfill({json:{...calibration,rates:[[60000,59920]]}}) : route.fallback());
  await page.goto('/#calibration');
  const select = page.getByRole('combobox',{name:'请求采样率',exact:true});
  await expect(select).toHaveValue('60000');
  await expect(select.getByRole('option',{name:'60 SPS（实际 59.92 SPS）',exact:true})).toHaveCount(1);
  await expect(page.getByText('回读表：59.92 SPS',{exact:false})).toBeVisible();
  await expect(page.getByText(/mHz/)).toHaveCount(0);
  await claim(page);
  await page.getByRole('button',{name:'执行自校准'}).click();
  await expect.poll(() => m.posts.find(p => p.path === '/api/calibration')?.body).toMatchObject({action:'self',channel:0,rate_mhz:60000});
  await expect(page.getByRole('button',{name:'清除所选速率'})).toBeEnabled();
  const dialog = page.waitForEvent('dialog');
  const click = page.getByRole('button',{name:'清除所选速率'}).click();
  const confirmation = await dialog;
  expect(confirmation.message()).toContain('59.92 SPS');
  await confirmation.accept(); await click;
  await expect.poll(() => m.posts.filter(p => p.path === '/api/calibration').at(-1)?.body).toMatchObject({action:'clear_self',channel:0,rate_mhz:59920});
  expect(m.failures).toEqual([]);
});

test('instrument layout prioritizes readouts and full waveform at 1366x768', async ({page}) => {
  await page.setViewportSize({width:1366,height:768});
  const m = await mock(page, {state:'measuring',record_id:id,received:62500,committed:62500,
    job:completed('f'.repeat(32),'start')});
  await page.routeWebSocket('**/api/live', ws => ws.onMessage(data => {
    const req = JSON.parse(String(data)), start=20-req.window_s,end=20;
    ws.send(JSON.stringify({revision:15,start,end,complete:true,channels:[0,1].map(channel => {
      const x=Array.from({length:600},(_,i)=> start+(end-start)*i/600);
      const y=x.map(t=>2 + channel*.000008 + .000003*Math.sin(t*6+channel) + .0000008*Math.sin(t*57));
      return {channel,unit:'V',raw:false,latest:{time:x.at(-1),value:y.at(-1)},segments:[{epoch:0,segment:0,x,y}]};
    })}));
  }));
  await page.goto('/');
  await expect(page.getByRole('heading',{name:'最新已存样本'})).toBeVisible();
  await expect(page.locator('.operation-history')).toBeVisible();
  expect(await page.locator('.operation-history').getAttribute('open')).toBeNull();
  expect(await page.locator('.plot-settings').getAttribute('open')).toBeNull();
  await page.getByRole('button',{name:'收起测量分析',exact:true}).click();
  const nav=(await page.getByRole('navigation',{name:'工作台'}).boundingBox())!;
  const readout=(await page.getByLabel('通道读数').boundingBox())!;
  const controls=(await page.locator('.commands').boundingBox())!;
  const chart=(await page.locator('.chart-host').boundingBox())!;
  expect(nav.y+nav.height).toBeLessThanOrEqual(60);
  expect(readout.y).toBeLessThan(80);
  expect(readout.y+readout.height).toBeLessThanOrEqual(controls.y+1);
  expect(chart.width).toBeGreaterThan(1300);
  expect(chart.height).toBeGreaterThanOrEqual(360);
  expect(chart.y+chart.height).toBeLessThanOrEqual(768);
  expect(await page.evaluate(()=>document.documentElement.scrollWidth)).toBe(1366);
  await expect(page.getByLabel('CH0 当前配置')).toContainText('x1');
  await expect(page.getByLabel('CH1 当前配置')).toContainText('自动');
  await expect(page.getByText('开始采集完成',{exact:true})).not.toBeVisible({timeout:4000});
  await page.screenshot({path:'/tmp/dvm-instrument-layout-1366.png',fullPage:true});
  const previousHeight=chart.height;
  await page.setViewportSize({width:1600,height:1000});
  await expect.poll(async()=>(await page.locator('.chart-host').boundingBox())!.height).toBeGreaterThan(previousHeight);
  const box=(await page.locator('.u-over').boundingBox())!;
  await page.mouse.move(box.x+box.width*.25,box.y+60);await page.mouse.down();
  await page.mouse.move(box.x+box.width*.6,box.y+60,{steps:8});await page.mouse.up();
  await page.getByRole('button',{name:'展开测量分析',exact:true}).click();
  await expect(page.getByText(/^选区：/)).toContainText('时长');
  await expect(page.getByText('保持视图 · 后台仍在采集',{exact:false})).toBeVisible();
  expect(m.posts).toEqual([]);
  expect(m.failures).toEqual([]);
});

test('paused or disconnected readings and failed jobs stay explicit', async ({page}) => {
  const m=await mock(page,{state:'paused',record_id:id,
    job:{...completed('f'.repeat(32),'calibration'),status:'failed',saved:null,error:'save status unknown'}});
  await page.goto('/');
  await expect(page.getByLabel('任务状态')).toBeVisible();
  await expect(page.getByLabel('任务状态')).toContainText('保存：未知');
  await expect(page.getByText('保持值 · 采集已暂停',{exact:false})).toBeVisible();
  await expect(page.getByLabel('CH0 读数')).toContainText('0.03');
  await page.route('**/api/state',route=>route.abort());
  await expect(page.getByText('数据陈旧 · 非实时',{exact:false})).toBeVisible();
  expect(m.failures).toEqual([]);
});

test('compact instrument shell remains usable on a narrow screen without fake values', async ({page}) => {
  await page.setViewportSize({width:390,height:844});
  const m=await mock(page,{state:'idle',config:{...base.config!,running:false}});
  await page.goto('/');
  await expect(page.getByRole('heading',{name:'等待采集'})).toBeVisible();
  expect(await page.evaluate(()=>document.documentElement.scrollWidth)).toBe(390);
  await expect(page.getByLabel('CH0 读数')).toContainText('CH0—');
  await expect(page.getByRole('navigation',{name:'工作台'}).getByRole('link')).toHaveCount(5);
  await page.screenshot({path:'/tmp/dvm-instrument-layout-mobile.png',fullPage:true});
  expect(m.failures).toEqual([]);
});

test('measurement analysis shares the viewport and folds without resetting ROI or acquisition', async ({page}) => {
  await page.setViewportSize({width:1366,height:768});
  const m = await mock(page,{state:'measuring',record_id:id});
  await page.routeWebSocket('**/api/live',ws=>ws.onMessage(data=>{
    const q=JSON.parse(String(data));ws.send(JSON.stringify(wave({...q,start:20-q.window_s,end:20})));
  }));
  await page.goto('/');
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  const plot=page.locator('.u-over');
  const box=(await plot.boundingBox())!;
  await page.mouse.move(box.x+box.width*.2,box.y+box.height*.4);await page.mouse.down();
  await page.mouse.move(box.x+box.width*.6,box.y+box.height*.4,{steps:6});await page.mouse.up();
  await expect(page.getByRole('heading',{name:'测量分析',exact:true})).toBeVisible();
  const mean=page.getByRole('row',{name:/^均值/});
  await expect(mean.getByRole('cell')).toHaveText(['0.001','0.001']);
  const roi=await page.getByText(/^选区：/).innerText();
  for(const name of ['.scope-readout','.chart-host','.measurement-analysis']) {
    const r=(await page.locator(name).boundingBox())!;
    expect(r.y).toBeGreaterThanOrEqual(0);expect(r.y+r.height).toBeLessThanOrEqual(768);
  }
  const canvas=await page.locator('.chart-host canvas').elementHandle();
  await page.getByRole('button',{name:'收起测量分析',exact:true}).click();
  await expect(page.getByRole('button',{name:'展开测量分析',exact:true})).toHaveAttribute('aria-expanded','false');
  await expect.poll(async()=>(await plot.boundingBox())!.width).toBeGreaterThan(box.width+250);
  expect(await canvas!.evaluate(c=>c.isConnected)).toBe(true);
  for(const width of [1100,1099,900,730,390,1366]) {
    await page.setViewportSize({width,height:768});
    await page.getByRole('button',{name:'展开测量分析',exact:true}).click();
    await expect(mean.getByRole('cell')).toHaveText(['0.001','0.001']);
    await expect(page.getByText(/^选区：/)).toHaveText(roi);
    await plot.scrollIntoViewIfNeeded();
    const host=(await page.locator('.chart-host').boundingBox())!, r=(await plot.boundingBox())!;
    expect(r.height).toBeGreaterThan(150);expect(r.width).toBeGreaterThan(100);
    expect(r.y+r.height).toBeLessThanOrEqual(host.y+host.height);
    expect(await page.evaluate(()=>document.documentElement.scrollWidth)).toBeLessThanOrEqual(width);
    await page.getByRole('button',{name:'收起测量分析',exact:true}).click();
  }
  await page.getByRole('button',{name:'展开测量分析',exact:true}).click();
  await expect(mean.getByRole('cell')).toHaveText(['0.001','0.001']);
  await page.evaluate(()=>window.scrollTo(0,0));
  await page.screenshot({path:'/tmp/dvm-analysis-layout-1366.png',fullPage:true});
  expect(m.posts).toEqual([]);expect(m.failures).toEqual([]);
});

test('analysis keeps RAW and voltage domains separate and exposes empty, pending and failed queries', async ({page}) => {
  const m=await mock(page,{state:'paused',record_id:id});
  await page.route('**/statistics',route=>route.fulfill({json:{revision:15,channels:[
    {channel:1,raw:false,unit:'V',count:64,min:1,max:3,mean:2,std:.01,rms:2.1,span_s:1,segments:1,gaps:0,complete:true},
    {channel:1,raw:true,unit:'code',count:64,min:8000000,max:9000000,mean:8500000,std:1,rms:8500001,span_s:1,segments:2,gaps:1,complete:false},
  ]}}));
  await page.goto('/');
  const tables=page.locator('.analysis-table');
  await expect(tables).toHaveCount(2);
  await expect(tables.nth(0).getByRole('row',{name:/^均值/}).getByRole('cell')).toHaveText(['2']);
  await expect(tables.nth(1).getByRole('row',{name:/^均值/}).getByRole('cell')).toHaveText(['8500000']);
  await expect(tables.nth(0).getByRole('columnheader',{name:/CH1/})).toContainText('V');
  await expect(tables.nth(1).getByRole('columnheader',{name:/CH1/})).toContainText('code');
  await expect(tables.nth(0).getByRole('cell',{name:'完整',exact:true})).toBeVisible();
  await expect(tables.nth(1).getByRole('cell',{name:'不完整',exact:true})).toBeVisible();
  await page.getByRole('button',{name:'CH0',exact:true}).click();
  await page.getByRole('button',{name:'CH1',exact:true}).click();
  await expect(tables).toHaveCount(0);
  let release: ()=>void=()=>{};
  const pending=new Promise<void>(resolve=>{release=resolve;});
  await page.route('**/statistics',async route=>{
    await pending;await route.fulfill({status:500,json:{detail:'test: statistics unavailable'}});
  });
  await page.getByRole('button',{name:'CH1',exact:true}).click();
  await expect(page.getByText('正在查询统计…',{exact:true})).toBeVisible();
  await page.getByRole('button',{name:'收起测量分析',exact:true}).click();
  release();
  await page.getByRole('button',{name:'展开测量分析',exact:true}).click();
  await expect(page.getByText('test: statistics unavailable',{exact:true})).toBeVisible();
  await expect(tables).toHaveCount(0);
  expect(m.posts).toEqual([]);expect(m.failures).toEqual([]);
});

test('measurement starts with an editable default name without mandatory typing', async ({page}) => {
  const m=await mock(page);
  await page.goto('/');
  const name=page.getByLabel('记录名称',{exact:true});
  const start=page.getByRole('button',{name:'开始采集',exact:true});
  await expect(name).toHaveValue('电压记录');
  await expect(start).toBeDisabled();
  await claim(page);
  await expect(start).toBeEnabled();
  await start.click();
  await expect.poll(()=>m.posts.filter(p=>p.path==='/api/actions').length).toBe(1);
  const first=m.posts.find(p=>p.path==='/api/actions')!;
  expect(first.body.action).toBe('start');expect(first.body.name).toBe('电压记录');
  expect(first.body.config).toEqual(requested);
  await expect(start).toBeEnabled();
  await name.fill('   ');await expect(start).toBeDisabled();
  await name.fill('  噪声复测  ');await start.click();
  await expect.poll(()=>m.posts.filter(p=>p.path==='/api/actions').length).toBe(2);
  const second=m.posts.filter(p=>p.path==='/api/actions')[1];
  expect(second.body.name).toBe('噪声复测');
  expect(second.body.request_id).not.toBe(first.body.request_id);
  expect(m.failures).toEqual([]);
});

test('two measurement buttons start, pause, resume the same record, and finish', async ({page}) => {
  const m = await mock(page);
  const actions: Record<string, unknown>[] = [];
  let acquisition: Partial<State> = {state:'idle',record_id:null};
  await page.route('**/api/state', route => route.fulfill({json:{...base,...acquisition}}));
  await page.routeWebSocket('**/api/live', ws => ws.onMessage(data => {
    const req = JSON.parse(String(data));
    ws.send(JSON.stringify(wave({...req,start:0,end:req.window_s})));
  }));
  await page.route('**/api/control', route => {
    const owner = route.request().postDataJSON().client_id;
    acquisition = {...acquisition,control_owner:owner};
    return route.fulfill({json:{control_owner:owner}});
  });
  await page.route('**/api/actions', route => {
    const {request_id,...action} = route.request().postDataJSON();
    actions.push(action);
    const state = action.action === 'finish' ? 'idle' : action.action === 'pause' ? 'paused' : 'measuring';
    acquisition = {...acquisition,state,record_id:state === 'idle' ? null : id};
    return route.fulfill({json:completed(request_id,action.action)});
  });
  await page.goto('/');
  const controls = page.locator('.commands');
  const toggle = controls.getByRole('button').first();
  const finish = controls.getByRole('button',{name:'结束记录'});
  await expect(controls.getByRole('button')).toHaveCount(2);
  await expect(toggle).toBeDisabled();
  await expect(finish).toBeDisabled();
  await claim(page);
  await toggle.click();
  await expect(toggle).toHaveText('暂停采集');
  await expect(finish).toBeEnabled();
  await toggle.click();
  await expect(toggle).toHaveText('开始采集');
  await expect(finish).toBeEnabled();
  // Resume neither uses the edited name nor starts another recording.
  await controls.getByLabel('记录名称').fill('');
  await toggle.click();
  await expect(toggle).toHaveText('暂停采集');
  await finish.click();
  await expect(finish).toBeDisabled();
  await expect(controls.getByRole('button')).toHaveCount(2);
  expect(actions).toEqual([{action:'start',name:'电压记录',config:requested},{action:'pause'},{action:'resume'},{action:'finish'}]);
  expect(m.failures).toEqual([]);
});

async function dragSelection(page: Page, selector: string, start: number, end: number) {
  const plot = page.locator(selector);
  await plot.scrollIntoViewIfNeeded();
  const rect = (await plot.boundingBox())!;
  const y = rect.y + rect.height / 3;
  await page.mouse.move(rect.x + start * rect.width, y);
  await page.mouse.down();
  await page.mouse.move(rect.x + end * rect.width, y, {steps:8});
  await page.mouse.up();
}

const sourcePlot = '.stability-source-plot .u-over';
const secondId = 'b'.repeat(32);
const series = (s: number, start: number, end: number) => ({series:s,segment:s,epoch:0,raw:false,start,end,sps:100,
  gain:0,az:false,pre_charge:false,generation:5,gap:s>1});

async function mockAnalysis(page: Page, split = false) {
  const calls: {record:string; start:number; end:number; channel:number; series?:number; method?:string}[] = [];
  await page.route('**/api/records/*/stability', route => {
    const req = route.request().postDataJSON();
    const record = new URL(route.request().url()).pathname.split('/')[3];
    calls.push({record,...req});
    if (!req.series) {
      const segments = split && record === id ? [series(1,req.start,6),series(2,9,req.end)] : [series(3,req.start,req.end)];
      return route.fulfill({json:{revision:11,end:req.end,segments,unknown_time:1,invalid_records:0}});
    }
    const data = req.method==='trend' ? {mean:2.000003,std:1e-6,peak_to_peak:4e-6,slope:3e-6,window_s:1,windows:6,
      head_tail:1e-6,block_peak_to_peak:2e-6,deviation:[[0,1,2],[-1e-6,0,1e-6]],averages:[[.5,1.5],[0,1e-6]]}
      : req.method==='allan' ? {error:null,points:[{seconds:1,deviation:1e-6,pairs:800,windows:10},{seconds:10,deviation:2e-7,pairs:400,windows:10}]}
      : {error:null,nyquist:50,resolution:.05,windows:4,density:[[.1,2,10],[2e-6,1e-6,1e-7]],band:{start:.1,end:10,rms:1e-6},low_frequency:{rms:1e-6}};
    return route.fulfill({json:{...series(req.series,req.start,req.end),channel:req.channel,method:req.method,data,revision:12,count:1000,span_s:9.99}});
  });
  return calls;
}

function liveAnalysisWave(req: View) {
  const v = {...req,start:7,end:17};
  const sample = wave(v);
  return {...sample, channels:sample.channels.map(ch => ({...ch,latest:{time:15,value:1}}))};
}

test('measurement keeps local statistics and entering analysis does not carry its selection', async ({page}) => {
  const m = await mock(page, {state:'measuring',record_id:id});
  const calls = await mockAnalysis(page);
  await page.routeWebSocket('**/api/live', ws => ws.onMessage(data => ws.send(JSON.stringify(liveAnalysisWave(JSON.parse(String(data)))))));
  await page.goto('/');
  await expect(page.getByText('已更新',{exact:true})).toBeVisible();
  await dragSelection(page,'.scope-workspace .u-over',.25,.95);
  await expect(page.locator('.scope-workspace .roi-overlay')).toBeVisible();
  await expect.poll(() => m.statQueries.length).toBeGreaterThan(0);
  await expect(page.getByRole('button',{name:'分析此区间'})).toHaveCount(0);
  await page.getByRole('navigation',{name:'工作台'}).getByRole('link',{name:'分析',exact:true}).click();
  await expect(page.getByRole('heading',{name:'稳定性分析'})).toBeVisible();
  await expect(page.getByRole('combobox',{name:'记录',exact:true})).toHaveValue(id);
  const source = page.getByRole('region',{name:'分析来源波形'});
  await expect(source.getByText('已更新',{exact:true})).toBeVisible();
  await expect(source.locator('.roi-overlay')).toBeHidden();
  expect(calls).toHaveLength(0);
  await page.getByLabel('分析通道').selectOption('1');
  await expect(source.getByText('已更新',{exact:true})).toBeVisible();
  await dragSelection(page,sourcePlot,.25,.95);
  await expect(page.getByRole('heading',{name:'A · CH1 · 趋势与漂移'})).toBeVisible();
  await expect(source).toHaveCount(0);
  await expect(page.locator('.stability-graph canvas')).toHaveCount(1);
  expect(calls).toHaveLength(2);
  expect(calls[0].channel).toBe(1);
  expect(calls[1].end).toBe(calls[0].end);
  await page.getByRole('button',{name:'原始波形',exact:true}).click();
  await expect(page.getByRole('region',{name:'稳定性结果'})).toHaveCount(0);
  await expect(source.locator('.roi-overlay')).toBeVisible();
  await expect(page.locator('.stability-graph canvas')).toHaveCount(1);
  await page.getByRole('button',{name:'趋势与漂移',exact:true}).click();
  await expect(page.getByRole('heading',{name:'A · CH1 · 趋势与漂移'})).toBeVisible();
  expect(calls).toHaveLength(2);
  expect(m.posts).toEqual([]);
  expect(m.failures).toEqual([]);
});

test('active analysis snapshots only on demand and does not enlarge a selected range', async ({page}) => {
  const m = await mock(page, {state:'measuring',record_id:secondId,config:{...base.config!,channels:2}});
  const calls = await mockAnalysis(page);
  let end = 17, reads = 0, sockets = 0;
  await page.route(`**/api/records/${secondId}`, route => {
    reads++;
    return route.fulfill({json:{...record,id:secondId,display_end:end}});
  });
  await page.routeWebSocket('**/api/live', ws => {sockets++;ws.close();});
  await page.route(`**/api/records/${secondId}/waveform`, route => {
    const view = route.request().postDataJSON() as View;
    m.queries.push(view);
    const data = wave(view,end);
    return route.fulfill({json:{...data,channels:data.channels.map(ch => ({...ch,latest:{time:view.end-2,value:1}}))}});
  });
  await page.goto('/#stability');
  const source = page.getByRole('region',{name:'分析来源波形'});
  await expect(source.getByText('已更新',{exact:true})).toBeVisible();
  await expect(page.getByRole('combobox',{name:'记录',exact:true})).toHaveValue(secondId);
  await expect(page.getByLabel('分析通道')).toHaveValue('1');
  expect(m.queries.at(-1)).toMatchObject({start:7,end:17,channels:[1]});
  const queries = m.queries.length;
  end = 20;
  // Existing controller polls state; wait for an actual poll and prove it does not refresh the snapshot.
  await page.waitForResponse(r => r.url().endsWith('/api/state'));
  expect(reads).toBe(1);
  expect(m.queries).toHaveLength(queries);
  expect(sockets).toBe(0);
  expect(calls).toHaveLength(0);
  await dragSelection(page,sourcePlot,.25,.95);
  await expect(page.getByRole('heading',{name:'A · CH1 · 趋势与漂移'})).toBeVisible();
  expect(calls[0].record).toBe(secondId);
  expect(calls[0].end).toBeCloseTo(15, 7);
  await page.getByRole('button',{name:'原始波形',exact:true}).click();
  await page.getByRole('button',{name:'取最新',exact:true}).click();
  await expect.poll(() => m.queries.at(-1)?.end).toBe(20);
  expect(reads).toBe(2);
  await expect(source.getByText(/选区 9.5–15 s/)).toBeVisible();
  expect(calls).toHaveLength(2);
  expect(m.posts).toEqual([]);
  expect(m.failures).toEqual([]);
});

test('analysis wheel zooms inside the plot and scrolls the page over either chart axis', async ({page}) => {
  const m = await mock(page);
  await mockAnalysis(page);
  await page.setViewportSize({width:1080,height:660});
  await page.addInitScript(() => {
    // Record the real canvas tick labels so the test can distinguish zoom from merely swallowing the wheel.
    const ticks = new WeakMap<HTMLCanvasElement, {text:string;x:number;y:number}[]>();
    const proto = CanvasRenderingContext2D.prototype;
    const fillText = proto.fillText, clearRect = proto.clearRect;
    proto.clearRect = function (...args) { ticks.set(this.canvas,[]);return clearRect.apply(this,args); };
    proto.fillText = function (text,x,y,maxWidth) {
      ticks.get(this.canvas)?.push({text,x,y});
      return maxWidth === undefined ? fillText.call(this,text,x,y) : fillText.call(this,text,x,y,maxWidth);
    };
    Object.assign(window,{analysisTicks:(canvas:HTMLCanvasElement) => ticks.get(canvas) ?? []});
  });
  await page.goto('/#stability');
  await expect(page.getByRole('region',{name:'分析来源波形'}).getByText('已更新',{exact:true})).toBeVisible();

  async function checkWheel() {
    const host = page.locator('.stability-graph');
    await host.scrollIntoViewIfNeeded();
    const plot = host.locator('.u-over');
    const area = (await plot.boundingBox())!, outer = (await host.boundingBox())!;
    const scroll = () => page.evaluate(() => window.scrollY);
    const ticks = (axis: 'x' | 'y') => host.locator('canvas').evaluate((canvas,{axis,plotLeft,plotHeight}) => {
      const labels = (window as unknown as {analysisTicks:(c:HTMLCanvasElement)=>{text:string;x:number;y:number}[]}).analysisTicks(canvas as HTMLCanvasElement);
      return labels.filter(p => /^-?[0-9.]+$/.test(p.text) && (axis==='y' ? p.x/devicePixelRatio < plotLeft : p.y/devicePixelRatio > plotHeight))
        .map(p => Number(p.text));
    }, {axis,plotLeft:area.x-outer.x,plotHeight:area.height});
    const before = await scroll(), x = await ticks('x');
    expect(x.length).toBeGreaterThan(1);
    await page.mouse.move(area.x+area.width*.5,area.y+area.height*.5);
    await page.mouse.wheel(0,-260);
    await expect.poll(() => ticks('x')).not.toEqual(x);
    expect(await scroll()).toBe(before);
    const y = await ticks('y');
    expect(y.length).toBeGreaterThan(1);
    await page.keyboard.down('Shift');await page.mouse.wheel(0,-260);await page.keyboard.up('Shift');
    await expect.poll(() => ticks('y')).not.toEqual(y);
    expect(await scroll()).toBe(before);

    // Make the page tall even for source view, where there are no metric cards below the chart.
    await page.evaluate(() => {document.body.style.paddingBottom='450px';});
    await page.mouse.move(outer.x+(area.x-outer.x)*.5,area.y+area.height*.5);
    await page.mouse.wheel(0,225);
    await expect.poll(scroll).toBeGreaterThan(before);
  }

  await checkWheel();
  await dragSelection(page,sourcePlot,.25,.75);
  await expect(page.getByRole('heading',{name:'A · CH0 · 趋势与漂移'})).toBeVisible();
  await checkWheel();
  expect(m.posts).toEqual([]);
  expect(m.failures).toEqual([]);
});

test('history analysis starts at the waveform, chooses a visible continuous segment, and compares across records', async ({page}) => {
  const m = await mock(page, {state:'offline',device:null,config:null});
  const calls = await mockAnalysis(page,true);
  const second = {...record,id:secondId,name:'对照记录'};
  await page.route('**/api/records', route => route.fulfill({json:[record,second]}));
  await page.route(`**/api/records/${secondId}`, route => route.fulfill({json:{...second,display_end:20}}));
  await page.goto('/#history');
  await page.getByRole('row',{name:/离线历史样本/}).getByRole('button',{name:'回放'}).click();
  await expect(page.getByRole('region',{name:'波形与统计'})).toBeVisible();
  await expect(page.getByRole('button',{name:'分析此区间'})).toHaveCount(0);
  await page.getByRole('navigation',{name:'工作台'}).getByRole('link',{name:'分析',exact:true}).click();
  const source = page.getByRole('region',{name:'分析来源波形'});
  await expect(source.getByText('已更新',{exact:true})).toBeVisible();
  await expect(source.getByText('在波形上拖动，框选要分析的数据')).toBeVisible();
  expect(calls).toHaveLength(0);
  await dragSelection(page,sourcePlot,.1,.7);
  await expect(source.getByText('选区跨越连续段，请在图中点选编号。')).toBeVisible();
  const marker = source.locator('.plot-region').getByRole('button',{name:/连续段 1/});
  await expect(marker).toBeVisible();
  expect(calls).toHaveLength(1);
  await marker.click();
  await expect(page.getByRole('cell',{name:/3 uV\/min/})).toBeVisible();
  await expect(source).toHaveCount(0);
  await expect(page.locator('.stability-graph canvas')).toHaveCount(1);
  await page.getByLabel('参考电压 / V').fill('2');
  await expect(page.getByRole('cell',{name:'1 uV · 0.5 ppm',exact:true})).toBeVisible();
  await page.getByLabel('趋势显示').selectOption('absolute');
  await expect(page.getByText('A · CH0 原始读数',{exact:true})).toBeVisible();
  expect(calls[1]).toMatchObject({record:id,series:1,method:'trend',end:6});
  await page.getByRole('button',{name:'固定为 A'}).click();
  await expect(source).toBeVisible();
  await expect(page.getByRole('region',{name:'稳定性结果'})).toHaveCount(0);
  await page.getByRole('combobox',{name:'记录',exact:true}).selectOption(secondId);
  await expect(source.getByText('已更新',{exact:true})).toBeVisible();
  await expect(page.getByText(/已固定 A：离线历史样本/)).toBeVisible();
  await dragSelection(page,sourcePlot,.25,.6);
  await expect(page.getByRole('heading',{name:'B · CH0 · 趋势与漂移'})).toBeVisible();
  await page.getByRole('button',{name:'平均稳定性',exact:true}).click();
  await expect(page.getByRole('heading',{name:'B · CH0 · 平均稳定性'})).toBeVisible();
  await expect(page.getByRole('cell',{name:/800 对/})).toHaveCount(2);
  await page.getByRole('button',{name:'频谱与带内噪声',exact:true}).click();
  await expect(page.getByRole('heading',{name:'B · CH0 · 频谱与带内噪声'})).toBeVisible();
  await expect(page.locator('.stability-graph canvas')).toHaveCount(1);
  expect(calls.slice(-2).map(x=>[x.record,x.method,x.series])).toEqual([[id,'spectrum',1],[secondId,'spectrum',3]]);
  const priorTimes = calls.slice(-2).map(x => [x.start,x.end]);
  await dragSelection(page,'.stability-plot .u-over',.25,.75);
  await page.getByRole('button',{name:'将选区设为积分频带'}).click();
  await expect(page.getByRole('heading',{name:'B · CH0 · 频谱与带内噪声'})).toBeVisible();
  expect(calls.slice(-2).map(x => [x.start,x.end])).toEqual(priorTimes);
  const low = Number(await page.getByLabel('频带起点 / Hz').inputValue());
  const high = Number(await page.getByLabel('频带终点 / Hz').inputValue());
  expect(low).toBeGreaterThan(.1);
  expect(high).toBeGreaterThan(low);
  await expect(source).toHaveCount(0);
  await page.getByRole('button',{name:'原始波形',exact:true}).click();
  await expect(source.locator('.roi-overlay')).toBeVisible();
  expect(m.posts).toEqual([]);
  expect(m.failures).toEqual([]);
});
