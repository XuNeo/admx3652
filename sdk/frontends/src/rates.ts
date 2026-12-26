import type { SamplingRate } from './types';

// Display conversion only. The select value and payload retain canonical
// request_mhz (configuration/run) or actual_mhz (self-table identity).
export function rateSps(mhz: number | null | undefined): string {
  if (mhz == null || !Number.isFinite(mhz)) return '—';
  return String(mhz / 1000);
}

export function rateLabel(rate: SamplingRate): string {
  const request = `${rateSps(rate.request_mhz)} SPS`;
  return rate.request_mhz === rate.actual_mhz ? request : `${request}（实际 ${rateSps(rate.actual_mhz)} SPS）`;
}
