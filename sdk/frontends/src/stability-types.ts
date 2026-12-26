import type { Range } from './types';

export type Method = 'trend' | 'allan' | 'spectrum';
export type AnalyzeRequest = Range & { channel: number; series?: number; method?: Method; window?: number; low?: number; high?: number };
export type SeriesInfo = Range & {
  series: number; segment: number; epoch: number; raw: boolean; gap?: boolean;
  sps: number | null; gain: number | null; az: boolean | null; pre_charge: boolean | null; generation: number | null;
};
export type Catalogue = { revision: number; end: number; segments: SeriesInfo[]; unknown_time: number; invalid_records: number };
type Points = [number[], number[]];
export type Trend = { mean: number; std: number; peak_to_peak: number; slope: number;
  window_s: number; windows: number; head_tail: number | null; block_peak_to_peak: number | null;
  deviation: Points; averages: Points };
export type Allan = { error: string | null; points: { seconds: number; deviation: number; pairs: number; windows: number }[] };
export type Band = { rms: number | null; error: string | null };
export type Spectrum = { error: string | null; nyquist: number; resolution: number; windows: number; density: Points;
  band: Band & Range; low_frequency: Band & { peak_to_peak: { window_s: number; windows: number; median: number; maximum: number } | null } };
export type Result = SeriesInfo & { channel: number; revision: number; count: number; span_s: number } & (
  { method: 'trend'; data: Trend } | { method: 'allan'; data: Allan } | { method: 'spectrum'; data: Spectrum });
