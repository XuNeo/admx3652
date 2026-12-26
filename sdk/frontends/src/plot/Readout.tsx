import { number } from '../format';
import { COLORS } from './chart';
import type { VisiblePoint } from './model';
import { GAIN, type Config, type State } from '../types';

const time = new Intl.DateTimeFormat('zh-CN', { hour: '2-digit', minute: '2-digit', second: '2-digit', hour12: false });
export type SnapshotReadout = { points: (VisiblePoint | null)[]; updated: number | null };

export function Readout({ readout, following, visible, fresh, config, acquisitionState }: {
  readout: SnapshotReadout; following: boolean; visible: number[]; fresh: boolean; config?: Config | null; acquisitionState?: State['state'];
}) {
  const shown = readout.points.filter((p, ch) => p && visible.includes(ch));
  const saved = shown.some(p => p?.source === 'saved');
  const envelope = shown.some(p => p?.source === 'envelope');
  const heading = !shown.length ? '通道读数' : envelope && !saved ? '包络末点' : following ? '最新已存样本' : acquisitionState && acquisitionState !== 'measuring' ? '保持读数' : '历史视窗末样本';
  const status = !fresh && shown.length > 0 ? '数据陈旧 · 非实时'
    : acquisitionState === 'paused' ? '保持值 · 采集已暂停'
    : acquisitionState === 'calibrating' ? '保持值 · 校准中'
    : acquisitionState === 'error' || acquisitionState === 'offline' ? '数据陈旧 · 设备不可用'
    : !following && acquisitionState === 'measuring' ? '保持视图 · 后台仍在采集' : null;
  return <section className="scope-readout" aria-label="通道读数">
    <div className="section-line"><h3>{heading}</h3>
      <span>{status && <b className="readout-status">{status} · </b>}界面更新：{readout.updated == null ? '—' : time.format(readout.updated)}{!fresh && readout.updated != null && ' · 待刷新'}</span>
    </div>
    <div className="scope-readout-values">
      {COLORS.map((color, ch) => {
        const point = visible.includes(ch) ? readout.points[ch] : null;
        return <div className="scope-reading" key={ch} aria-label={`CH${ch} 读数`} style={{ borderColor: color }}>
          <span style={{ color }}>CH{ch}</span>
          {point ? <><strong>{number(point.value, 9)}</strong><span>{point.unit || '无单位'}</span><small>{point.source === 'saved' ? '已存有效样本' : '包络末点'} · 记录时间 {number(point.at, 10)} s</small></>
            : <strong>{visible.includes(ch) ? '—' : '已隐藏'}</strong>}
          {config && <div className="reading-config" aria-label={`CH${ch} 当前配置`}>
            <span title="当前设备配置，不代表历史样本所属配置">当前档位 {GAIN[ch === 0 ? config.ch0_gain : config.ch1_gain] ?? '—'}{(ch === 0 ? config.ch0_auto_gain : config.ch1_auto_gain) && ' / 自动'}</span>
            <span>{number(config.rate_mhz / 1000)} SPS（ADC）</span><span>AZ {config.auto_zero ? '开' : '关'}</span>
          </div>}
        </div>;
      })}
    </div>
    {envelope && <small>旧响应未提供真实末样本；标为“包络末点”的读数不代表最后采集样本，也不是选区均值。</small>}
  </section>;
}
