import type { Range, Waveform } from '../types';

export const MIN_SPAN = 0.000001;
export const duration = ({start, end}: Range) => end - start;
export const validRange = (r: Range) => Number.isFinite(r.start) && Number.isFinite(r.end) && duration(r) >= MIN_SPAN;
export function zoom(r: Range, fraction: number, delta: number, minSpan = MIN_SPAN): Range {
  const f = Math.max(0, Math.min(1, fraction));
  const span = duration(r);
  const anchor = r.start + span * f;
  const width = Math.max(minSpan, Math.min(1e12, span * Math.exp(Math.max(-2, Math.min(2, delta * .002)))));
  return {start: anchor - width * f, end: anchor + width * (1 - f)};
}
export const ordered = (a: number, b: number): Range => ({start: Math.min(a, b), end: Math.max(a, b)});

// Paint missing time as a gap, not interpolated samples. Independent channel
// timestamps stay independent; undefined is just padding for uPlot alignment.
export const isRaw = (series: { raw?: boolean; unit: string }) => series.raw ?? series.unit === 'code';
export type Aligned = [number[], ...(number | null | undefined)[][]];
export function aligned(wave: Waveform): Aligned {
  const maps = Array.from({length: 4}, () => new Map<number, number | null>());
  const gaps: Range[][] = maps.map(() => []);
  for (const series of wave.channels) {
    if (series.channel !== 0 && series.channel !== 1) continue;
    const index = series.channel + (isRaw(series) ? 2 : 0);
    const map = maps[index];
    let previous: number | undefined;
    for (const {x, y} of series.segments) {
      if (!x.length) continue;
      if (previous !== undefined && x[0] > previous) {
        const mid = previous + (x[0] - previous) / 2;
        if (mid > previous && mid < x[0]) map.set(mid, null);
        gaps[index].push({ start: previous, end: x[0] });
      }
      for (let i = 0; i < x.length; i++) map.set(x[i], y[i]);
      previous = x[x.length - 1];
    }
  }
  const time = [...new Set(maps.flatMap(map => [...map.keys()]))].sort((a, b) => a - b);
  return [time, ...maps.map((map, i) => {
    let gap = 0;
    return time.map(t => {
      while (gap < gaps[i].length && gaps[i][gap].end <= t) gap++;
      // Alignment points from other series inside a real gap must be null
      // as well, so uPlot clips the full gap, not just its midpoint.
      return gap < gaps[i].length && gaps[i][gap].start < t ? null : map.get(t);
    });
  })];
}

export class WaveCache {
  private entries = new Map<string, { data: Waveform; size: number }>();
  bytes = 0;
  private limit: number;
  constructor(limit = 4 * 1024 * 1024) { this.limit = limit; }
  get(key: string) {
    const entry = this.entries.get(key);
    if (!entry) return;
    this.entries.delete(key);
    this.entries.set(key, entry);
    return entry.data;
  }
  put(key: string, data: Waveform) {
    // Conservative accounting for JS containers, arrays, and numeric elements.
    const size = key.length * 2 + 512 + data.channels.reduce((sum, ch) => sum + 256 + ch.unit.length * 2
      + ch.segments.reduce((n, seg) => n + 256 + 16 * (seg.x.length + seg.y.length), 0), 0);
    const old = this.entries.get(key);
    if (old) { this.entries.delete(key); this.bytes -= old.size; }
    if (size > this.limit) return;
    for (const [id, entry] of this.entries) {
      if (this.bytes + size <= this.limit) break;
      this.entries.delete(id);
      this.bytes -= entry.size;
    }
    this.entries.set(key, {data, size});
    this.bytes += size;
  }
}

export type VisiblePoint = { at: number; value: number; unit: string; source: 'saved' | 'envelope' };
// Prefer the last committed valid sample supplied by the backend. Only older
// responses lacking latest may fall back to an explicitly labelled envelope.
export function visibleEndpoints(wave: Waveform, range: Range): (VisiblePoint | null)[] {
  const points: (VisiblePoint | null)[] = [null, null];
  const saved: (VisiblePoint | null)[] = [null, null];
  for (const { channel, segments, unit, latest } of wave.channels) {
    if (channel !== 0 && channel !== 1) continue;
    if (latest !== undefined) {
      if (latest && Number.isFinite(latest.time) && Number.isFinite(latest.value) &&
          latest.time >= range.start && latest.time < range.end &&
          (saved[channel] == null || latest.time > saved[channel].at)) {
        saved[channel] = { at: latest.time, value: latest.value, unit, source: 'saved' };
      }
      // null means no valid committed sample. A new viewport that excludes the
      // returned endpoint needs its own response, not a min/max substitution.
      continue;
    }
    for (const { x, y } of segments) {
      let lo = 0, hi = Math.min(x.length, y.length);
      while (lo < hi) {
        const mid = (lo + hi) >>> 1;
        if (x[mid] < range.end) lo = mid + 1;
        else hi = mid;
      }
      const i = lo - 1;
      if (i >= 0 && x[i] >= range.start && Number.isFinite(x[i]) && Number.isFinite(y[i]) &&
          (points[channel] == null || x[i] > points[channel].at)) {
        points[channel] = { at: x[i], value: y[i], unit, source: 'envelope' };
      }
    }
  }
  return points.map((point, channel) => saved[channel] ?? point);
}

// Analysis uses half-open bounds; include the displayed endpoint, but not
// samples committed after the captured waveform snapshot.
export function recordedRange(wave: Waveform, channel: number): Range | null {
  const point = visibleEndpoints(wave, wave)[channel];
  const end = point && (Math.round(point.at * 1e9) + 1) / 1e9;
  return end == null ? null : { start: Math.max(0, wave.start), end: Math.min(wave.end, end) };
}

export function clipRange(range: Range, bounds: Range | null): Range | null {
  if (!bounds) return null;
  const clipped = { start: Math.max(bounds.start, range.start), end: Math.min(bounds.end, range.end) };
  return validRange(clipped) ? clipped : null;
}
