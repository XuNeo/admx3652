import { count, number } from '../format';
import type { Range, Statistics } from '../types';
import { duration, isRaw } from './model';

type Channel = Statistics['channels'][number];
const metrics: { label: string; value: (channel: Channel) => string }[] = [
  { label: '计数', value: ch => count(ch.count) },
  { label: '最小', value: ch => number(ch.min) },
  { label: '最大', value: ch => number(ch.max) },
  { label: '均值', value: ch => number(ch.mean) },
  { label: '标准差', value: ch => number(ch.std) },
  { label: 'RMS', value: ch => number(ch.rms) },
  { label: '跨度 / s', value: ch => number(ch.span_s) },
  { label: '分段', value: ch => count(ch.segments) },
  { label: '缺口', value: ch => count(ch.gaps) },
  { label: '完整性', value: ch => ch.complete ? '完整' : '不完整' },
];

export function Analysis({ stats, range, selected, loading, error, clear }: {
  stats: Statistics | null; range: Range | null; selected: boolean;
  loading: boolean; error: string; clear: () => void;
}) {
  return <section id="measurement-analysis" className="stats measurement-analysis" aria-label="测量分析">
    <div className="section-line"><h3>测量分析</h3>{selected && <button onClick={clear}>清除选区</button>}</div>
    <p className="muted">{range ? `${selected ? '选区' : '视窗'}：${number(range.start)} 至 ${number(range.end)} s · 时长 ${number(duration(range))} s` : '拖出时间选区，或冻结视图后查看统计。冻结不暂停采集。'}</p>
    {error && <p className="error-text">{error}</p>}{loading && <p className="muted">正在查询统计…</p>}
    {[false, true].map(raw => {
      const channels = stats?.channels.filter(ch => isRaw(ch) === raw) ?? [];
      if (!channels.length) return null;
      return <table key={String(raw)} className="analysis-table">
        <caption>{raw ? '原始 ADC 码' : '测量值'} · 区间统计</caption>
        <thead><tr><th scope="col">指标</th>{channels.map(ch => <th scope="col" key={ch.channel} data-channel={ch.channel}>CH{ch.channel}<small>{ch.unit || '—'}</small></th>)}</tr></thead>
        <tbody>{metrics.map(({label, value}) => <tr key={label}><th scope="row">{label}</th>{channels.map(ch => <td key={ch.channel} data-channel={ch.channel}>{value(ch)}</td>)}</tr>)}</tbody>
      </table>;
    })}
    <p className="analysis-note">统计使用服务端原始值或汇总，不使用显示包络。</p>
  </section>;
}
