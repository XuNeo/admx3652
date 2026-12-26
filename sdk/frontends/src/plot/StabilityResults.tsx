import { useMemo, useState } from 'react';
import { count, number } from '../format';
import { StabilityPlot, type Trace } from './StabilityPlot';
import { COLORS } from './chart';
import { GAIN, type Range } from '../types';
import type { Method, Result } from '../stability-types';

export const methods = {trend:'趋势与漂移', allan:'平均稳定性', spectrum:'频谱与带内噪声'} as const;
const marks = [50,100];
const noMarks: number[] = [];

export function StabilityResults({active, method, window, setWindow, band, setBand, busy}: {
  active: {r:Result; i:number}[]; method: Method; window: number; setWindow:(window:number)=>void;
  band: Range; setBand:(range:Range)=>void; busy:boolean;
}) {
  const [relative,setRelative] = useState(true);
  const [reference,setReference] = useState('');
  const [selected,setSelected] = useState<Range | null>(null);
  const raw = active[0]?.r.raw;
  const mixed = active.some(({r}) => r.raw !== raw);
  const absolute = method === 'trend' && !relative;
  const unit = raw ? 'code' : absolute ? 'V' : 'uV';
  const ppm = +reference !== 0 && Number.isFinite(+reference) ? Math.abs(+reference) : null;
  const traces = useMemo<Trace[]>(() => mixed ? [] : active.flatMap(({r,i}) => {
    const series = (label: string, points: [number[],number[]], average = false): Trace => ({
      label:`${i ? 'B' : 'A'} · CH${r.channel} ${label}`,ch:r.channel,
      dash:average ? (i ? [7,3,2,3] : [2,3]) : i ? [7,3] : undefined,
      x:points[0], y:points[1].map(v => r.method === 'trend' && absolute ? v+r.data.mean : v*(r.raw ? 1 : 1e6)),
    });
    if (r.method === 'trend') return [series(absolute ? '原始读数' : '相对均值',r.data.deviation),series('分块均值',r.data.averages,true)];
    if (r.method === 'allan') {
      const points = r.data.points.filter(p => p.deviation > 0);
      return [series('Allan', [points.map(p => p.seconds), points.map(p => p.deviation)])];
    }
    return r.data.error ? [] : [series('噪声密度',r.data.density)];
  }).filter(t => t.x.length > 0), [mixed,active,absolute]);
  return <section className="stack" aria-label="稳定性结果">
    <section className="scope panel stability-chart" aria-label={methods[method]}>
      <div className="scope-options tools stability-result-options">
          <label>参考电压 / V <input type="number" step="any" value={reference} placeholder="可选，用于 ppm" onChange={e=>setReference(e.target.value)}/></label>
          {method === 'trend' && <>
            <label>分块均值 <select value={window} onChange={e=>setWindow(+e.target.value)}>{[1,10,60].map(t => <option key={t} value={t}>{t} s</option>)}</select></label>
            <label>趋势显示 <select value={relative ? 'relative' : 'absolute'} onChange={e=>{setRelative(e.target.value==='relative');setSelected(null);}}>
              <option value="relative">相对区间均值</option><option value="absolute">原始数值</option>
            </select></label>
          </>}
          {method === 'spectrum' && <>
            <label>频带起点 / Hz <input type="number" min="0" step="any" required value={band.start} onChange={e=>setBand({...band,start:+e.target.value})}/></label>
            <label>频带终点 / Hz <input type="number" min="0" step="any" required value={band.end} onChange={e=>setBand({...band,end:+e.target.value})}/></label>
          </>}
      </div>
      {traces.length ? <StabilityPlot traces={traces} xLabel={method==='trend' ? '距段内首样本 / s' : method==='allan' ? '平均时间 / s' : '频率 / Hz'}
        yLabel={method==='spectrum' ? `${unit}/√Hz` : unit} log={method==='allan'} marks={method==='spectrum' ? marks : noMarks}
        onSelect={method==='spectrum' ? setSelected : undefined}/>
        : <div className="chart-host stability-graph stability-graph-empty" role="status">{busy ? '正在分析已提交样本…'
          : mixed ? '电压值和 RAW 码单位不同，仅分别列出指标。' : '当前没有可绘制的结果。'}</div>}
      <div className="scope-foot">{traces.map(t=><span className="stability-legend" key={t.label}>
        <svg width="27" height="9" aria-hidden="true"><line x1="0" x2="27" y1="4" y2="4" stroke={COLORS[t.ch]} strokeWidth="2" strokeDasharray={t.dash?.join(' ')}/></svg>
        {t.label}</span>)}
        <span>图内滚轮缩放 X · Shift + 滚轮缩放 Y · 图外滚动页面</span></div>
      {selected && method === 'spectrum' && <div className="scope-foot tools"><span>{number(selected.start)} 至 {number(selected.end)}</span>
        <button type="button" disabled={busy} onClick={() => {setBand({start:Math.max(0,selected.start),end:selected.end});setSelected(null);}}>将选区设为积分频带</button></div>}
    </section>
    <div className="split stability-results">{active.map(({r,i})=>{
      const value = (v: number | null) => v == null ? '—' : r.raw ? `${number(v)} code`
        : `${number(v*1e6)} uV${ppm ? ` · ${number(v*1e6/ppm)} ppm` : ''}`;
      return <section className="panel card stack" key={i}>
      <h2>{i ? 'B' : 'A'} · CH{r.channel} · {methods[method]}</h2>
      <p className="muted">#{r.segment} · {number(r.start)}–{number(r.end)} s · {count(r.count)} 样本 · {number(r.sps)} SPS/通道 · 修订 {r.revision}</p>
      <p className="muted">档位 {GAIN[r.gain ?? -1] ?? '未知'} · AZ {r.az == null ? '未知' : r.az ? '开' : '关'} · 预充电 {r.pre_charge == null ? '未知' : r.pre_charge ? '开' : '关'} · {r.raw ? 'RAW' : '设备电压'}</p>
      <table><tbody>
        {r.method==='trend' && <>
          <Metric name="均值 / 趋势基线" value={`${number(r.data.mean,10)} ${r.raw ? 'code' : 'V'}`}/>
          <Metric name="标准差 / 峰峰值" value={`${value(r.data.std)} / ${value(r.data.peak_to_peak)}`}/>
          <Metric name="线性斜率" value={r.data.slope == null ? '—' : `${number(r.data.slope*(r.raw?1:1e6))} ${r.raw?'code':'uV'}/min`}/>
          <Metric name="首尾等长窗口均值差" value={value(r.data.head_tail)}/>
          <Metric name={`${number(r.data.window_s)} s 分块均值峰峰值 · ${r.data.windows} 块`} value={value(r.data.block_peak_to_peak)}/>
        </>}
        {r.method==='allan' && <>
          <Metric name="估计方式" value={r.data.error ?? '重叠 Allan 偏差 · 未去趋势 · 长时间端至少 10 个独立窗口'}/>
          {[1,10,100].map(s => {
            const p = r.data.points.find(p=>Math.abs(p.seconds-s) <= .5/(r.sps ?? 1)+1e-12);
            return <Metric key={s} name={`${s} s 平均`} value={p ? `${value(p.deviation)} · 实际 ${number(p.seconds)} s · ${count(p.pairs)} 对` : '记录太短或采样周期不支持'}/>;
          })}
          <Metric name="可用平均时间上限" value={r.data.points.length ? `${number(r.data.points.at(-1)?.seconds)} s` : '—'}/>
        </>}
        {r.method==='spectrum' && (r.data.error ? <Metric name="频谱不可用" value={r.data.error}/> : <>
          <Metric name="频谱参数" value={`Hann · 50% 重叠 · ${r.data.windows} 窗 · 分辨率 ${number(r.data.resolution)} Hz · 奈奎斯特 ${number(r.data.nyquist)} Hz`}/>
          <Metric name={`${number(r.data.band.start)}–${number(r.data.band.end)} Hz RMS`} value={r.data.band.error ?? value(r.data.band.rms)}/>
          <Metric name="0.1–10 Hz RMS" value={r.data.low_frequency.error ?? value(r.data.low_frequency.rms)}/>
          <Metric name="0.1–10 Hz 峰峰值" value={r.data.low_frequency.peak_to_peak ?
            `中位 ${value(r.data.low_frequency.peak_to_peak.median)} · 最大 ${value(r.data.low_frequency.peak_to_peak.maximum)} · ${r.data.low_frequency.peak_to_peak.windows} 个 ${number(r.data.low_frequency.peak_to_peak.window_s)} s 数字带限窗口` : r.data.low_frequency.error ?? '有效窗口不足'}/>
        </>)}
      </tbody></table>
    </section>;})}</div>
    <p className="muted">仅使用已落盘样本和设备采样周期，不跨缺口或换档拼接。{ppm && ` ppm 以 ${reference} V 归一化。`} 频谱峰和短接对照不能单独证明噪声来源。</p>
  </section>;
}
function Metric({name,value}: {name:string;value:string}) {
  return <tr><th scope="row">{name}</th><td>{value}</td></tr>;
}
