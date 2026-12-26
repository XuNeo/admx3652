import { useLayoutEffect, useRef } from 'react';
import uPlot from 'uplot';
import { COLORS } from './chart';
import { zoom } from './model';
import type { Range } from '../types';

export type Trace = { label: string; ch: number; dash?: number[]; x: number[]; y: number[] };

export function StabilityPlot({ traces, xLabel, yLabel, log, marks, onSelect }: {
  traces: Trace[]; xLabel: string; yLabel: string; log: boolean; marks: number[];
  onSelect?: (range: Range) => void;
}) {
  const host = useRef<HTMLDivElement>(null);
  const select = useRef(onSelect); select.current = onSelect;
  useLayoutEffect(() => {
    const el = host.current!;
    const maps = traces.map(t => new Map(t.x.map((x, i) => [x, t.y[i]])));
    const x = [...new Set(traces.flatMap(t => t.x))].sort((a,b) => a-b);
    const axis = {stroke:'#acc5c9', grid:{stroke:'#29434a'}, ticks:{stroke:'#29434a'}, font:'12px ui-monospace, monospace'};
    const u = new uPlot({ width:el.clientWidth, height:el.clientHeight,
      scales:{x:{time:false,distr:log ? 3 : 1}, y:{distr:log ? 3 : 1}},
      axes:[{...axis,label:xLabel,labelSize:22}, {...axis,size:82,label:yLabel,labelSize:25}],
      series:[{}, ...traces.map(t => ({label:t.label, stroke:COLORS[t.ch], width:t.dash ? 1.6 : 1.2,
        dash:t.dash, points:{show:t.x.length <= 3}}))],
      legend:{show:false}, cursor:{drag:{x:!!onSelect,y:false,setScale:false}},
      hooks:{setSelect:[plot => {
        const {left,width} = plot.select;
        if (width >= 4) select.current?.({start:plot.posToVal(left,'x'),end:plot.posToVal(left+width,'x')});
      }],draw:[plot => {
        const {left,width,top,height} = plot.bbox;
        const ctx = plot.ctx;
        ctx.save();ctx.strokeStyle='#b5906590';ctx.fillStyle='#f5b76d';ctx.font=`${12*devicePixelRatio}px monospace`;
        for (const mark of marks) {
          const pos = plot.valToPos(mark,'x',true);
          if (pos < left || pos > left+width) continue;
          ctx.beginPath();ctx.moveTo(pos,top);ctx.lineTo(pos,top+height);ctx.stroke();ctx.fillText(`${mark} Hz`,pos+3,top+14);
        }
        ctx.restore();
      }]},
    }, [x,...maps.map(map => x.map(v => map.get(v)))], el);
    const resize = new ResizeObserver(() => u.setSize({width:el.clientWidth,height:el.clientHeight}));
    resize.observe(el);
    function wheel(e: WheelEvent) {
      const key = e.shiftKey ? 'y' : 'x';
      const {min,max} = u.scales[key];
      if (min == null || max == null || min >= max || (log && min <= 0)) return;
      e.preventDefault();
      const box = u.over.getBoundingClientRect();
      const f = e.shiftKey ? 1-(e.clientY-box.top)/box.height : (e.clientX-box.left)/box.width;
      const delta = (e.deltaY || e.deltaX) * (e.deltaMode === 1 ? 16 : e.deltaMode === 2 ? 180 : 1);
      const range = zoom(log ? {start:Math.log(min),end:Math.log(max)} : {start:min,end:max}, f, delta, 1e-12);
      const lo = log ? Math.exp(range.start) : range.start, hi = log ? Math.exp(range.end) : range.end;
      if (Number.isFinite(lo) && Number.isFinite(hi) && lo < hi && (!log || lo > 0)) {
        u.setScale(key,{min:lo,max:hi});
      }
    }
    function pan(e: MouseEvent) {
      if (!e.altKey && e.button !== 1) return;
      e.preventDefault(); e.stopImmediatePropagation();
      const {min,max} = u.scales.x;
      if (min == null || max == null || min >= max || (log && min <= 0)) return;
      const pointerStart = e.clientX;
      const lo = log ? Math.log(min) : min, hi = log ? Math.log(max) : max;
      function move(ev: MouseEvent) {
        const dx = (pointerStart-ev.clientX)*(hi-lo)/u.over.clientWidth;
        const start = log ? Math.exp(lo+dx) : lo+dx, end = log ? Math.exp(hi+dx) : hi+dx;
        if (Number.isFinite(start) && Number.isFinite(end) && start < end && (!log || start > 0)) {
          u.setScale('x',{min:start,max:end});
        }
      }
      function end() { window.removeEventListener('mousemove',move);window.removeEventListener('mouseup',end);el.removeEventListener('cleanup-pan',end); }
      window.addEventListener('mousemove',move);window.addEventListener('mouseup',end);el.addEventListener('cleanup-pan',end);
    }
    u.over.addEventListener('wheel',wheel,{passive:false});
    u.over.addEventListener('mousedown',pan,true);
    return () => { el.dispatchEvent(new Event('cleanup-pan'));u.over.removeEventListener('wheel',wheel);resize.disconnect();u.destroy(); };
  }, [traces,xLabel,yLabel,log,marks,onSelect]);
  return <div className="chart-host stability-graph stability-plot" ref={host}/>;
}
