import { useEffect, useLayoutEffect, useRef, useState } from 'react';
import { Crosshair, Hand } from 'lucide-react';
import { createChart, type Chart } from './chart';
import { WaveFeed, type FeedState } from './feed';
import { clipRange, duration, recordedRange, validRange } from './model';
import { number } from '../format';
import type { Range, View } from '../types';
import type { SeriesInfo } from '../stability-types';

const voltage = {id:'voltage'};
const segmentText = (s: SeriesInfo) => `${number(s.start)}–${number(s.end)} s · ${s.sps ? `${number(s.sps)} SPS` : '采样周期未知'}${s.gap ? ' · 缺口后' : ''}`;

// Analysis owns its view and selection. This component uses the same chart
// and read-only feed as measurement, without mounting any device controls.
export function SourceWaveform({record, channel, viewport, bounds, online, onView, selection, candidates, onSelect, onSegment}: {
  record: string; channel: number; viewport: Range; bounds: Range; online: boolean;
  onView: (range: Range) => void; selection: Range | null; candidates: SeriesInfo[];
  onSelect: (range: Range) => void; onSegment: (series: SeriesInfo) => void;
}) {
  const chartHost = useRef<HTMLDivElement>(null);
  const chart = useRef<Chart>(null);
  const feed = useRef<WaveFeed>(null);
  const committed = useRef<Range | null>(null);
  const gestureBounds = useRef<Range | null>(null);
  const viewChanged = useRef(onView); viewChanged.current = onView;
  const select = useRef(onSelect); select.current = onSelect;
  const choose = useRef(onSegment); choose.current = onSegment;
  const mode = useRef<'roi' | 'pan'>('roi');
  const [tool,setTool] = useState(mode.current);
  const [pixels,setPixels] = useState(1000);
  const [status,setStatus] = useState<{name:FeedState; detail?:string}>({name:'等待数据'});
  const [hasData,setHasData] = useState(false);

  useLayoutEffect(() => {
    const plot = createChart(chartHost.current!, (r, action) => {
      if (action === 'pan') gestureBounds.current = committed.current;
      viewChanged.current(r);
    }, r => {
      const range = clipRange(r, gestureBounds.current);
      if (range) select.current(range);
    }, () => mode.current, setPixels, 'plot');
    chart.current = plot;
    return () => { plot.destroy(); chart.current = null; };
  }, []);

  useLayoutEffect(() => {
    committed.current = gestureBounds.current = null;
    chart.current?.clear(); chart.current?.resetY();
    chart.current?.show([channel]);
    setHasData(false);
    setStatus({name:'等待数据'});
    const reader = new WaveFeed(record, wave => {
      committed.current = recordedRange(wave, channel);
      setHasData(committed.current !== null);
      chart.current?.paint(wave);
    }, (name,detail) => setStatus(old => old.name === name && old.detail === detail ? old : {name,detail}));
    feed.current = reader;
    return () => { reader.stop(); feed.current = null; };
  }, [record,channel]);

  useLayoutEffect(() => { chart.current?.viewport(viewport); }, [viewport]);
  useLayoutEffect(() => { chart.current?.roi(selection); }, [selection]);
  useLayoutEffect(() => {
    chart.current?.regions(candidates.map((s,i) => ({...s, label:String(i+1),
      title:`连续段 ${i+1} · ${segmentText(s)}`, choose:s.sps ? () => choose.current(s) : undefined})));
  }, [candidates]);

  useEffect(() => {
    // Panning or zooming must not extend the snapshot into subsequent writes.
    const range = {start:Math.max(viewport.start,bounds.start),end:Math.min(viewport.end,bounds.end)};
    const intersects = range.end > range.start;
    if (!intersects) {
      committed.current = null;
      setHasData(false);
      chart.current?.clear();
      setStatus({name:'已更新'});
    }
    const view: View = {...range,pixels,channels:[channel],transform:voltage};
    feed.current?.set({view,follow:false,enabled:online && intersects,allowOfflineCache:!online && intersects});
  }, [record,channel,online,bounds.start,bounds.end,viewport,pixels]);

  return <section className="scope panel" aria-label="分析来源波形">
    <div className="scope-options tools">
      <button aria-pressed={tool==='roi'} onClick={() => { mode.current='roi';setTool('roi'); }}><Crosshair size={15}/>选区</button>
      <button aria-pressed={tool==='pan'} onClick={() => { mode.current='pan';setTool('pan'); }}><Hand size={15}/>平移</button>
      <button onClick={() => chart.current?.resetY()}>Y 自动</button>
      <button disabled={!validRange(bounds)} onClick={() => onView(bounds)}>快照全范围</button>
      {selection && <button onClick={() => onView(selection)}>定位到选区</button>}
      <span className={`feed-state${status.name==='已更新' ? ' fresh' : ''}`} title={status.detail}>{status.name}</span>
    </div>
    <div className="chart-host stability-graph stability-source-plot" ref={chartHost}/>
    {candidates.length > 0 && <div className="scope-foot stability-segments">
      <strong>选区跨越连续段，请在图中点选编号。</strong>
      <details><summary>连续段列表</summary><div className="tools">
        {candidates.map((s,i) => <button key={s.series} disabled={!s.sps} onClick={() => onSegment(s)}>{i+1} · {segmentText(s)}</button>)}
      </div></details>
    </div>}
    <div className="scope-foot"><span>{selection ? `选区 ${number(selection.start)}–${number(selection.end)} s · ${number(duration(selection))} s`
      : !hasData && status.name === '已更新' ? `当前视窗没有 CH${channel} 的有效样本` : '在波形上拖动，框选要分析的数据'}</span>
      <span>图内滚轮缩放 X · Shift + 滚轮缩放 Y · 图外滚动页面</span></div>
  </section>;
}
