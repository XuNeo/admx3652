import { useState } from 'react';
import { CirclePause, CirclePlay, Square } from 'lucide-react';
import { api } from '../api';
import type { Controller } from '../controller';
import { bytes, count } from '../format';
import { Scope } from '../plot/Scope';
import { Readout } from '../plot/Readout';
import type { ConfigInput } from '../types';
import { validConfig } from './Config';

const quality = { bad_frames: '坏帧', gaps: '缺口', missing: '缺样', out_of_order: '乱序', unknown_config: '未知配置', app_dropped: '应用丢弃' } as const;
export function Measure({ ctl, draft }: { ctl: Controller; draft: ConfigInput }) {
  const [name, setName] = useState('电压记录');
  const { state, canWrite, connection } = ctl;
  const mode = state?.state;
  const rec = state?.record_id;
  const measuring = mode === 'measuring';
  const paused = mode === 'paused';
  const error = mode === 'error';
  const start = mode === 'idle' && !rec && !!name.trim() && validConfig(draft);
  const active = !!rec && (measuring || paused);
  const canFinish = canWrite && (error ? !!state?.device : active);
  const controls = <form className="commands tools" onSubmit={e => {
      e.preventDefault();
      if (canWrite && start) void ctl.mutate(() => api.action({ action: 'start', name: name.trim(), config: draft }));
    }}>
      <label>记录名称 <input placeholder="例如：输入噪声复测" value={name} onChange={e => setName(e.target.value)} /></label>
      <button type={active ? 'button' : 'submit'} className="primary" disabled={!canWrite || !(start || active)} onClick={active ?
        () => void ctl.mutate(() => api.action({ action: measuring ? 'pause' : 'resume' })) : undefined}>
        {measuring ? <><CirclePause size={16}/>暂停采集</> : <><CirclePlay size={16}/>开始采集</>}
      </button>
      <button type="button" className={error ? 'danger' : undefined} disabled={!canFinish} onClick={() => {
        if (error && !window.confirm(rec ? '确认停止设备并结束该记录？记录可能不完整。' : '确认停止设备输出并重新读回配置？')) return;
        void ctl.mutate(() => api.action({ action: 'finish' }));
      }}><Square size={14}/>{error ? (rec ? '停机并结束记录' : '确认停机并恢复') : '结束记录'}</button>
    </form>;
  return <div className="measurement-page">
    <h1 className="sr-only">实时测量</h1>
    {mode === 'error' && <div className="notice">设备状态异常，不能继续采集。{rec && '结束记录后，存档可能不完整。'}</div>}
    {mode === 'idle' && state?.config?.running && <div className="notice">设备正在输出但未录制。开始采集时，服务会先停止设备输出，再应用请求配置。</div>}
    {rec ? <Scope key={rec} id={rec} live={mode === 'measuring'} online={connection === 'online'} raw={state?.config?.raw}
        controls={controls} config={state?.config} acquisitionState={mode}/>
      : <section className="scope panel">
          <Readout readout={{points:[null,null],updated:null}} following={false} visible={[0,1]} fresh={false} acquisitionState={mode} config={state?.config}/>
          {controls}
          <div className="empty measurement-empty"><h2>等待采集</h2><p>直接开始采集，或修改记录名称后开始；也可从历史记录打开已有波形。</p><small>未采集时不显示模拟读数。</small></div>
        </section>}
    <footer className="acquisition-status" aria-label="采集状态">
      <span>已接收 <b>{count(state?.received)}</b></span><span>已写入 <b>{count(state?.committed)}</b></span>
      <span>剩余空间 {bytes(state?.storage.free_bytes)}</span>
      <details><summary>存储与链路详情{state?.quality && Object.values(state.quality).some(n => n > 0) ? ' · 有质量标记' : ''}</summary>
        <p className="mono">{state?.storage.directory ?? '—'}</p>
        <div className="quality">{Object.entries(quality).map(([key,label]) => <span key={key}>{label} <b>{count(state?.quality[key as keyof typeof quality])}</b></span>)}</div>
        <p>显示时间由接收锚点与段内采样时间拼接，不是硬件绝对时间。缺口不连线。</p>
      </details>
    </footer>
  </div>;
}
