import { useEffect, useState } from 'react';
import { api, message } from '../api';
import { running, type Controller } from '../controller';
import { date, number } from '../format';
import { GAIN, type Calibration as CalData, type CalibrationAction } from '../types';
import { rateLabel, rateSps } from '../rates';
import { ExternalCurves, SelfCurves } from './CalCurves';

export function CalibrationPage({ ctl }: { ctl: Controller }) {
  const [data, setData] = useState<CalData | null>(null);
  const [readError, setReadError] = useState('');
  const [reload, setReload] = useState(0);
  const [channel, setChannel] = useState(0), [gain, setGain] = useState(0);
  const [reference, setReference] = useState('0');
  const [requestRate, setRequestRate] = useState('');
  const [selectedRate, setSelectedRate] = useState<number | null>(null);
  const [all, setAll] = useState(false);
  const online = ctl.connection === 'online';
  const { state, job } = ctl;
  const afterJob = job && !running(job) ? job.id : null;
  useEffect(() => {
    if (!online) return;
    const c = new AbortController();
    void api.calibration(c.signal).then(result => { if (!c.signal.aborted) { setData(result); setReadError(''); } },
      e => { if (!c.signal.aborted) setReadError(message(e)); });
    return () => c.abort();
  }, [online, reload, afterJob]);
  const measuring = state?.state === 'measuring';
  const idle = state?.state === 'idle' || state?.state === 'paused';
  const allow = ctl.canWrite && (measuring || idle);
  const ext = data?.external.find(x => x.channel === channel && x.gain === gain);
  const keys = [...new Set([...(data?.rates.map(([,actual]) => actual) ?? []), ...(data?.self.map(x => x.rate_mhz) ?? [])])].sort((a,b) => a-b);
  const rate = selectedRate ?? keys[0];
  const self = data?.self.find(x => x.channel === channel && x.rate_mhz === rate);
  const discovered = data?.rates ?? [];
  const request = discovered.find(([req]) => String(req) === requestRate)?.[0] ?? discovered[0]?.[0];
  const canRun = allow && discovered.length > 0 && (all || request !== undefined);
  const validRef = reference.trim() !== '' && Number.isInteger(+reference) && +reference >= 0 && +reference <= 10000000;
  const send = (action: CalibrationAction, confirmation?: string) => {
    if (confirmation && !window.confirm(confirmation)) return;
    if (measuring && (action.action === 'external' || action.action === 'self') && !window.confirm('校准会暂停采集并提交尾段，校准结束后保持暂停。继续？')) return;
    void ctl.mutate(() => api.calibrate(action), action.action === 'self' && action.all_rates ? 'self_all' : action.action);
  };
  return <div className="stack">
    <header className="page-heading"><div className="eyebrow">INSTRUMENT / CALIBRATION</div><h1>校准与回读</h1><p>显示最近一次读回的校准表，不把任务完成等同于设备已保存。</p></header>
    <section className="panel card">
      <div className="section-line"><div><h2>校准总览</h2><p className="muted">上次设备回读：{date(data?.updated_ns)}{!online && ' · 当前离线'}</p></div><div className="tools"><button onClick={() => setReload(x => x + 1)} disabled={!online}>重读服务缓存</button>
        <button disabled={!ctl.canWrite || !idle} onClick={() => send({ action: 'refresh', channel })}>刷新设备回读</button></div></div>
      {(readError || data?.error) && <p className="error-text">读回异常：{readError || data?.error}</p>}
      <div className="split matrix"><div><h3>外校准 · 通道与增益</h3><table><thead><tr><th>通道</th>{GAIN.map(g => <th key={g}>{g}</th>)}</tr></thead><tbody>{[0,1].map(ch => <tr key={ch}><th>CH{ch}</th>{GAIN.map((_, g) => {
        const d = data?.external.find(x => x.channel === ch && x.gain === g);
        return <td key={g}><button className="matrix-cell" aria-pressed={ch === channel && g === gain} onClick={() => { setChannel(ch); setGain(g); }}>{d?.valid ? `有效 · ${d.points.length} 点` : d?.zero_ready ? '仅零点' : d ? '未校准' : '未回读'}</button></td>;
      })}</tr>)}</tbody></table></div><div><h3>自校准 · 实际速率</h3><div className="table-scroll"><table><thead><tr><th>实际 SPS</th><th>CH0</th><th>CH1</th></tr></thead><tbody>{keys.map(r => <tr key={r}><th>{rateSps(r)}</th>{[0,1].map(ch => {
        const d = data?.self.find(x => x.channel === ch && x.rate_mhz === r);
        return <td key={ch}><button className="matrix-cell" aria-pressed={rate === r && channel === ch} onClick={() => { setSelectedRate(r); setChannel(ch); }}>{d?.valid ? '有效' : d?.points.length ? '未生效' : '无表'}</button></td>;
      })}</tr>)}</tbody></table>{!keys.length && <p className="muted">暂无速率回读。</p>}</div></div></div>
    </section>
    <div className="split cal-detail">
      <section className="panel card stack"><div className="section-line"><h2>外校准 · CH{channel}</h2><label>增益 <select value={gain} onChange={e => setGain(+e.target.value)}>{GAIN.map((g,i) => <option key={g} value={i}>{g}</option>)}</select></label></div>
        {ext && <><dl className="kv"><div><dt>零点码</dt><dd>{ext.zero_ready ? ext.zero_code : '—'}</dd></div><div><dt>基准码</dt><dd>{ext.valid ? ext.reference_code : '—'}</dd></div><div><dt>基准电压 / V</dt><dd>{ext.valid ? number(ext.reference_uv / 1e6) : '—'}</dd></div><div><dt>AZ 基线码</dt><dd>{ext.valid ? ext.az_code : '—'}</dd></div></dl><ExternalCurves data={ext}/></>}
        <form className="tools" onSubmit={e => { e.preventDefault(); if (allow && validRef) send({ action: 'external', channel, gain, reference_uv: +reference }); }}>
          <label>输入基准 / uV <input type="number" step="1" min="0" max="10000000" required value={reference} onChange={e => setReference(e.target.value)}/></label>
          <button className="primary" disabled={!allow || !validRef}>执行外校准</button>
        </form>
        <p className="muted">0 uV 用于零点；非零填入参考源的实际电压。</p>
        {!!ext?.points.length && <div className="table-scroll"><table><thead><tr><th>槽位</th><th>ADC 码</th><th>电压 / uV</th><th>操作</th></tr></thead><tbody>{ext.points.map(p => <tr key={p.slot}><td>{p.slot}</td><td>{p.code}</td><td>{p.uv}</td><td><button className="danger" disabled={!ctl.canWrite || !idle} onClick={() => send({ action: 'delete_external', channel, gain, slot: p.slot }, `删除 CH${channel} / ${GAIN[gain]} 的槽位 ${p.slot}？`)}>删除点</button></td></tr>)}</tbody></table></div>}
        <div className="tools">{[true,false].map(inl => <button key={String(inl)} className="danger" disabled={!ctl.canWrite || !idle} onClick={() => send({ action: 'clear_external', channel, gain, inl_only: inl }, `清除 CH${channel} / ${GAIN[gain]} 的${inl ? '线性修正点' : '外校准数据（含零点与基准）'}？`)}>{inl ? '清除修正点' : '清除该档外校准'}</button>)}</div>
      </section>
      <section className="panel card stack"><div className="section-line"><h2>自校准 · CH{channel}</h2><label>通道 <select value={channel} onChange={e => setChannel(+e.target.value)}><option value={0}>CH0</option><option value={1}>CH1</option></select></label></div>
        <p className="muted">{rate ? `回读表：${rateSps(rate)} SPS` : '未选择回读表'}{self ? ` · 指纹 ${self.fp} · ${self.valid ? '有效' : '未生效'}` : ' · 无表'}</p>
        {self && <><SelfCurves data={self}/><details><summary>查看十六进制定点系数与码值</summary><div className="table-scroll"><table><thead><tr><th>点</th><th>高速 Q24.8</th><th>低速 Q24.8</th><th>高速码</th><th>低速码</th></tr></thead><tbody>{self.points.map(([high,low],i) => <tr key={i}><td>{i+1}</td><td>0x{high.toString(16)}</td><td>0x{low.toString(16)}</td><td>{number(high/256,11)}</td><td>{number(low/256,11)}</td></tr>)}</tbody></table></div></details></>}
        <form className="tools" onSubmit={e => { e.preventDefault(); if (canRun) send({ action: 'self', channel, ...(all ? {all_rates: true} : {rate_mhz: request}) }); }}>
          <label className="check"><input type="checkbox" checked={all} onChange={e => setAll(e.target.checked)}/>全部速率</label>
          <label>请求采样率<select disabled={all || !discovered.length} value={request ?? ''} onChange={e => setRequestRate(e.target.value)}>
            {!discovered.length && <option value="">尚未取得设备支持速率</option>}
            {discovered.map(([req, actual]) => <option key={req} value={req}>{rateLabel({ request_mhz: req, actual_mhz: actual })}</option>)}
          </select></label>
          <button className="primary" disabled={!canRun}>执行自校准</button>
        </form>
        <div className="tools"><button className="danger" disabled={!ctl.canWrite || !idle || !rate} onClick={() => send({ action: 'clear_self', channel, rate_mhz: rate }, `删除 CH${channel} 的 ${rateSps(rate)} SPS 自校准表？`)}>清除所选速率</button>
          <button className="danger" disabled={!ctl.canWrite || !idle} onClick={() => send({ action: 'clear_self', channel, all_rates: true }, `删除 CH${channel} 的全部自校准表？`)}>清除全部速率</button></div>
      </section>
    </div>
  </div>;
}
