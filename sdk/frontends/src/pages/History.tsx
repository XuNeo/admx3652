import { useEffect, useState } from 'react';
import { Database, Download } from 'lucide-react';
import { api, message, recordPath } from '../api';
import { running, type Controller } from '../controller';
import { bytes, count, date } from '../format';
import { Scope } from '../plot/Scope';
import { validRange } from '../plot/model';
import type { Metadata, Recording } from '../types';

const statusNames: Record<string, string> = { recording: '记录中', complete: '已完成', interrupted: '已中断', incomplete: '不完整', paused: '暂停', error: '异常' };
export function History({ ctl }: { ctl: Controller }) {
  const online = ctl.connection === 'online';
  const [list, setList] = useState<Recording[] | null>(null);
  const [id, select] = useState<string | null>(() => new URLSearchParams(location.hash.split('?')[1]).get('record'));
  const [data, setData] = useState<{id: string; value: Metadata} | null>(null);
  const [listError, setListError] = useState(''), [detailError, setDetailError] = useState('');
  const [reload, refresh] = useState(0);
  const completedJob = ctl.job && !running(ctl.job) ? ctl.job.id : null;
  useEffect(() => {
    if (!online) return;
    const c = new AbortController();
    void api.records(c.signal).then(rows => {
      if (c.signal.aborted) return;
      setList(rows); setListError('');
      select(current => rows.some(r => r.id === current) ? current : null);
    }, e => { if (!c.signal.aborted) setListError(message(e)); });
    return () => c.abort();
  }, [online, reload, completedJob]);
  useEffect(() => {
    setDetailError('');
    if (!online || !id) return;
    const c = new AbortController();
    void api.record(id, c.signal).then(value => { if (!c.signal.aborted) setData({id, value}); },
      e => { if (!c.signal.aborted) setDetailError(message(e)); });
    return () => c.abort();
  }, [online, id, reload]);
  const row = list?.find(r => r.id === id);
  const meta = data?.id === id ? data?.value : undefined;
  const calibration = meta?.metadata?.calibration;
  const bounds = { start: meta?.display_start ?? 0, end: meta?.display_end ?? NaN };
  const haveBounds = validRange(bounds);
  async function remove(record: Recording) {
    if (!window.confirm(`确定永久删除记录「${record.name}」？`)) return;
    await ctl.mutate(() => api.delete(record.id));
  }
  return <div className="stack">
    <header className="page-heading"><div className="eyebrow">ARCHIVE / RECORDINGS</div><h1>历史记录</h1><p>从服务端存档查询显示区间、核对分段并导出，无需连接仪器。</p></header>
    <section className="panel card stack">
      <div className="section-line"><div><h2>记录库</h2><p className="muted"><Database size={14}/> {ctl.state?.storage.directory ?? '未取得服务端路径'} · 剩余 {bytes(ctl.state?.storage.free_bytes)}{!online && ' · 服务离线'}</p></div><button disabled={!online} onClick={() => refresh(x => x + 1)}>刷新记录</button></div>
      {listError && <p className="error-text">{listError}</p>}
      {list?.length ? <div className="table-scroll"><table><thead><tr>{['名称','建立时间','状态','样本数','占用','操作'].map(t => <th key={t}>{t}</th>)}</tr></thead><tbody>{list.map(r => <tr key={r.id} className={r.id === id ? 'selected-row' : ''}>
        <th>{r.name}</th><td>{date(r.created_ns)}</td><td>{statusNames[r.status] ?? r.status}</td><td>{count(r.records)}</td><td>{bytes(r.bytes)}</td>
        <td><div className="tools"><button aria-pressed={id === r.id} onClick={() => select(r.id)}>回放</button><button className="danger" disabled={!ctl.canWrite || ctl.state?.record_id === r.id || r.status === 'recording'} onClick={() => void remove(r)}>删除</button></div></td>
      </tr>)}</tbody></table></div> : <p className="muted">{list ? '记录库为空。' : listError ? '未能读取记录库。' : online ? '正在读取记录库…' : '需连接服务后读取记录库。'}</p>}
    </section>
    {id && row && <section className="panel card stack"><div className="section-line"><div><h2>{row.name}</h2><p className="muted mono">{id}</p></div><div className="tools">
      {online && <><a className="button" href={`${recordPath(id)}/csv`} download><Download size={15}/>CSV 全记录</a><a className="button" href={`${recordPath(id)}/download`} download><Download size={15}/>SQLite 快照</a></>}
    </div></div>
    {detailError && <p className="error-text">{detailError}</p>}
    {!meta && !detailError && <p className="muted">{online ? '正在读取记录元数据…' : '记录元数据尚未取得。'}</p>}
    {meta && !haveBounds && <p className="muted">记录元数据未提供有效的显示时间范围；可在波形中手动输入时间。</p>}
    {meta?.metadata_complete === false && <p className="muted">分段或配置元数据已截断。</p>}
    {calibration?.source === 'cached' && <p className="muted">校准：附带开采前最近一次回读（{date(calibration.updated_ns)}），不是开采时重新核验的结果。</p>}
    {calibration?.source === 'not_read' && <p className="muted">校准：未回读。此状态仅描述记录附带的信息，不影响设备输出电压。</p>}
    {meta && <details><summary>查看采集轮次与分段元数据</summary><pre>{JSON.stringify({ epochs: meta.epochs ?? null, segments: meta.segments ?? null, configs: meta.configs ?? null, metadata: meta.metadata ?? null }, null, 2)}</pre></details>}
    </section>}
    {meta && id && <Scope key={id} id={id} bounds={haveBounds ? bounds : undefined} online={online}/>}
  </div>;
}
