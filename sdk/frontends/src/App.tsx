import { useEffect, useState } from 'react';
import { Activity, Archive, Cable, Gauge, KeyRound, ScanLine, Settings2, SlidersHorizontal } from 'lucide-react';
import { api } from './api';
import { running, useController, type Controller } from './controller';
import { number, STATE_NAMES } from './format';
import { CalibrationPage } from './pages/Calibration';
import { ConfigPage, DEFAULT_CONFIG } from './pages/Config';
import { History } from './pages/History';
import { StabilityPage } from './pages/Stability';
import { Measure } from './pages/Measure';
import type { ConfigInput, Job } from './types';

const pages = {
  measure: { label: '测量', Icon: Activity }, config: { label: '配置', Icon: Settings2 },
  calibration: { label: '校准', Icon: SlidersHorizontal }, history: { label: '历史', Icon: Archive }, stability: { label: '分析', Icon: ScanLine },
};
type Page = keyof typeof pages;
function route(hash: string): Page {
  const value = hash.slice(1).split('?')[0];
  return Object.hasOwn(pages, value) ? value as Page : 'measure';
}
const stageNames: Record<string, string> = { queued: '等待执行', starting: '准备中', complete: '完成', failed: '失败' };
const jobStatus = { queued: '排队中', running: '执行中', succeeded: '成功', failed: '失败' };
const jobNames: Record<string, string> = { start: '开始采集', pause: '暂停', resume: '继续', finish: '结束', configure: '配置', external: '外校准', self: '自校准', refresh: '刷新校准回读', clear_external: '清除外校准', delete_external: '删除外校准点', clear_self: '清除自校准' };
function JobStrip({ job, ctl }: { job: Job; ctl: Controller }) {
  const [stopRequested, setStopRequested] = useState(false);
  const action = ctl.jobAction?.id === job.id ? ctl.jobAction.action : job.kind;
  const step = /Self-calibration \d+\/(\d+):/i.exec(job.stage);
  const canStop = running(job) && ctl.owner && (action === 'self_all' || Number(step?.[1]) > 1);
  const calibration = job.kind === 'calibration' || ['external', 'self', 'clear_external', 'delete_external', 'clear_self'].includes(job.kind);
  return <section className="job panel" aria-label="任务状态">
    <span className={`job-status ${job.status}`}>{jobStatus[job.status]}</span><strong>{jobNames[action] ?? (action === 'self_all' ? '全速率自校准' : action === 'calibration' ? '校准任务' : action === 'delete_record' ? '删除记录' : action)}</strong>
    <span>阶段：{stageNames[job.stage] ?? (job.stage || '—')} · {number(job.elapsed_s, 5)} s</span>
    {(calibration || job.saved != null) && <span>保存：{job.saved == null ? '未知' : job.saved ? '已确认' : '未保存'}</span>}
    {canStop && <button disabled={ctl.busy || stopRequested} onClick={() => void ctl.perform(async () => { await api.stopAfterCurrent(job.id); setStopRequested(true); })}>{stopRequested ? '已请求在当前频点后停止' : '当前频点完成后停止'}</button>}
    {job.error && <span className="error-text">{job.error}</span>}
    {job.result != null && <details><summary>查看任务结果</summary><pre>{JSON.stringify(job.result, null, 2)}</pre></details>}
  </section>;
}

export default function App() {
  const [hash, setHash] = useState(() => location.hash);
  const page = route(hash);
  const [toast, setToast] = useState<string | null>(null);
  const [token, setToken] = useState('');
  const ctl = useController();
  const [edited, setEdited] = useState(false);
  const [draft, setDraft] = useState<ConfigInput>(DEFAULT_CONFIG);
  const requested = ctl.state?.requested_config;
  const requestedKey = JSON.stringify(requested ?? null);
  useEffect(() => {
    const requested = JSON.parse(requestedKey) as ConfigInput | null;
    if (requested && !edited) setDraft(requested);
  }, [edited, requestedKey]);
  useEffect(() => {
    const handle = () => setHash(location.hash);
    window.addEventListener('hashchange', handle);
    return () => window.removeEventListener('hashchange', handle);
  }, []);
  const persistentJob = ctl.job && (running(ctl.job) || ctl.job.status === 'failed' ||
    (ctl.job.kind === 'calibration' && ctl.job.saved == null));
  useEffect(() => {
    if (!ctl.job || ctl.job.status !== 'succeeded') { setToast(null); return; }
    setToast(`${jobNames[ctl.job.kind] ?? '操作'}完成`);
    const timer = window.setTimeout(() => setToast(null), 2500);
    return () => window.clearTimeout(timer);
  }, [ctl.job?.id, ctl.job?.status]);
  const net = { auth: '需要登录', online: '服务可达', offline: '服务断开', connecting: '连接服务中' }[ctl.connection];
  return <div className="app">
    <header className="topbar">
      <a className="brand" href="#measure"><Gauge size={22}/><strong>DVM</strong></a>
      <nav aria-label="工作台">{Object.entries(pages).map(([key, {label, Icon}]) => <a key={key} href={`#${key}`} aria-current={page === key ? 'page' : undefined}><Icon size={16}/>{label}</a>)}</nav>
      <details className="connection-details"><summary><Cable size={15}/>连接详情</summary><div>
        <strong>{ctl.state?.device ?? '未连接仪器'}</strong>{ctl.state?.device && <span>{ctl.state.baud} baud</span>}
      </div></details>
        <div className="tools"><span className={`badge ${ctl.connection}`}><span className="dot"/>{net}</span><span className="badge device-status">{ctl.state ? `${STATE_NAMES[ctl.state.state]}${ctl.connection !== 'online' ? '（上次）' : ''}` : '状态未知'}</span>
          <button disabled={ctl.connection !== 'online' || ctl.owner || ctl.busy} onClick={() => {
            const takeover = Boolean(ctl.state?.control_owner);
            if (!takeover || window.confirm('接管此仪器的控制权？当前任务不会因接管而停止。')) void ctl.perform(() => api.claim(takeover));
          }}>{ctl.owner ? '本页持有控制权' : ctl.state?.control_owner ? '接管控制权' : '申请控制权'}</button>
        </div>
      </header>
      <main className={page === 'measure' ? 'measurement-main' : undefined}>
        {ctl.connection === 'auth' ? <section className="panel card login"><KeyRound size={25}/><h1>登录工作台</h1><p className="muted">令牌通过请求提交；登录会话由服务端 Cookie 保存。</p>
          <form className="stack" onSubmit={e => { e.preventDefault(); const value = token; setToken(''); void ctl.perform(() => api.login(value)); }}>
            <label>访问令牌<input type="password" autoComplete="off" required value={token} onChange={e => setToken(e.target.value)}/></label><button className="primary" disabled={!token || ctl.busy}>登录</button>
          </form>{ctl.error && <p className="error-text" role="alert">{ctl.error}</p>}</section>
        : <div className="stack">
          {(ctl.error || ctl.state?.error) && <div className="notice" role="alert">{ctl.error || ctl.state?.error}</div>}
          {ctl.pending && (ctl.unknown || ctl.job?.id !== ctl.pending.id) && <div className="notice" role="status">
            <strong>{ctl.unknown ? '操作结果未知' : '正在确认操作'}</strong><span className="mono">{ctl.pending.id}</span>
            {ctl.unknown && <><span>服务未确认该 ID；未查到任务不表示未执行。</span><button disabled={!ctl.owner || ctl.busy} onClick={() => void ctl.retry()}>用原请求 ID 重试</button></>}
          </div>}
          {ctl.job && persistentJob && <JobStrip key={ctl.job.id} job={ctl.job} ctl={ctl}/>}
          {page === 'measure' && <Measure ctl={ctl} draft={draft}/>}
          {page === 'config' && <ConfigPage ctl={ctl} draft={draft} setDraft={next => { setEdited(true); setDraft(next); }}/>}
          {page === 'calibration' && <CalibrationPage ctl={ctl}/>}
          {page === 'history' && <History ctl={ctl}/>}
          {page === 'stability' && <StabilityPage online={ctl.connection === 'online'} activeRecord={ctl.state?.record_id ?? null}
            measuring={ctl.state?.state === 'measuring'} activeChannels={ctl.state?.config?.channels ?? 0}/>}
          {ctl.job && !persistentJob && <details className="operation-history">
            <summary>最近操作 · {jobStatus[ctl.job.status]} · {jobNames[ctl.job.kind] ?? ctl.job.kind}</summary>
            <JobStrip key={ctl.job.id} job={ctl.job} ctl={ctl}/>
          </details>}
        </div>}
      </main>
      {toast && <div className="success-toast" role="status">{toast}</div>}
  </div>;
}
