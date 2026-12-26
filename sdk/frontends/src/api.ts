import type { AnalyzeRequest, Catalogue, Result } from './stability-types';
import type { Action, Calibration, CalibrationAction, Extension, Job, Metadata, Recording, SamplingRate, State, Statistics, View, Waveform } from './types';

export class ApiError extends Error {
  constructor(readonly status: number, message: string) { super(message); }
}

export function uuid() {
  const b = crypto.getRandomValues(new Uint8Array(16));
  b[6] = (b[6] & 15) | 64;
  b[8] = (b[8] & 63) | 128;
  return Array.from(b, (v, i) => ([4, 6, 8, 10].includes(i) ? '-' : '') + v.toString(16).padStart(2, '0')).join('');
}

function browserId() {
  const key = 'dvm.client-id';
  try {
    const id = sessionStorage.getItem(key) ?? uuid();
    sessionStorage.setItem(key, id);
    return id;
  } catch { return uuid(); }
}
export const clientId = browserId();
export const recordPath = (id: string) => `/api/records/${encodeURIComponent(id)}`;

async function request<T>(path: string, init: RequestInit = {}): Promise<T> {
  const deadline = AbortSignal.timeout(8000);
  const signal = init.signal ? AbortSignal.any([init.signal, deadline]) : deadline;
  const res = await fetch(path, { ...init, signal, credentials: 'same-origin', cache: 'no-store' });
  const text = await res.text();
  let value: unknown;
  try { value = text ? JSON.parse(text) : undefined; } catch { /* Non-JSON error page. */ }
  if (!res.ok) {
    const data = value as { error?: unknown; detail?: unknown } | undefined;
    const detail = data?.error ?? data?.detail;
    throw new ApiError(res.status, typeof detail === 'string' ? detail : `请求失败（HTTP ${res.status}）`);
  }
  if (text && value === undefined) throw new Error('服务端未返回 JSON');
  return value as T;
}

function send<T>(path: string, body: unknown, signal?: AbortSignal) {
  return request<T>(path, { method: 'POST', body: JSON.stringify(body), headers: { 'Content-Type': 'application/json' }, signal });
}

export type PendingMutation = { id: string; path: string; method: string; body: object; action?: string };
export const prepare = (path: string, body: object, method = 'POST'): PendingMutation => ({ id: uuid(), path, method, body });
export function submit(pending: PendingMutation, signal?: AbortSignal) {
  return request<Job>(pending.path, {
    method: pending.method, body: JSON.stringify({ ...pending.body, request_id: pending.id }), signal,
    headers: { 'Content-Type': 'application/json', 'X-DVM-Client': clientId },
  });
}

export const api = {
  state: (signal?: AbortSignal) => request<State>('/api/state', { signal }),
  login: (token: string) => send<void>('/api/login', { token }),
  claim: (takeover = false) => send<void>('/api/control', { client_id: clientId, takeover }),
  action: (body: Action) => prepare('/api/actions', body),
  calibrate: (body: CalibrationAction) => prepare('/api/calibration', body),
  calibration: (signal?: AbortSignal) => request<Calibration>('/api/calibration', { signal }),
  job: (id: string, signal?: AbortSignal) => request<Job>(`/api/jobs/${encodeURIComponent(id)}`, { signal }),
  stopAfterCurrent: (id: string) => request<void>(`/api/jobs/${encodeURIComponent(id)}/stop-after-current`, { method: 'POST', headers: { 'X-DVM-Client': clientId, 'Content-Type': 'application/json' }, body: JSON.stringify({ request_id: uuid() }) }),
  rates: (signal?: AbortSignal) => request<SamplingRate[]>('/api/rates', { signal }),
  extensions: (signal?: AbortSignal) => request<Extension[]>('/api/extensions', { signal }),
  records: (signal?: AbortSignal) => request<Recording[]>('/api/records', { signal }),
  record: (id: string, signal?: AbortSignal) => request<Metadata>(recordPath(id), { signal }),
  stabilitySegments: (id: string, range: AnalyzeRequest, signal?: AbortSignal) => send<Catalogue>(`${recordPath(id)}/stability`, range, signal),
  stability: (id: string, range: AnalyzeRequest, signal?: AbortSignal) => send<Result>(`${recordPath(id)}/stability`, range, signal),
  delete: (id: string) => prepare(recordPath(id), {}, 'DELETE'),
  waveform: (id: string, view: View, signal: AbortSignal) => send<Waveform>(`${recordPath(id)}/waveform`, view, signal),
  statistics: (id: string, view: View, signal: AbortSignal) => send<Statistics>(`${recordPath(id)}/statistics`, view, signal),
};
export const message = (e: unknown) => e instanceof Error ? e.message : '请求失败';
