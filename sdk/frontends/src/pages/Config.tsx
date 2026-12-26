import { useEffect, useState, type Dispatch, type SetStateAction } from 'react';
import { api, message } from '../api';
import type { Controller } from '../controller';
import { number } from '../format';
import { GAIN, type ConfigInput, type Gain, type SamplingRate } from '../types';
import { rateLabel, rateSps } from '../rates';
import { SOURCE_GROUPS, sourceNames } from '../source-labels';

export const DEFAULT_CONFIG: ConfigInput = { channels: 3, rate_mhz: 100000, ch0_gain: 'auto', ch1_gain: 'auto', auto_zero: true, pre_charge: true, dac_code: 128, raw: false };
export function validConfig(c: ConfigInput) {
  return Number.isInteger(c.channels) && c.channels > 0 && c.channels < 4096
    && Number.isInteger(c.rate_mhz) && c.rate_mhz >= 5000 && c.rate_mhz <= 12500000
    && (!c.pre_charge || c.auto_zero) && Number.isInteger(c.dac_code) && c.dac_code >= 0 && c.dac_code <= 255;
}

export function ConfigPage({ ctl, draft, setDraft }: { ctl: Controller; draft: ConfigInput; setDraft: Dispatch<SetStateAction<ConfigInput>> }) {
  const {state} = ctl;
  const [rates, setRates] = useState<SamplingRate[]>([]);
  const [rateError, setRateError] = useState('');
  const online = ctl.connection === 'online';
  useEffect(() => {
    if (!online) return;
    const cancel = new AbortController();
    void api.rates(cancel.signal).then(data => {
      if (!cancel.signal.aborted) { setRates(data); setRateError(''); }
    }, error => { if (!cancel.signal.aborted) setRateError(message(error)); });
    return () => cancel.abort();
  }, [online]);
  const listed = rates.some(rate => rate.request_mhz === draft.rate_mhz);
  const actual = state?.config, requested = state?.requested_config;
  const set = <K extends keyof ConfigInput>(key: K, value: ConfigInput[K]) => setDraft(d => ({ ...d, [key]: value }));
  const allowed = ctl.canWrite && (state?.state === 'idle' || state?.state === 'paused');
  return <div className="stack">
    <header className="page-heading"><div className="eyebrow">INSTRUMENT / SETUP</div><h1>采集配置</h1><p>以完整参数集提交，不用设备实际速率覆盖请求速率。</p></header>
    <div className="split">
      <section className="panel card"><h2>待提交参数</h2>
        <form className="stack" onSubmit={e => { e.preventDefault(); if (allowed && validConfig(draft)) void ctl.mutate(() => api.action({action: 'configure', config: draft})); }}>
          {SOURCE_GROUPS.map((group, index) => <fieldset key={group.name} aria-describedby={`source-description-${index}`}>
            <legend>{group.name}</legend>
            <div className="channel-grid">{group.sources.map(source => <label key={source.bit} className="check">
              <input type="checkbox" checked={Boolean(draft.channels & (1 << source.bit))}
                onChange={() => set('channels', draft.channels ^ (1 << source.bit))}/>{source.name}
            </label>)}</div>
            <p id={`source-description-${index}`} className="muted">{group.description}</p>
          </fieldset>)}
          <div className="form-grid">
            <label>请求采样率<select value={draft.rate_mhz} onChange={e => set('rate_mhz', Number(e.target.value))}>
              {!listed && <option value={draft.rate_mhz}>{rateSps(draft.rate_mhz)} SPS（当前请求）</option>}
              {rates.map(rate => <option key={rate.request_mhz} value={rate.request_mhz}>{rateLabel(rate)}</option>)}
            </select></label>
            <label>DAC 码<input type="number" min={0} max={255} step={1} required value={Number.isNaN(draft.dac_code) ? '' : draft.dac_code} onChange={e => set('dac_code', e.target.valueAsNumber)}/></label>
            {(['ch0_gain', 'ch1_gain'] as const).map((key,i) => <label key={key}>CH{i} 增益<select value={draft[key]} onChange={e => set(key, e.target.value as Gain)}>{(['auto', ...GAIN] as const).map(g => <option key={g} value={g}>{g === 'auto' ? '自动' : g}</option>)}</select></label>)}
          </div>
          {rateError && <p className="error-text">采样率列表读取失败：{rateError}；保留当前请求值。</p>}
          <div className="tools">{([['auto_zero','自动归零'],['pre_charge','预充电'],['raw','RAW 原始 ADC 码']] as const).map(([key,label]) =>
            <label key={key} className="check"><input type="checkbox" checked={draft[key]} disabled={key === 'pre_charge' && !draft.auto_zero} onChange={e => {
              if (key === 'auto_zero' && !e.target.checked) setDraft(d => ({ ...d, auto_zero: false, pre_charge: false }));
              else set(key, e.target.checked);
            }}/>{label}</label>)}</div>
          <div className="tools"><button className="primary" disabled={!allowed || !validConfig(draft)}>提交完整配置</button><button type="button" disabled={!requested} onClick={() => { if (requested) setDraft({ ...requested }); }}>恢复已请求值</button></div>
          {!allowed && <p className="muted">提交需持有控制权，且设备处于待机或暂停。</p>}
        </form>
      </section>
      <section className="panel card"><h2>设备回读</h2><div className="table-scroll"><table><thead><tr><th>字段</th><th>已请求</th><th>实际生效</th></tr></thead><tbody>
        <tr><th>采样率 / SPS</th><td>{rateSps(requested?.rate_mhz)}</td><td>{rateSps(actual?.rate_mhz)}</td></tr>
        <tr><th>周期 / ns</th><td>—</td><td>{number(actual?.period_ns)}</td></tr>
        <tr><th>采集源</th><td style={{ whiteSpace: 'normal' }}>{sourceNames(requested?.channels)}</td><td style={{ whiteSpace: 'normal' }}>{sourceNames(actual?.channels)}</td></tr>
        <tr><th>通道掩码</th><td>{mask(requested?.channels)}</td><td>{mask(actual?.channels)}</td></tr>
        <tr><th>CH0 增益</th><td>{requested?.ch0_gain ?? '—'}</td><td>{actual ? `${actual.ch0_auto_gain ? '自动 / ' : ''}${GAIN[actual.ch0_gain] ?? '—'}` : '—'}</td></tr>
        <tr><th>CH1 增益</th><td>{requested?.ch1_gain ?? '—'}</td><td>{actual ? `${actual.ch1_auto_gain ? '自动 / ' : ''}${GAIN[actual.ch1_gain] ?? '—'}` : '—'}</td></tr>
        <tr><th>DAC 码</th><td>{requested?.dac_code ?? '—'}</td><td>{actual?.dac_code ?? '—'}</td></tr>
        {([['auto_zero','自动归零'],['pre_charge','预充电'],['raw','RAW']] as const).map(([key,label]) => <tr key={key}><th>{label}</th><td>{flag(requested?.[key])}</td><td>{flag(actual?.[key])}</td></tr>)}
        <tr><th>配置代次</th><td>—</td><td>{actual?.generation ?? '—'}</td></tr>
      </tbody></table></div></section>
    </div>
  </div>;
}
function flag(v?: boolean) { return v == null ? '—' : v ? '开启' : '关闭'; }
function mask(v?: number) { return v == null ? '—' : `0x${v.toString(16).toUpperCase()}`; }
