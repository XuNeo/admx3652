import { useCallback, useEffect, useRef, useState } from 'react';
import { api, ApiError, clientId, message, submit, type PendingMutation } from './api';
import type { Job, State } from './types';

const KEY = 'dvm.pending-mutation';
export const running = (j: Job | null) => j?.status === 'queued' || j?.status === 'running';
function restore(): PendingMutation | null {
  try {
    const p = JSON.parse(sessionStorage.getItem(KEY) ?? 'null') as PendingMutation | null;
    if (p && typeof p.id === 'string' && typeof p.body === 'object' &&
      ((p.method === 'POST' && ['/api/actions', '/api/calibration'].includes(p.path)) ||
       (p.method === 'DELETE' && /^\/api\/records\/[a-z0-9%_-]+$/i.test(p.path)))) return p;
  } catch { /* Storage disabled or invalid entry. */ }
  return null;
}

export function useController() {
  const [state, setState] = useState<State | null>(null);
  const [connection, setConnection] = useState<'connecting' | 'online' | 'offline' | 'auth'>('connecting');
  const [error, setError] = useState('');
  const [busy, setBusy] = useState(false);
  const [submitted, setJob] = useState<Job | null>(null);
  const [pending, setPending] = useState(restore);
  const pendingRef = useRef(pending);
  const [unknown, setUnknown] = useState(false);
  const [jobAction, setJobAction] = useState<{ id: string; action: string } | null>(() => pending?.action ? { id: pending.id, action: pending.action } : null);
  const [refresh, setRefresh] = useState(0);
  const lock = useRef(false);
  const readAgain = useCallback(() => setRefresh(n => n + 1), []);
  const forget = useCallback((id: string) => {
    if (pendingRef.current?.id !== id) return;
    try { sessionStorage.removeItem(KEY); } catch { /* Re-reading the same completed ID is harmless. */ }
    pendingRef.current = null; setPending(null); setUnknown(false);
  }, []);
  const accept = useCallback((job: Job, id: string) => {
    if (job?.id !== id || !['queued','running','succeeded','failed'].includes(job.status)) throw new Error('无效的任务回执');
    // A racing POST reply must never demote a terminal result from GET.
    setJob(old => old?.id === id && !running(old) ? old : job);
    setUnknown(false);
    if (!running(job)) { forget(id); readAgain(); }
  }, [forget, readAgain]);
  useEffect(() => {
    const cancel = new AbortController();
    let timer = 0;
    const poll = async () => {
      try {
        const next = await api.state(cancel.signal);
        if (!cancel.signal.aborted) { setState(next); setConnection('online'); }
      } catch (e) {
        if (!cancel.signal.aborted) setConnection(e instanceof ApiError && [401, 403].includes(e.status) ? 'auth' : 'offline');
      } finally { if (!cancel.signal.aborted) timer = window.setTimeout(poll, 1000); }
    };
    void poll();
    return () => { cancel.abort(); window.clearTimeout(timer); };
  }, [refresh]);
  const jobId = pending?.id;
  useEffect(() => {
    if (!jobId || connection !== 'online' || busy) return;
    const cancel = new AbortController();
    let timer = 0;
    const poll = async () => {
      try {
        const job = await api.job(jobId, cancel.signal);
        if (cancel.signal.aborted || pendingRef.current?.id !== jobId) return;
        accept(job, jobId);
        if (!running(job)) return;
      } catch {
        if (!cancel.signal.aborted && pendingRef.current?.id === jobId) setUnknown(true);
      }
      if (!cancel.signal.aborted) timer = window.setTimeout(poll, 900);
    };
    void poll();
    return () => { cancel.abort(); window.clearTimeout(timer); };
  }, [jobId, connection, busy, accept]);
  const remote = state?.job;
  const job = (submitted && (pending?.id === submitted.id || remote?.id === submitted.id) ? submitted : null) ?? remote ?? submitted;
  const owner = connection === 'online' && state?.control_owner === clientId;
  const perform = async (fn: () => Promise<void>) => {
    if (lock.current) return false;
    lock.current = true; setBusy(true); setError('');
    try { await fn(); readAgain(); return true; }
    catch (e) { setError(message(e)); readAgain(); return false; }
    finally { lock.current = false; setBusy(false); }
  };
  async function deliver(operation: PendingMutation, initial: boolean) {
    try { const reply = await submit(operation); accept(reply, operation.id); }
    catch (e) {
      // Only an explicit initial validation/ownership rejection is known not
      // to have queued a job. A 404 from GET never establishes that fact.
      if (initial && e instanceof ApiError && [400, 401, 403, 409, 413, 422].includes(e.status)) {
        forget(operation.id); throw e;
      }
      if (pendingRef.current?.id === operation.id) setUnknown(true);
    }
  }
  const mutate = (create: () => PendingMutation, action?: string) => {
    if (pendingRef.current) return Promise.resolve(false);
    return perform(async () => {
      const operation = { ...create(), action };
      try { sessionStorage.setItem(KEY, JSON.stringify(operation)); }
      catch { throw new Error('无法保存待确认操作，未发送请求。'); }
      pendingRef.current = operation;
      setPending(operation); setUnknown(false); setJob(null);
      setJobAction(action ? { id: operation.id, action } : null);
      await deliver(operation, true);
    });
  };
  const retry = () => {
    const operation = pendingRef.current;
    if (!operation || !owner || !unknown) return;
    return perform(() => deliver(operation, false));
  };
  return { state, connection, owner, busy, job, error, perform, mutate, jobAction, pending, unknown, retry,
    canWrite: owner && !busy && !pending && !running(job) };
}
export type Controller = ReturnType<typeof useController>;
