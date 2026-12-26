import { useEffect, useMemo, useState } from 'react';
import { api, message } from '../api';
import type { Extension, ParamValue, Transform } from '../types';

const voltage: Transform = { id: 'voltage' };
export function useMapping(online: boolean, raw?: boolean) {
  const [selected, select] = useState('voltage');
  const [resistance, setResistance] = useState('100');
  const [unit, setUnit] = useState('A');
  const [scale, setScale] = useState('1');
  const [pluginUnit, setPluginUnit] = useState('');
  const [params, setParams] = useState<Record<string, string | boolean>>({});
  const [extensions, setExtensions] = useState<Extension[]>([]);
  const [extensionError, setError] = useState('');
  useEffect(() => {
    if (!online) return;
    const c = new AbortController();
    void api.extensions(c.signal).then(data => {
      if (!c.signal.aborted) { setExtensions(data.filter(x => !['voltage','current'].includes(x.id))); setError(''); }
    }).catch(e => { if (!c.signal.aborted) setError(message(e)); });
    return () => c.abort();
  }, [online]);
  const extension = extensions.find(x => x.id === selected);
  const result = useMemo<{ transform: Transform; error: string }>(() => {
    if (raw || selected === 'voltage') return { transform: voltage, error: '' };
    if (selected === 'current') {
      const R = Number(resistance);
      if (!Number.isFinite(R) || R <= 0 || !Number.isFinite(1/R)) return { transform: voltage, error: '电阻须为有限正数' };
      const output_scale = Number(scale);
      if (!scale.trim() || !Number.isFinite(output_scale)) return { transform: voltage, error: '倍率须为有限数字' };
      return { transform: { id: selected, parameters: { resistance_ohm: R, output_scale }, ...(unit.trim() ? { unit: unit.trim() } : {}) }, error: '' };
    }
    if (!extension) return { transform: voltage, error: '映射扩展不可用' };
    const parameters: Record<string, ParamValue> = {};
    for (const [key, schema] of Object.entries(extension.parameters)) {
      const value = params[key] ?? schema.default;
      if (value === undefined || value === '') {
        if (schema.required) return { transform: voltage, error: `参数 ${key} 未填写` };
        continue;
      }
      if (schema.type === 'number' || schema.type === 'integer') {
        const n = Number(value);
        if (!Number.isFinite(n) || schema.type === 'integer' && !Number.isSafeInteger(n)) return { transform: voltage, error: `参数 ${key} 格式无效` };
        parameters[key] = n;
      } else parameters[key] = value;
    }
    return { transform: { id: selected, version: extension.version, parameters, ...(pluginUnit.trim() ? { unit: pluginUnit.trim() } : {}) }, error: '' };
  }, [extension, params, raw, selected, resistance, unit, scale, pluginUnit]);
  return { ...result, selected, controls: raw ? <span>RAW · ADC 码</span> : <>
    <label>映射 <select title={extensionError ? `无法读取扩展：${extensionError}` : undefined} value={selected} onChange={e => { select(e.target.value); setParams({}); setPluginUnit(''); }}>
      <option value="voltage">电压 V</option><option value="current">电流 I = V / R</option>
      {extensions.map(e => <option key={e.id} value={e.id}>{e.name} / {e.unit}</option>)}
    </select></label>
    {selected === 'current' && <><label>R / ohm <input className="compact" type="number" min="0" step="any" value={resistance} onChange={e => setResistance(e.target.value)} /></label>
      <label title="输出数值为 V / R × 倍率">电流倍率 <input className="compact" type="number" step="any" value={scale} onChange={e => setScale(e.target.value)} /></label>
      <label title="只改标签；更改数值请设置电流倍率">单位标签 <input className="compact" maxLength={20} value={unit} onChange={e => setUnit(e.target.value)} /></label></>}
    {extension && <label title="仅覆盖扩展输出的单位标签，不改变计算值">单位标签 <input className="compact" placeholder={extension.unit} maxLength={20} value={pluginUnit} onChange={e => setPluginUnit(e.target.value)} /></label>}
    {extension && Object.entries(extension.parameters).map(([key, schema]) => <label key={key}>{key}
      {schema.type === 'boolean' ? <select value={String(params[key] ?? schema.default ?? '')} onChange={e => setParams(p => ({ ...p, [key]: e.target.value ? e.target.value === 'true' : '' }))}><option value="">未设</option><option value="true">是</option><option value="false">否</option></select>
        : <input className="compact" type={schema.type === 'string' ? 'text' : 'number'} step={schema.type === 'integer' ? 1 : 'any'} value={String(params[key] ?? schema.default ?? '')} onChange={e => setParams(p => ({ ...p, [key]: e.target.value }))}/>}
    </label>)}
  </> };
}
