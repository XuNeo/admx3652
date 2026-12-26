import { useId } from 'react';
import { number } from '../format';
import type { External, SelfCal } from '../types';

type Point = [number, number];
function Curve({ points, title, xUnit, yUnit }: { points: Point[]; title: string; xUnit: string; yUnit: string }) {
  const id = useId();
  if (points.length < 2) return null;
  const min = (axis: 0 | 1) => Math.min(...points.map(p => p[axis]));
  const max = (axis: 0 | 1) => Math.max(...points.map(p => p[axis]));
  const loX = min(0), hiX = max(0), loY = min(1), hiY = max(1);
  const x = (v: number) => 67 + (v - loX) / (hiX - loX || 1) * 319;
  const y = (v: number) => hiY === loY ? 88 : 143 - (v - loY) / (hiY - loY) * 110;
  return <figure className="curve"><figcaption id={id}>{title}</figcaption><svg role="img" aria-labelledby={id} viewBox="0 0 420 185">
    {[33,88,143].map(n => <line key={n} x1="67" x2="386" y1={n} y2={n} className="gridline"/>)}
    <path d="M 67 28 V 143 H 391" className="axisline"/>
    <polyline points={points.map(([a,b]) => `${x(a)},${y(b)}`).join(' ')} className="trace"/>
    {points.map(([a,b],i) => <circle key={i} cx={x(a)} cy={y(b)} r="3.1"><title>{number(a,10)} {xUnit} / {number(b,10)} {yUnit}</title></circle>)}
    <text x="67" y="15">{yUnit}</text><text x="6" y={hiY === loY ? 92 : 37}>{number(hiY,6)}</text>{hiY !== loY && <text x="6" y="146">{number(loY,6)}</text>}
    <text x="67" y="159">{number(loX,8)}</text><text x="386" y="159" textAnchor="end">{number(hiX,8)}</text><text x="224" y="180" textAnchor="middle">{xUnit}</text>
  </svg></figure>;
}
export function ExternalCurves({ data }: { data: External }) {
  if (!data.valid || data.reference_code <= data.zero_code) return <p className="muted">没有有效的外校准基准对，不能绘制校正曲线。</p>;
  const anchors: Point[] = [[data.zero_code, 0], ...data.points.map(p => [p.code, p.uv] as Point).sort((a,b) => a[0]-b[0]), [data.reference_code, data.reference_uv]];
  return <div className="curve-grid"><Curve title="外校准传递曲线 · 分段线性" points={anchors.map(([c,uv]) => [c, uv / 1e6])} xUnit="ADC 码" yUnit="V"/>
    <Curve title="外校残差 · 相对两点基准" points={anchors.map(([c, uv]) => [c, uv - (c - data.zero_code) * data.reference_uv / (data.reference_code - data.zero_code)])} xUnit="ADC 码" yUnit="uV"/></div>;
}
export function SelfCurves({ data }: { data: SelfCal }) {
  const anchors: Point[] = data.points.map(([high, low]) => [high / 256, low / 256]);
  if (!anchors.length) return <p className="muted">该表没有回读点。</p>;
  return <div className="curve-grid"><Curve title="自校准 · 高速码到低速码" points={anchors} xUnit="高速码" yUnit="低速码"/>
    <Curve title="自校准修正 · 低速码减高速码" points={anchors.map(([high, low]) => [high, low - high])} xUnit="高速码" yUnit="修正码"/></div>;
}
