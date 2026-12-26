import { api, message } from '../api';
import type { View, Waveform } from '../types';
import { duration, WaveCache } from './model';

export type FeedState = '等待数据' | '已更新' | '缓存 · 待验证' | '数据陈旧' | '连接中断';
// Pixel resolution does not change the sampled interval; the cached
// envelope remains useful when the plot width changes while offline.
const viewKey = ({ pixels: _pixels, ...view }: View) => JSON.stringify(view);
export type Query = { view: View; follow: boolean; enabled: boolean; allowOfflineCache: boolean };

// The next view is sent only after the previous response is processed and
// painted. Changes made in the meantime coalesce into the newest viewport.
export class WaveFeed {
  private cache = new WaveCache();
  private socket?: WebSocket;
  private http?: AbortController;
  private animation = 0;
  private timer = 0;
  private watchdog = 0;
  private version = 0;
  private revision = -Infinity;
  private lastPaint?: { version: number; revision: number; start: number; end: number };
  private lastSent = -Infinity;
  private busy = false;
  private pending = false;
  private stopped = false;
  private seen = false;
  private query?: Query;

  constructor(private id: string, private paint: (wave: Waveform, follow: boolean, cached: boolean) => void,
    private status: (state: FeedState, detail?: string) => void) {}

  set(query: Query) {
    const before = this.query;
    this.query = query;
    this.pending = true;
    this.version++;
    if (query.enabled && this.seen && query.view.channels.length) this.status('数据陈旧', '正在请求新的视窗');
    if ((!query.follow && before?.follow || !query.enabled || !query.view.channels.length) && !this.busy) this.closeSocket();
    if (!query.enabled) {
      const cached = query.allowOfflineCache && !query.follow && query.view.channels.length > 0 && this.cache.get(viewKey(query.view));
      if (cached) {
        this.paint(cached, false, true);
        this.status('缓存 · 待验证', '离线缓存：与当前视窗匹配，未向服务端验证。');
      } else {
        this.status(this.seen ? '数据陈旧' : '连接中断', query.allowOfflineCache ? '当前视窗未缓存；仍保留上次波形。' : undefined);
      }
    }
    this.schedule();
  }

  private schedule(delay = 0) {
    if (this.stopped || this.busy || !this.query?.enabled || !this.query.view.channels.length) return;
    if (!this.pending && !this.query.follow) return;
    window.clearTimeout(this.timer);
    this.timer = window.setTimeout(() => {
      this.run();
    }, Math.ceil(Math.max(delay, 1000 / 30 - (performance.now() - this.lastSent))));
  }

  private run() {
    const q = this.query;
    if (this.stopped || this.busy || !q?.enabled || !q.view.channels.length) return;
    this.busy = true;
    this.pending = false;
    const version = this.version;
    const key = viewKey(q.view);
    const cached = !q.follow && this.cache.get(key);
    if (cached && cached.revision >= this.revision) {
      this.paint(cached, false, true);
      this.status('缓存 · 待验证');
    }
    this.lastSent = performance.now();
    if (q.follow) {
      this.live(q.view, version, key);
    } else {
      this.closeSocket();
      const controller = new AbortController();
      this.http = controller;
      void api.waveform(this.id, q.view, controller.signal).then(
        wave => this.accept(wave, version, key, false), e => this.fail(version, message(e)),
      );
    }
  }

  private live(view: View, version: number, key: string) {
    const scheme = location.protocol === 'https:' ? 'wss:' : 'ws:';
    let socket: WebSocket;
    try { socket = this.socket ??= new WebSocket(`${scheme}//${location.host}/api/live`); }
    catch (e) { this.fail(version, message(e)); return; }
    const broken = (text: string) => {
      this.closeSocket();
      this.fail(version, text);
    };
    const send = () => {
      try {
        socket.send(JSON.stringify({ type: 'view', record_id: this.id, ...view, follow: true, window_s: duration(view) }));
      } catch { broken('实时连接已断开'); }
    };
    this.watchdog = window.setTimeout(() => broken('实时波形响应超时'), 5000);
    socket.onerror = () => broken('实时连接失败');
    socket.onclose = () => broken('实时连接已断开');
    socket.onmessage = ({data}) => {
      window.clearTimeout(this.watchdog);
      socket.onmessage = null;
      try { this.accept(JSON.parse(data) as Waveform, version, key, true); }
      catch { broken('无法解析实时波形'); }
    };
    if (socket.readyState === WebSocket.OPEN) send();
    else socket.onopen = send;
  }

  private accept(wave: Waveform, version: number, key: string, follow: boolean) {
    if (this.stopped) return;
    this.animation = requestAnimationFrame(() => {
      if (version === this.version) {
        if (!Number.isFinite(wave?.revision) || !Number.isFinite(wave.start) || !Number.isFinite(wave.end) || wave.end <= wave.start || !Array.isArray(wave.channels)) {
          this.fail(version, (wave as unknown as {error?: string})?.error ?? '实时或历史波形格式无效');
          return;
        }
        if (wave.revision >= this.revision) {
          this.revision = wave.revision;
          if (!follow) this.cache.put(key, wave);
          const last = this.lastPaint;
          // Repeated live snapshots contain no new vertices. Let the chart's
          // display-frame scroll continue instead of realigning the same data.
          if (!follow || !last || last.version !== version || last.revision !== wave.revision ||
              last.start !== wave.start || last.end !== wave.end) {
            this.paint(wave, follow, false);
            this.lastPaint = { version, revision: wave.revision, start: wave.start, end: wave.end };
          }
          this.seen = true;
          this.status('已更新');
        } else this.status('数据陈旧', '已丢弃旧版本的波形');
      }
      this.busy = false;
      if (!this.query?.enabled || !this.query.view.channels.length) this.closeSocket();
      this.schedule();
    });
  }

  private fail(version: number, detail: string) {
    if (this.stopped) return;
    this.busy = false;
    if (version === this.version) this.status(this.seen ? '数据陈旧' : '连接中断', detail);
    this.schedule(version === this.version ? 1200 : 0);
  }

  private closeSocket() {
    window.clearTimeout(this.watchdog);
    const socket = this.socket;
    this.socket = undefined;
    if (!socket) return;
    socket.onopen = socket.onclose = socket.onerror = socket.onmessage = null;
    socket.close();
  }

  stop() {
    this.stopped = true;
    window.clearTimeout(this.timer);
    cancelAnimationFrame(this.animation);
    this.closeSocket();
    this.http?.abort();
  }
}
