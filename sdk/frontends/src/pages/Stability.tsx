import { useEffect, useMemo, useRef, useState } from 'react';
import { api, message } from '../api';
import { count, number } from '../format';
import { SourceWaveform } from '../plot/SourceWaveform';
import { StabilityResults, methods } from '../plot/StabilityResults';
import { duration, validRange } from '../plot/model';
import type { Metadata, Range, Recording } from '../types';
import type { Catalogue, Method, Result, SeriesInfo } from '../stability-types';

type Group = { record: string; channel: number; range: Range };
type Checked = { group: Group; catalogue: Catalogue; series?: SeriesInfo };
type Selection = Checked & { series: SeriesInfo };
const defaultWindow = 10;
const emptySegments: SeriesInfo[] = [];

// The service has a single analysis slot. Keep it serialized even if the
// user leaves the page and returns before an obsolete request finishes.
let analysisQueue = Promise.resolve();

export function StabilityPage({online, activeRecord, measuring, activeChannels}: {
  online: boolean; activeRecord: string | null; measuring: boolean; activeChannels: number;
}) {
  const [recordOverride,setRecord] = useState<string | null>(null);
  const [channelOverride,setChannel] = useState<number | null>(null);
  const [records,setRecords] = useState<Recording[]>([]);
  const [metadata,setMetadata] = useState<{id:string; snapshot:number; data:Metadata} | null>(null);
  const [sourceError,setSourceError] = useState(''), [listError,setListError] = useState('');
  const [group,setGroup] = useState<Group | null>(null);
  const [checked,setChecked] = useState<Checked | null>(null);
  const [pinned,setPinned] = useState<Selection | null>(null);
  const [showSource,setShowSource] = useState(true);
  const [sourceView,setSourceView] = useState<{record:string;range:Range} | null>(null);
  const [snapshot,setSnapshot] = useState(0);
  const [method,setMethod] = useState<Method>('trend');
  const [window,setWindow] = useState(1), [band,setBand] = useState({start:.1,end:10});
  const [error,setError] = useState(''), [checking,setChecking] = useState(false);
  const [busy,setBusy] = useState(false), [analysisError,setAnalysisError] = useState('');
  const [retryCheck,setRetryCheck] = useState(0), [retryResult,setRetryResult] = useState(0);
  const record = recordOverride ?? activeRecord ?? records[0]?.id ?? null;
  const live = measuring && !!record && record === activeRecord;
  const channel = channelOverride ?? Number(record === activeRecord && (activeChannels & 3) === 2);

  useEffect(() => {
    if (!online) return;
    const controller = new AbortController();
    void api.records(controller.signal).then(rows => {
      if (!controller.signal.aborted) {setRecords(rows);setListError('');}
    }, e => {if (!controller.signal.aborted) setListError(message(e));});
    return () => controller.abort();
  }, [online,activeRecord]);
  useEffect(() => {
    if (!online || !record || (metadata?.id === record && metadata.snapshot === snapshot)) return;
    const controller = new AbortController();
    setSourceError('');
    void api.record(record,controller.signal).then(data => {
      if (controller.signal.aborted) return;
      setMetadata({id:record,snapshot,data});
      if (snapshot > 0) {
        const end = data.display_end ?? 0;
        setSourceView(old => {
          const width = old?.record === record ? duration(old.range) : defaultWindow;
          const range = {start:Math.max(data.display_start ?? 0,end-width),end};
          return validRange(range) ? {record,range} : null;
        });
      }
    }, e => {if (!controller.signal.aborted) setSourceError(message(e));});
    return () => controller.abort();
  }, [online,record,snapshot,metadata]);

  useEffect(() => {
    setChecked(null);setError('');setChecking(false);
    if (!online || !group) return;
    let canceled = false;
    setChecking(true);
    analysisQueue = analysisQueue.then(async () => {
      if (canceled) return;
      try {
        const catalogue = await api.stabilitySegments(group.record,{...group.range,channel:group.channel});
        if (canceled) return;
        const only = catalogue.segments.length === 1 ? catalogue.segments[0] : undefined;
        setChecked({group,catalogue,series:only?.sps ? only : undefined});
        setShowSource(!only?.sps);
        if (!catalogue.segments.some(s => s.sps)) setError('选区没有可分析的连续样本，请在波形上重新圈选。');
      } catch(e) {if (!canceled) {setShowSource(true);setError(message(e));}}
      finally {if (!canceled) setChecking(false);}
    });
    return () => {canceled = true;};
  }, [group,online,retryCheck]);

  const selected = checked?.group === group && checked.series ? checked as Selection : null;
  const targets = useMemo(() => {
    if (!pinned) return selected ? [{selection:selected,i:0}] : [];
    return [{selection:pinned,i:0},...(selected && selected.group !== pinned.group ? [{selection:selected,i:1}] : [])];
  }, [pinned,selected]);
  const trendWindow = method === 'trend' ? window : 1;
  const low = method === 'spectrum' ? band.start : .1;
  const high = method === 'spectrum' ? band.end : 10;
  const calculation = useMemo(() => ({targets,method,trendWindow,low,high,retryResult}), [targets,method,trendWindow,low,high,retryResult]);
  const [report,setReport] = useState<{calculation: typeof calculation; rows: {r:Result; i:number}[]} | null>(null);
  const completed = useRef<typeof calculation | null>(null);
  useEffect(() => {
    const {targets,method,trendWindow,low,high} = calculation;
    setAnalysisError('');setBusy(false);
    if (showSource || !targets.length || !online || completed.current === calculation) return;
    setReport(null);completed.current = null;
    if (!(low >= 0 && high > low)) {setAnalysisError('频带终点必须大于起点。');return;}
    let canceled = false;
    setBusy(true);
    analysisQueue = analysisQueue.then(async () => {
      if (canceled) return;
      try {
        for (const {selection,i} of targets) {
          if (canceled) return;
          const {group,catalogue,series} = selection;
          const r = await api.stability(group.record,{start:series.start,end:Math.min(series.end,catalogue.end),
            channel:group.channel,series:series.series,method,window:trendWindow,low,high});
          if (canceled) return;
          setReport(old => ({calculation,rows:[...(old?.calculation === calculation ? old.rows : []),{r,i}]}));
        }
        completed.current = calculation;
      } catch(e) {if (!canceled) setAnalysisError(message(e));}
      finally {if (!canceled) setBusy(false);}
    });
    return () => {canceled = true;};
  }, [calculation,online,showSource]);

  function pick(range: Range) {
    if (record) {setRecord(record);setChannel(channel);setGroup({record,channel,range});}
  }
  function changeRecord(id: string) {
    setGroup(null);setChecked(null);setRecord(id || null);setSourceView(null);setSnapshot(0);setShowSource(true);
  }
  const meta = metadata?.id === record ? metadata?.data : undefined;
  const extent = {start:meta?.display_start ?? 0,end:meta?.display_end ?? NaN};
  const bounds = validRange(extent) ? extent : undefined;
  const initial = bounds && live ? {...bounds,start:Math.max(bounds.start,bounds.end-defaultWindow)} : bounds;
  const viewport = sourceView?.record === record ? sourceView?.range : initial;
  const viewSelection = selected?.series ?? group?.range ?? null;
  const candidates = checked?.group === group && !checked.series && checked.catalogue.segments.length > 1 ? checked.catalogue.segments : emptySegments;
  const active = report?.calculation === calculation ? report.rows : [];
  const recordsWithActive = records.some(r => r.id === activeRecord);
  const source = showSource || !targets.length;
  const selectedRange = selected?.series;
  const selectedCount = active.find(({i}) => i === targets.at(-1)?.i)?.r.count;

  return <div className="stack stability-page">
    <header className="page-heading"><h1>稳定性分析</h1><p>从已落盘数据选区；仪表可继续采集。</p></header>
    <div className="tools stability-source-toolbar">
      <label>记录 <select value={record ?? ''} onChange={e => changeRecord(e.target.value)}>
        <option value="" disabled>选择记录</option>
        {record && record !== activeRecord && !records.some(r => r.id === record) && <option value={record}>{meta?.name ?? record}</option>}
        {activeRecord && !recordsWithActive && <option value={activeRecord}>当前采集记录</option>}
        {records.map(r => <option key={r.id} value={r.id}>{r.name}{r.id === activeRecord ? ' · 当前记录' : ''}</option>)}
      </select></label>
      <label>通道 <select aria-label="分析通道" value={channel} onChange={e => {
        const next = Number(e.target.value);setChannel(next);
        setGroup(null);setShowSource(true);
      }}><option value={0}>CH0</option><option value={1}>CH1</option></select></label>
      {record && <a className="button" href={record===activeRecord ? '#measure' : `#history?record=${encodeURIComponent(record)}`}>{record===activeRecord ? '返回测量' : '返回该历史记录'}</a>}
    </div>
    {listError && <p role="alert" className="error-text">{listError}</p>}
    {sourceError && <p role="alert" className="error-text">{sourceError}</p>}
    {!online && <p className="muted">需连接 Web 服务；仪表离线不影响历史分析。</p>}
    <div className="tools stability-tabs" role="group" aria-label="图表视图">
      <button aria-pressed={source} onClick={() => setShowSource(true)}>原始波形</button>
      {Object.entries(methods).map(([key,label]) => <button key={key} disabled={!targets.length}
        aria-pressed={!source && key===method} onClick={() => {setMethod(key as Method);setShowSource(false);}}>{label}</button>)}
      {source && live && <button disabled={!online} onClick={() => setSnapshot(n => n+1)}>取最新</button>}
    </div>
    <div className="tools stability-selection">
      {selectedRange && <span>CH{selected.group.channel} · {number(selectedRange.start)}–{number(selectedRange.end)} s{selectedCount != null && ` · ${count(selectedCount)} 样本`}</span>}
      {!pinned && selected && <button onClick={() => {setPinned(selected);setShowSource(true);}}>固定为 A</button>}
      {pinned && <><span>已固定 A：{records.find(r => r.id === pinned.group.record)?.name ?? '采集记录'} · CH{pinned.group.channel} · {number(pinned.series.start)}–{number(pinned.series.end)} s</span>
        <button onClick={() => setPinned(null)}>取消 A/B 对照</button></>}
      {group && <button onClick={() => {setGroup(null);setShowSource(true);}}>清除选区</button>}
    </div>
    {pinned && targets.length === 1 && source && <p className="muted">圈选 B，可先切换记录。</p>}
    {checking && <p role="status">正在检查选区…</p>}
    {error && <div className="tools"><p role="alert" className="error-text">{error}</p>
      <button onClick={() => setRetryCheck(n => n+1)}>重试选区</button></div>}
    {!source && analysisError && <div className="tools"><p role="alert" className="error-text">{analysisError}</p>
      <button onClick={() => setRetryResult(n => n+1)}>重试分析</button></div>}
    {source ? record && viewport && bounds
      ? <SourceWaveform key={record} record={record} channel={channel} viewport={viewport} bounds={bounds} online={online}
        onView={range => setSourceView({record,range})} selection={viewSelection} candidates={candidates} onSelect={pick}
        onSegment={series => {setChecked(old => old && ({...old,series}));setShowSource(false);}}/>
      : !sourceError && online && <p className="muted">{record ? meta ? '该记录暂无可显示样本。' : '正在读取来源波形…' : '暂无记录。先开始采集，或从历史记录打开波形。'}</p>
      : <StabilityResults key={method} active={active} method={method} window={window} setWindow={setWindow} band={band} setBand={setBand} busy={busy}/>}
    {checked && (checked.catalogue.unknown_time > 0 || checked.catalogue.invalid_records > 0) && <p className="muted">此通道全记录：未知时间 {count(checked.catalogue.unknown_time)} · 无效 {count(checked.catalogue.invalid_records)}；不计入分析。</p>}
  </div>;
}
