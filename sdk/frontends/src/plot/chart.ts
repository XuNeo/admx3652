import uPlot from 'uplot';
import type { Range, Waveform } from '../types';
import { aligned, duration, isRaw, ordered, validRange, zoom } from './model';

export const COLORS = ['#77e4d3', '#f5b76d'];
const tickValues: uPlot.Axis.DynamicValues = (_u, splits, _idx, _space, increment) => splits.map(v => {
  if (v == null) return '';
  const decimals = Math.max(0, Math.ceil(-Math.log10(increment || 1)));
  if (Math.abs(v) >= 1e9 || decimals > 8) {
    const digits = Math.max(2, Math.min(14, decimals + Math.floor(Math.log10(Math.abs(v) || 1))));
    return v.toExponential(digits).replace(/\.?0+(?=e)/, '');
  }
  return v.toFixed(decimals);
});
const axes = { values: tickValues, stroke: '#a5bec5', grid: { stroke: '#29434a' }, ticks: { stroke: '#29434a' }, font: '12px ui-monospace, monospace' };
export type Chart = {
  range: () => Range; viewport: (r: Range) => void; paint: (wave: Waveform, r?: Range) => void;
  show: (channels: number[]) => void; roi: (r: Range | null) => void; resetY: () => void; clear: () => void;
  regions: (ranges: PlotRegion[]) => void;
  width: () => number; destroy: () => void;
};
type PlotRegion = Range & { label: string; title: string; choose?: () => void };

export function createChart(host: HTMLElement, onView: (r: Range, action: 'zoom' | 'pan') => void, onROI: (r: Range) => void,
  mode: () => 'roi' | 'pan', onWidth: (width: number) => void, wheelArea: 'chart' | 'plot' = 'chart'): Chart {
  const fixedY: Record<string, Range | null> = { y: null, raw: null };
  let visible = [0, 1];
  let present = [false, false, false, false];
  let data: uPlot.AlignedData = [[], [], [], [], []];
  const hasVoltage = () => visible.some(ch => present[ch]);
  const hasRaw = () => visible.some(ch => present[ch + 2]);
  const mixed = () => hasVoltage() && hasRaw();
  const scale = (key: string): uPlot.Scale => ({ range: (_plot, low, high) => {
    if (key === 'raw' && !mixed()) return [null, null];
    if (fixedY[key]) return [fixedY[key].start, fixedY[key].end];
    if (!Number.isFinite(low) || !Number.isFinite(high) || low > high) return [0, 1];
    const pad = (high - low || Math.abs(high) || 1) * .08;
    return [low - pad, high + pad];
  } });
  const u = new uPlot({
    width: Math.max(240, host.clientWidth), height: Math.max(240, host.clientHeight),
    scales: { x: { time: false }, y: scale('y'), raw: scale('raw') },
    legend: { show: false }, cursor: { drag: { x: false, y: false, setScale: false } },
    axes: [{ ...axes, label: '记录显示时间 / s', labelSize: 22 },
      { ...axes, size: 89, filter: (_u, ticks) => hasVoltage() || hasRaw() ? ticks : [] },
      { ...axes, scale: 'raw', side: 1, size: 84, stroke: '#daa974', grid: { show: false } }],
    series: [{}, ...[0,1,2,3,4,5].map(i => ({ stroke: COLORS[i % 2], width: 1.4, scale: i === 2 || i === 3 ? 'raw' : 'y',
      dash: i < 2 ? undefined : [5,3], spanGaps: false, show: false,
      // Envelope already has up to two vertices per pixel; use markers for
      // sparse views only, not thousands of redundant circles per frame.
      points: { show: (_u: uPlot, _series: number, first: number, last: number) => last - first <= 2, size: 3, width: 0, fill: COLORS[i % 2] } }))],
  }, [[], [], [], [], [], [], []], host);
  // RAW-only shares the primary axis; mixed data gets a separate scale.
  let lastDomain = '';
  const updatePlot = (r: Range) => {
    const dual = mixed();
    const domain = hasVoltage() ? (dual ? 'mixed' : 'voltage') : hasRaw() ? 'raw' : '';
    if (domain !== lastDomain) {
      if ((lastDomain === 'raw') !== (domain === 'raw')) fixedY.y = null;
      if (!dual) fixedY.raw = null;
      lastDomain = domain;
    }
    u.batch(() => {
      const empty = Array<undefined>(data[0].length);
      const [x, v0, v1, r0, r1] = data;
      u.setData(dual ? [x, v0, v1, r0, r1, empty, empty] : [x, v0, v1, empty, empty, r0, r1], false);
      for (let i = 0; i < 6; i++) {
        const show = visible.includes(i % 2) && present[i < 2 ? i : 2 + i % 2] && (i < 2 || (i < 4) === dual);
        if (u.series[i + 1].show !== show) u.setSeries(i + 1, { show });
      }
      drawViewport(r);
    });
    drawSelection(); drawRegions();
    reportWidth();
  };
  let view: Range = { start: 0, end: 10 };
  let followTarget: Range | null = null;
  let animation = 0;
  const stopMotion = () => {
    cancelAnimationFrame(animation); animation = 0; followTarget = null;
  };
  let selection: Range | null = null;
  let drag: { id: number; x: number; original: Range; kind: 'pan' | 'new' | 'start' | 'end'; moved: boolean } | null = null;
  const overlay = document.createElement('div');
  overlay.className = 'roi-overlay'; overlay.hidden = true;
  for (const edge of ['start', 'end']) {
    const handle = document.createElement('span');
    handle.className = `roi-handle ${edge}`; overlay.append(handle);
  }
  u.over.append(overlay);
  let regions: (Range & { marker: HTMLElement })[] = [];
  const drawRegions = () => {
    const width = u.over.clientWidth;
    for (const {start,end,marker} of regions) {
      marker.hidden = end <= view.start || start >= view.end;
      if (marker.hidden) continue;
      const left = Math.max(0, u.valToPos(start, 'x'));
      const right = Math.min(width, u.valToPos(end, 'x'));
      marker.style.left = `${left}px`;
      marker.style.width = `${right - left}px`;
      marker.classList.toggle('narrow', right - left < 28);
    }
  };
  const drawSelection = () => {
    const width = u.over.clientWidth;
    overlay.hidden = !selection || selection.end < view.start || selection.start > view.end;
    if (selection && !overlay.hidden) {
      const left = u.valToPos(selection.start, 'x');
      const right = u.valToPos(selection.end, 'x');
      overlay.style.left = `${Math.max(0, left)}px`;
      overlay.style.width = `${Math.max(0, Math.min(width, right) - Math.max(0, left))}px`;
      overlay.children[0].toggleAttribute('hidden', left < 0);
      overlay.children[1].toggleAttribute('hidden', right > width);
    }
  };
  const drawViewport = (r: Range) => {
    if (!validRange(r)) return;
    view = r; u.setScale('x', { min: r.start, max: r.end }); drawSelection(); drawRegions();
  };
  const viewport = (r: Range) => { stopMotion(); drawViewport(r); };
  const followViewport = (r: Range) => {
    const previous = followTarget;
    if (previous?.start === r.start && previous.end === r.end) return;
    stopMotion();
    followTarget = r;
    const advance = r.end - view.end;
    // Animate only the viewport, never sample values or timestamps. Initial
    // views, zooms and large discontinuities must take effect immediately.
    if (!previous || Math.abs(duration(r) - duration(previous)) > 1e-6 ||
        advance <= 0 || advance > duration(r) / 2) {
      drawViewport(r); return;
    }
    const from = { ...view };
    const start = performance.now();
    const ms = Math.max(34, Math.min(250, advance * 1000));
    const frame = (now: number) => {
      const part = Math.min(1, (now - start) / ms);
      drawViewport({ start: from.start + (r.start - from.start) * part,
        end: from.end + (r.end - from.end) * part });
      animation = part < 1 ? requestAnimationFrame(frame) : 0;
    };
    animation = requestAnimationFrame(frame);
  };
  const reportWidth = () => onWidth(Math.max(16, Math.min(4096, u.over.clientWidth)));
  const resize = new ResizeObserver(() => {
    u.setSize({ width: Math.max(240, host.clientWidth), height: Math.max(240, host.clientHeight) });
    drawSelection(); drawRegions(); reportWidth();
  });
  resize.observe(host);
  const xAt = (ev: PointerEvent) => Math.max(0, Math.min(u.over.clientWidth, ev.clientX - u.over.getBoundingClientRect().left));
  const wheel = (ev: WheelEvent) => {
    if (wheelArea === 'plot' && !data[0].length) return;
    ev.preventDefault();
    const rect = u.over.getBoundingClientRect();
    const delta = (ev.deltaY || ev.deltaX) * (ev.deltaMode === 1 ? 16 : ev.deltaMode === 2 ? 180 : 1);
    if (ev.shiftKey) {
      for (const key of ['y','raw']) {
        if (key === 'raw' ? !mixed() : !hasVoltage() && !hasRaw()) continue;
        const { min, max } = u.scales[key];
        if (min == null || max == null) continue;
        const r = zoom({ start: min, end: max }, 1 - (ev.clientY - rect.top) / rect.height, delta, 1e-14);
        fixedY[key] = r; u.setScale(key, { min: r.start, max: r.end });
      }
    } else {
      viewport(zoom(view, (ev.clientX - rect.left) / rect.width, delta)); onView(view, 'zoom');
    }
  };
  const down = (ev: PointerEvent) => {
    if (ev.button !== 0 && ev.button !== 1) return;
    if (ev.target instanceof Element && ev.target.closest('.plot-region button')) return;
    ev.preventDefault();
    const x = xAt(ev);
    let kind: NonNullable<typeof drag>['kind'] = mode() === 'pan' || ev.button === 1 || ev.altKey ? 'pan' : 'new';
    if (kind === 'new' && selection) {
      if (Math.abs(u.valToPos(selection.start, 'x') - x) <= 9) kind = 'start';
      else if (Math.abs(u.valToPos(selection.end, 'x') - x) <= 9) kind = 'end';
    }
    drag = { id: ev.pointerId, x, original: view, kind, moved: false };
    onView(view, 'pan'); // Freeze follow before the first pointer move.
    u.over.setPointerCapture(ev.pointerId);
  };
  let draft: Range | null = null;
  const move = (ev: PointerEvent) => {
    const d = drag;
    if (!d || ev.pointerId !== d.id) return;
    const x = xAt(ev), width = Math.max(1, u.over.clientWidth);
    if (Math.abs(x - d.x) >= 3) d.moved = true;
    if (!d.moved) return;
    if (d.kind === 'pan') {
      const shift = (d.x - x) * duration(d.original) / width;
      viewport({ start: d.original.start + shift, end: d.original.end + shift });
    } else {
      const at = (value: number) => d.original.start + value / width * duration(d.original);
      const original = selection;
      draft = ordered(d.kind === 'start' && original ? original.end : d.kind === 'end' && original ? original.start : at(d.x), at(x));
      selection = draft; drawSelection(); selection = original;
    }
  };
  const end = (ev: PointerEvent) => {
    const d = drag;
    if (!d || ev.pointerId !== d.id) return;
    drag = null;
    drawSelection();
    if (ev.type !== 'pointercancel' && d.moved && draft && validRange(draft)) onROI(draft);
    if (d.kind === 'pan' && d.moved) onView(view, 'pan');
    draft = null;
  };
  // Measurement also zooms from axis labels; analysis leaves them as a scroll surface.
  const wheelTarget = wheelArea === 'plot' ? u.over : host;
  wheelTarget.addEventListener('wheel', wheel, { passive: false });
  u.over.addEventListener('pointerdown', down);
  u.over.addEventListener('pointermove', move);
  u.over.addEventListener('pointerup', end);
  u.over.addEventListener('pointercancel', end);
  return {
    range: () => view, viewport,
    paint(wave, r) {
      present = [false, false, false, false];
      for (const s of wave.channels) if ((s.channel === 0 || s.channel === 1) && s.segments.some(seg => seg.x.length)) present[s.channel + (isRaw(s) ? 2 : 0)] = true;
      data = aligned(wave);
      if (r) followViewport(r);
      else stopMotion();
      updatePlot(view);
    },
    show: channels => { visible = channels; updatePlot(view); },
    roi: r => { selection = r; drawSelection(); },
    regions: ranges => {
      for (const {marker} of regions) marker.remove();
      regions = ranges.map(({start,end,label,title,choose}) => {
        const marker = document.createElement('div');
        marker.className = 'plot-region';
        marker.title = title;
        if (choose) {
          const button = document.createElement('button');
          button.type = 'button';
          button.textContent = label;
          button.setAttribute('aria-label', title);
          button.addEventListener('click', choose);
          marker.append(button);
        }
        u.over.append(marker);
        return {start,end,marker};
      });
      drawRegions();
    },
    resetY: () => { fixedY.y = fixedY.raw = null; u.setScale('x', { min: view.start, max: view.end }); },
    clear: () => { stopMotion(); present.fill(false); data = [[], [], [], [], []]; updatePlot(view); },
    width: () => u.over.clientWidth,
    destroy: () => { stopMotion(); wheelTarget.removeEventListener('wheel', wheel); resize.disconnect(); u.destroy(); },
  };
}
