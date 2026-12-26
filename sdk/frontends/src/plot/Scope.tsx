import { useEffect, useLayoutEffect, useRef, useState, type ReactNode } from 'react';
import { Crosshair, Hand, Radio, RefreshCw } from 'lucide-react';
import { api, message } from '../api';
import { number } from '../format';
import type { Config, Range, State, Statistics, View, Waveform } from '../types';
import { COLORS, createChart, type Chart } from './chart';
import { WaveFeed, type FeedState } from './feed';
import { useMapping } from './Mapping';
import { duration, isRaw, validRange, visibleEndpoints } from './model';
import { Readout, type SnapshotReadout } from './Readout';
import { Analysis } from './Analysis';

export function Scope({ id, live = false, online, bounds, raw, controls, config, acquisitionState }: {
  id: string; live?: boolean; online: boolean; bounds?: Range; raw?: boolean; controls?: ReactNode; config?: Config | null; acquisitionState?: State['state'];
}) {
  const [following, follow] = useState(true);
  const [analysisOpen, setAnalysisOpen] = useState(true);
  const activeFollow = following && live;
  const [viewport, setViewport] = useState<Range>(bounds ?? { start: 0, end: 10 });
  const [roi, setRoi] = useState<Range | null>(null);
  const [visible, setVisible] = useState([0, 1]);
  const [mode, setMode] = useState<'roi' | 'pan'>('roi');
  const currentMode = useRef(mode); currentMode.current = mode;
  const [resolution, setResolution] = useState(1000);
  const [windowS, setWindowS] = useState(10);
  const [signal, setSignal] = useState<{ name: FeedState; detail?: string }>({ name: '等待数据' });
  const [domains, setDomains] = useState('');
  const [readout, setReadout] = useState<SnapshotReadout>({ points: [null, null], updated: null });
  const displayed = useRef<{ wave: Waveform; updated: number | null }>(null);
  const [quality, setQuality] = useState('');
  const [revisionTick, refresh] = useState(0);
  const [rangeDraft, setRangeDraft] = useState({ start: String(viewport.start), end: String(viewport.end) });
  const [rangeError, setRangeError] = useState('');
  const host = useRef<HTMLDivElement>(null);
  const chart = useRef<Chart>(null);
  const feed = useRef<WaveFeed>(null);
  const [stats, setStats] = useState<Statistics | null>(null);
  const [statsError, setStatsError] = useState('');
  const [statsLoading, setStatsLoading] = useState(false);
  const mapping = useMapping(online, raw);
  const { transform } = mapping;
  const enableQueries = online && !mapping.error;
  const wasFollowing = useRef(activeFollow);
  const followRange = useRef(viewport);
  const statsRevision = useRef(-Infinity);

  useLayoutEffect(() => {
    chart.current = createChart(host.current!, (r, action) => {
      // Zoom changes the follow window; only navigation freezes live tracking.
      if (action === 'pan') follow(false);
      setWindowS(duration(r)); setViewport(r); setRangeDraft({ start: number(r.start, 10), end: number(r.end, 10) });
    }, r => { follow(false); setRoi(r); }, () => currentMode.current, setResolution);
    return () => { chart.current?.destroy(); chart.current = null; };
  }, []);

  useEffect(() => {
    const controller = new WaveFeed(id, (wave, follows, cached) => {
      if (follows) followRange.current = { start: wave.start, end: Math.max(wave.start + 0.000001, wave.end) };
      chart.current?.paint(wave, follows ? followRange.current : undefined);
      const domainKey = JSON.stringify(wave.channels.filter(ch => ch.segments.some(seg => seg.x.length))
        .map(ch => ({ channel: ch.channel, unit: ch.unit, raw: isRaw(ch) })));
      setDomains(domainKey);
      const updated = cached ? null : Date.now();
      displayed.current = { wave, updated };
      setReadout({ points: visibleEndpoints(wave, follows ? wave : chart.current?.range() ?? wave), updated });
      setQuality([!wave.complete && '数据段不完整', wave.omitted_segments && `省略分段 ${wave.omitted_segments}+`, wave.unknown_time && `未知时间 ${wave.unknown_time}`, wave.invalid_records && `无效记录 ${wave.invalid_records}`].filter(Boolean).join(' · '));
    }, (name, detail) => setSignal(old => old.name === name && old.detail === detail ? old : { name, detail }));
    feed.current = controller;
    return () => { controller.stop(); feed.current = null; };
  }, [id]);

  useLayoutEffect(() => { chart.current?.show(visible); }, [visible]);
  useLayoutEffect(() => {
    if (wasFollowing.current && !activeFollow && following) {
      const r = chart.current?.range() ?? followRange.current;
      setViewport(r); setRangeDraft({ start: number(r.start, 10), end: number(r.end, 10) });
    }
    wasFollowing.current = activeFollow;
  }, [activeFollow, following]);
  const transformKey = JSON.stringify(transform);
  useLayoutEffect(() => {
    chart.current?.clear(); chart.current?.resetY(); setDomains(''); setQuality('');
    displayed.current = null; setReadout({ points: [null, null], updated: null });
  }, [transformKey]);
  useLayoutEffect(() => {
    if (!activeFollow) {
      chart.current?.viewport(viewport);
      const snapshot = displayed.current;
      if (snapshot) setReadout({ points: visibleEndpoints(snapshot.wave, viewport), updated: snapshot.updated });
    }
  }, [viewport, activeFollow]);
  useLayoutEffect(() => { chart.current?.roi(roi); }, [roi]);
  useEffect(() => {
    feed.current?.set({
      view: { ...(activeFollow ? { start: 0, end: windowS } : viewport), pixels: resolution, channels: visible, transform },
      follow: activeFollow, enabled: enableQueries, allowOfflineCache: !online && !mapping.error,
    });
  }, [id, viewport, activeFollow, windowS, visible, transform, resolution, enableQueries, online, mapping.error, revisionTick]);

  const statsRange = roi ?? (!activeFollow ? viewport : null);
  useEffect(() => {
    setStats(null); setStatsError(''); setStatsLoading(false);
    if (!statsRange || !visible.length || !enableQueries) return;
    const abort = new AbortController();
    setStatsLoading(true);
    const timer = window.setTimeout(() => {
      const view: View = { ...statsRange, pixels: resolution, channels: visible, transform };
      void api.statistics(id, view, abort.signal).then(data => {
        if (abort.signal.aborted) return;
        if (!Number.isFinite(data.revision) || data.revision < statsRevision.current) { setStatsError('已丢弃旧版本的统计'); return; }
        statsRevision.current = data.revision; setStats(data);
      }, e => {
        if (!abort.signal.aborted) setStatsError(message(e));
      }).finally(() => { if (!abort.signal.aborted) setStatsLoading(false); });
    }, 180);
    return () => { window.clearTimeout(timer); abort.abort(); };
  }, [id, statsRange, visible, transform, enableQueries, revisionTick, resolution]);

  function freeze() {
    const r = chart.current?.range() ?? viewport;
    setWindowS(duration(r)); setViewport(r); setRangeDraft({ start: number(r.start, 10), end: number(r.end, 10) }); follow(false);
  }
  function applyRange(r: Range) {
    if (!validRange(r)) { setRangeError('范围无效：结束时间须至少比起始时间晚 0.000001 s。'); return; }
    setRangeError(''); follow(false); setWindowS(duration(r)); setViewport(r);
    setRangeDraft({ start: number(r.start, 10), end: number(r.end, 10) });
  }
  const statusText = !online ? `服务连接中断${signal.name === '缓存 · 待验证' ? ' · 离线缓存' : ''}` : mapping.error ? `${mapping.error} · 未查询` : !visible.length ? '所有通道已隐藏' : signal.name;
  const plotted = (domains ? JSON.parse(domains) as { channel: number; unit: string; raw: boolean }[] : []).filter(ch => visible.includes(ch.channel));
  const mixed = plotted.some(ch => ch.raw) && plotted.some(ch => !ch.raw);
  const labels = plotted.map(ch => `CH${ch.channel} · ${ch.unit || '无单位'}${ch.raw ? (mixed ? '（右轴，虚线）' : '（左轴，虚线）') : '（左轴）'}`).join(' / ');
  return <section className="scope panel" aria-label="波形与统计">
    <Readout readout={readout} following={activeFollow} visible={visible} fresh={statusText === '已更新'} config={config} acquisitionState={acquisitionState}/>
    {controls}
    <div className="scope-options tools">
      <h2>波形</h2>
      {COLORS.map((color, ch) => <button key={ch} className="channel" style={{ color }} aria-pressed={visible.includes(ch)} onClick={() =>
        setVisible(v => v.includes(ch) ? v.filter(x => x !== ch) : [...v, ch].sort())}><span className="dot"/>CH{ch}</button>)}
      {live && <><button aria-pressed={activeFollow} onClick={() => { follow(true); setRoi(null); }}><Radio size={15}/>跟随</button>
        <button aria-pressed={!activeFollow} onClick={freeze}>冻结视图</button></>}
      <button title="拖出时间选区或移动边界" aria-pressed={mode === 'roi'} onClick={() => setMode('roi')}><Crosshair size={15}/>选区</button>
      <button title="拖动时间轴" aria-pressed={mode === 'pan'} onClick={() => setMode('pan')}><Hand size={15}/>平移</button>
      <button onClick={() => chart.current?.resetY()}>Y 自动</button>
      {live && <label>跟随窗口 <select value={windowS} onChange={e => setWindowS(+e.target.value)}>{![1, 5, 10, 30, 60].includes(windowS) && <option value={windowS}>{number(windowS, 6)} s（缩放）</option>}{[1, 5, 10, 30, 60].map(s => <option key={s} value={s}>{s} s</option>)}</select></label>}
      <button aria-expanded={analysisOpen} aria-controls="measurement-analysis" onClick={() => setAnalysisOpen(open => !open)}>{analysisOpen ? '收起测量分析' : '展开测量分析'}</button>
      <span className={`feed-state ${statusText === '已更新' ? 'fresh' : ''}`} title={signal.detail}>{statusText}</span>
    </div>
    <div className={`scope-workspace${analysisOpen ? '' : ' analysis-collapsed'}`}>
      <div className="wave-pane">
        <div ref={host} className="chart-host" />
        <div className="scope-foot">
          <span>{labels || '暂无波形数据'}{quality && ` · ${quality}`}</span>
          {signal.detail && <span className="scope-error">{signal.detail}</span>}
          <span>滚轮：时间缩放 · Shift + 滚轮：纵轴缩放 · 中键或 Alt：平移</span>
        </div>
      </div>
      {analysisOpen && <Analysis stats={stats} range={statsRange} selected={!!roi} loading={statsLoading} error={statsError} clear={() => setRoi(null)}/>}
    </div>
    <details className="plot-settings"><summary>显示与范围设置</summary>
    <div className="tools mapping-tools">{mapping.controls}</div>
    {mapping.selected === 'current' && !raw && <p className="mapping-note">输出值 = V / R × 倍率。A 用倍率 1；mA 用倍率 1000 并填写 mA。单位标签本身不换算数值。</p>}
    <form className="range-tools tools" onSubmit={e => { e.preventDefault(); applyRange({ start: Number(rangeDraft.start), end: Number(rangeDraft.end) }); }}>
      <label>起始 / s <input required type="number" step="any" value={rangeDraft.start} onChange={e => setRangeDraft({ ...rangeDraft, start: e.target.value })}/></label>
      <label>结束 / s <input required type="number" step="any" value={rangeDraft.end} onChange={e => setRangeDraft({ ...rangeDraft, end: e.target.value })}/></label>
      <button>定位</button>{bounds && <button type="button" onClick={() => applyRange(bounds)}>全记录范围</button>}
      <button type="button" onClick={() => { if (activeFollow) freeze(); refresh(n => n + 1); }}><RefreshCw size={14}/>查询当前范围</button>
      {rangeError && <span className="error-text">{rangeError}</span>}
    </form>
    </details>
  </section>;
}
