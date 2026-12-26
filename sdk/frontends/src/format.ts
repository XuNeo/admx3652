export const STATE_NAMES = { offline: '设备离线', idle: '待机', measuring: '采集中', paused: '已暂停', calibrating: '校准中', error: '设备异常' };
export const number = (v: number | null | undefined, digits = 7) => v == null || !Number.isFinite(v) ? '—' : Number(v.toPrecision(digits)).toString();
export const count = (v: number | null | undefined) => v == null ? '—' : v.toLocaleString('zh-CN');
export const date = (ns: number | null | undefined) => ns && Number.isFinite(ns) ? new Date(ns / 1e6).toLocaleString('zh-CN', { hour12: false }) : '—';
export const bytes = (v?: number) => {
  if (v == null) return '—';
  const i = v < 1024 ? 0 : Math.min(4, Math.floor(Math.log(v) / Math.log(1024)));
  return `${number(v / (1024 ** i), 4)} ${['B', 'KiB', 'MiB', 'GiB', 'TiB'][i]}`;
};
