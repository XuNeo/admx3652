"""Single-owner SDK worker; acquisition never waits for HTTP or plotting.

The writer is the only producer of committed storage. Mutating commands execute
on the SDK thread; STOP's reply is after the device's DATA tail. A writer barrier
then establishes the persisted boundary before reporting pause/finish.
"""
from __future__ import annotations

from collections import OrderedDict
from dataclasses import asdict
import copy
import hashlib
import json
import os
from pathlib import Path
import queue
import shutil
import threading
import time
from typing import Callable

from dvm_sdk import Parameter, Session


class Conflict(ValueError):
    pass


def validate_config(value: dict) -> dict[Parameter, int]:
    names = {'channels', 'rate_mhz', 'ch0_gain', 'ch1_gain', 'auto_zero',
             'pre_charge', 'dac_code', 'raw'}
    if not isinstance(value, dict) or set(value) != names:
        raise ValueError('configuration must specify every field')
    for name, low, high in [('channels', 1, 4095), ('rate_mhz', 5000, 12500000), ('dac_code', 0, 255)]:
        if type(value[name]) is not int or not low <= value[name] <= high:
            raise ValueError(f'invalid {name}')
    for name in ('auto_zero', 'pre_charge', 'raw'):
        if type(value[name]) is not bool:
            raise ValueError(f'{name} must be a boolean')
    if value['pre_charge'] and not value['auto_zero']:
        raise ValueError('pre-charge requires auto-zero on this firmware')
    gains = {'x1': 0, 'x0.1': 1, 'x10': 2, 'auto': 0}
    if any(not isinstance(value[name], str) or value[name] not in gains for name in ('ch0_gain', 'ch1_gain')):
        raise ValueError('invalid gain')
    return {Parameter.CHANNELS: value['channels'], Parameter.RATE_MHZ: value['rate_mhz'],
            Parameter.CH0_GAIN: gains[value['ch0_gain']], Parameter.CH1_GAIN: gains[value['ch1_gain']],
            Parameter.CH0_AUTO_GAIN: int(value['ch0_gain'] == 'auto'),
            Parameter.CH1_AUTO_GAIN: int(value['ch1_gain'] == 'auto'),
            Parameter.AUTO_ZERO: int(value['auto_zero']), Parameter.PRE_CHARGE: int(value['pre_charge']),
            Parameter.DAC_CODE: value['dac_code'], Parameter.RAW: int(value['raw'])}


class Instrument:
    def __init__(self, store, device: str | None = None, baud: int = 921600,
                 session_factory: Callable = Session.open):
        self.store = store
        self.device, self.baud = device, baud
        self._factory = session_factory
        self._lock = threading.RLock()
        self._journal_lock = threading.Lock()
        self._commands = queue.Queue(maxsize=8)
        self._writes = queue.Queue(maxsize=2048)
        self._quit = threading.Event()
        self._fault = threading.Event()
        self._cancel_calibration = threading.Event()
        self._last_out_of_order = 0
        self._batch_quality = "valid"
        self._writer_error = None
        self._stop_error = None
        self._worker = self._writer = None
        self._session = None
        self._epoch = 0
        self._record = None
        self._record_calibration = {}
        self._busy = None
        self._owner = None
        self._jobs = OrderedDict()
        self._journal = Path(store.directory) / '.dvm-web-jobs.json'
        self._calibration = {'external': [], 'self': [], 'rates': [], 'updated_ns': None, 'error': None}
        self._state = {'state': 'offline' if not device else 'idle', 'device': device, 'baud': baud,
                       'config': None, 'requested_config': None, 'record_id': None,
                       'received': 0, 'committed': 0, 'quality': {'bad_frames': 0, 'gaps': 0,
                       'missing': 0, 'out_of_order': 0, 'unknown_config': 0, 'app_dropped': 0},
                       'error': None}
        self._journal_failed = False
        if self._journal.exists():
            try:
                if self._journal.stat().st_size > 32 * 1024 * 1024:
                    raise ValueError('operation journal too large')
                data = json.loads(self._journal.read_text())
                for job in data:
                    if len(self._jobs) >= 4097:
                        raise ValueError('operation journal too large')
                    if (not isinstance(job, dict) or not isinstance(job['id'], str)
                            or not isinstance(job['_fingerprint'], str)
                            or not isinstance(job['_started_ns'], int)):
                        raise ValueError('invalid journal entry')
                    if job['status'] in ('queued', 'running'):
                        job.update(status='failed', error='server interrupted; device result unknown', saved=None)
                    self._jobs[job['id']] = job
            except (OSError, ValueError, KeyError, TypeError):
                self._journal_failed = True
                self._state.update(state='error', error='operation journal could not be recovered; controls disabled')

    def start(self):
        self._writer = threading.Thread(target=self._write_loop, name='dvm-store', daemon=True)
        self._writer.start()
        self._worker = threading.Thread(target=self._run, name='dvm-device', daemon=True)
        self._worker.start()

    def state(self):
        with self._lock:
            result = copy.deepcopy(self._state)
            result['control_owner'] = self._owner
            result['job'] = self._job_copy(self._jobs.get(self._busy))
        result['storage'] = {'directory': str(self.store.directory),
                             'free_bytes': shutil.disk_usage(self.store.directory).free}
        return result

    def claim(self, client: str, takeover: bool = False):
        if not isinstance(client, str) or not 1 <= len(client) <= 128:
            raise ValueError('invalid client id')
        with self._lock:
            if self._owner not in (None, client) and not takeover:
                raise Conflict('another browser controls this instrument')
            self._owner = client
        return {'control_owner': client}

    def require_owner(self, client):
        with self._lock:
            if not client or self._owner != client:
                raise Conflict('claim instrument control first')

    @staticmethod
    def _job_copy(job):
        if job is None:
            return None
        result = {k: copy.deepcopy(v) for k, v in job.items() if not k.startswith('_')}
        result['elapsed_s'] = max(0, (job.get('_finished_ns', time.time_ns()) - job['_started_ns']) / 1e9)
        return result

    def job(self, job_id):
        with self._lock:
            if job_id not in self._jobs:
                raise KeyError('operation not found')
            return self._job_copy(self._jobs[job_id])

    def calibration(self):
        with self._lock:
            return copy.deepcopy(self._calibration)

    def _record_calibration_snapshot(self):
        # Metadata only: the device has already applied calibration to voltage DATA.
        snapshot = self.calibration()
        snapshot['source'] = 'cached' if snapshot['updated_ns'] is not None else 'not_read'
        return snapshot

    def _persist_jobs(self):
        # Disk latency must never hold the lock used by the receive callback.
        with self._journal_lock:
            with self._lock:
                jobs = copy.deepcopy(list(self._jobs.values()))
            temporary = self._journal.with_suffix('.tmp')
            with temporary.open('w') as stream:
                json.dump(jobs, stream, allow_nan=False)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temporary, self._journal)
            fd = os.open(self.store.directory, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)

    def submit(self, request: dict, client: str, calibration=False):
        self.require_owner(client)
        request = copy.deepcopy(request)
        key = request.get('request_id')
        if (not isinstance(key, str) or not 8 <= len(key) <= 128
                or any(not (c.isascii() and (c.isalnum() or c in '-_')) for c in key)):
            raise ValueError('request_id must be a unique string of 8 to 128 characters')
        kind = 'calibration' if calibration else request.get('action')
        if calibration:
            from .calibration import validate_calibration
            request = validate_calibration(request)
        elif kind not in ('start', 'pause', 'resume', 'finish', 'configure', 'delete_record'):
            raise ValueError('invalid action')
        if kind in ('start', 'configure'):
            validate_config(request.get('config'))
        fingerprint = hashlib.sha256(json.dumps([calibration, request], sort_keys=True).encode()).hexdigest()
        with self._lock:
            self.require_owner(client)
            if key in self._jobs:
                if self._jobs[key]['_fingerprint'] != fingerprint:
                    raise Conflict('request_id already used for a different operation')
                return self._job_copy(self._jobs[key])
            if self._journal_failed:
                raise Conflict('operation journal is damaged; controls disabled')
            if len(self._jobs) >= 4096 and not (kind == 'finish' and len(self._jobs) == 4096):
                raise Conflict('operation journal reached 4096 jobs; finish recording, then archive this data directory')
            if self._busy:
                raise Conflict('an instrument operation is already in progress')
            if self._session is None and kind != 'delete_record':
                raise Conflict('instrument is not connected')
            job = {'id': key, 'kind': kind, 'status': 'queued', 'stage': 'queued',
                   'result': None, 'error': None, 'saved': None,
                   '_started_ns': time.time_ns(), '_fingerprint': fingerprint}
            if kind == 'pause' and self._state['state'] != 'measuring':
                raise Conflict('sampling is not running')
            if kind == 'delete_record' and self._state['state'] == 'measuring':
                raise Conflict('pause sampling before deleting recordings')
            self._jobs[key] = job
            self._busy = key
            self._cancel_calibration.clear()
        try:
            self._persist_jobs()
            self._commands.put_nowait((key, request, calibration))
        except Exception:
            with self._lock:
                self._jobs.pop(key, None)
                self._busy = None
            raise
        return self.job(key)

    def _status(self, **updates):
        with self._lock:
            self._state.update(updates)

    def _progress(self, stage):
        with self._lock:
            if self._busy:
                self._jobs[self._busy]['stage'] = stage

    def cancel_remaining(self, key, client):
        self.require_owner(client)
        with self._lock:
            self.require_owner(client)
            if self._busy != key or self._jobs[key]['kind'] != 'calibration':
                raise Conflict('no matching calibration task')
            self._cancel_calibration.set()
        return {'id': key, 'stop_after_current': True}

    def _on_data(self, frame):
        count = self._session.stats.out_of_order
        self._batch_quality = 'out_of_order' if count != self._last_out_of_order else 'valid'
        self._last_out_of_order = count

    def _on_measurements(self, rows):
        if self._record is None:
            return
        cfg = asdict(self._session.config) if self._session.config else {}
        cfg['_calibration'] = self._record_calibration
        with self._lock:
            self._state['received'] += len(rows)
        try:
            self._writes.put_nowait(('data', self._record, self._epoch, rows, cfg, self._batch_quality))
        except queue.Full:
            with self._lock:
                self._state['quality']['app_dropped'] += len(rows)
            self._stop_error = 'storage queue full; recording is incomplete'
            self._fault.set()

    def _write_loop(self):
        pending = []
        count = 0
        deadline = time.monotonic() + .25

        def flush():
            nonlocal pending, count, deadline
            if pending:
                # Merge adjacent batches of a single configuration/epoch, keeping
                # SDK records intact; storage splits channel and continuity.
                groups = []
                for _, record, epoch, rows, cfg, quality in pending:
                    if groups and groups[-1][0:2] == [record, epoch] and groups[-1][3] == cfg and groups[-1][4] == quality:
                        groups[-1][2].extend(rows)
                    else:
                        groups.append([record, epoch, list(rows), cfg, quality])
                for record, epoch, rows, cfg, quality in groups:
                    if self._writer_error:
                        break
                    try:
                        if shutil.disk_usage(self.store.directory).free < 64 * 1024 * 1024:
                            raise OSError('less than 64 MiB free; stopping before disk exhaustion')
                        committed = self.store.append(record, epoch, tuple(rows), cfg, quality=quality)
                        with self._lock:
                            self._state['committed'] += committed
                    except Exception as exc:
                        self._writer_error = str(exc)
                        self._fault.set()
                pending, count = [], 0
            deadline = time.monotonic() + .25

        while True:
            try:
                item = self._writes.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                flush()
                continue
            if item[0] == 'data':
                pending.append(item)
                count += len(item[3])
                if count >= 4096:
                    flush()
            else:
                flush()
                if item[0] == 'journal':
                    try:
                        self._persist_jobs()
                    except Exception as exc:
                        self._status(error=f'operation journal save failed: {exc}')
                item[1].set()
                if item[0] == 'close':
                    return

    def _barrier(self, *, allow_incomplete=False):
        done = threading.Event()
        self._writes.put(('barrier', done), timeout=5)
        if not done.wait(10):
            raise OSError('storage flush timed out; durability unknown')
        if not allow_incomplete and (self._writer_error or self._stop_error):
            raise OSError(self._writer_error or self._stop_error)

    def _pause(self):
        if self._state['state'] != 'measuring':
            return
        self._progress('stopping acquisition and saving the DATA tail')
        try:
            self._session.stop()
            self._barrier()
            self._status(state='paused', config=asdict(self._session.get_config()))
        except Exception as exc:
            self._status(state='error', error=f'pause outcome uncertain: {exc}')
            raise

    def _apply_config(self, cfg):
        if self._state['state'] in ('measuring', 'error'):
            raise Conflict('pause sampling or resolve the device error before applying configuration')
        values = validate_config(cfg)
        if self._session.config and self._session.config.running:
            self._session.stop()
        try:
            actual = self._session.set_config(values)
        except Exception as exc:
            self._status(state='error', error=f'configuration outcome uncertain: {exc}')
            raise
        self._status(config=asdict(actual), requested_config=copy.deepcopy(cfg))
        return asdict(actual)

    def _action(self, request):
        action = request['action']
        if action == 'delete_record':
            self.store.delete(request['record_id'])
            return {'deleted': request['record_id']}
        if action == 'configure':
            return self._apply_config(request['config'])
        if action == 'start':
            if self._record is not None:
                raise Conflict('finish the current recording first')
            actual = self._apply_config(request['config'])
            snapshot = self._record_calibration_snapshot()
            self._record = self.store.create(request.get('name', ''),
                {'config': actual, 'requested_config': request['config'],
                 'calibration': snapshot, 'device': self.device})
            self._epoch = 0
            self._record_calibration = snapshot
            self._session.reset_statistics()
            self._last_out_of_order = 0
            self._writer_error = None
            self._stop_error = None
            self._fault.clear()
            self._status(record_id=self._record, received=0, committed=0, error=None)
            try:
                self._session.start()
            except Exception as exc:
                self._status(state='error', error=f'start outcome uncertain: {exc}')
                raise
            self._status(state='measuring', config=asdict(self._session.config))
            return {'record_id': self._record}
        if action == 'pause':
            if self._state['state'] != 'measuring':
                raise Conflict('sampling is not running')
            self._pause()
            return {'record_id': self._record}
        if action == 'resume':
            if self._state['state'] != 'paused' or self._record is None:
                raise Conflict('no paused recording')
            self._epoch += 1
            self._record_calibration = self._record_calibration_snapshot()
            try:
                self._session.start()
            except Exception as exc:
                self._status(state='error', error=f'resume outcome uncertain: {exc}')
                raise
            self._status(state='measuring', config=asdict(self._session.config))
            return {'record_id': self._record}
        if action == 'finish':
            if self._record is None:
                if self._state['state'] != 'error':
                    raise Conflict('no current recording')
                self._session.stop()
                self._status(state='idle', error=None, config=asdict(self._session.get_config()))
                return {'record_id': None, 'complete': True}
            self._pause()
            if self._state['state'] == 'error':
                self._session.stop()
                self._status(config=asdict(self._session.get_config()))
            incomplete = self._writer_error or self._stop_error
            self._barrier(allow_incomplete=True)
            record = self._record
            self.store.finish(record, status='incomplete' if incomplete else 'complete')
            self._record = None
            self._writer_error = self._stop_error = None
            self._status(state='idle', record_id=None)
            return {'record_id': record, 'complete': not bool(incomplete), 'error': incomplete}
        raise ValueError('unknown action')

    def _calibrate(self, request):
        from .calibration import run_calibration
        if self._state['state'] == 'error':
            raise Conflict('resolve the device error before calibration')
        if request['action'] == 'refresh' and self._state['state'] == 'measuring':
            raise Conflict('pause sampling to refresh calibration tables')
        self._pause()
        if self._session.config and self._session.config.running:
            self._session.stop()
        self._status(state='calibrating')
        uncertain = False
        try:
            result = run_calibration(self._session, request, self._progress, self._cancel_calibration)
            snapshot = result['snapshot']
            with self._lock:
                self._calibration = snapshot
            return {key: value for key, value in result.items() if key != 'snapshot'}
        except Exception as exc:
            uncertain = request['action'] != 'refresh' and getattr(exc, 'saved', None) is None
            with self._lock:
                self._calibration['error'] = str(exc)
            if uncertain:
                self._status(error=f'calibration outcome uncertain: {exc}')
            raise
        finally:
            self._status(state='error' if uncertain else 'paused' if self._record else 'idle')

    def _execute(self, key, request, calibration):
        with self._lock:
            job = self._jobs[key]
            job.update(status='running', stage='starting')
        try:
            # Mutations that need a durable journal first stop/commit DATA; disk
            # fsync must not compete with the serial receive loop while sampling.
            if self._state['state'] == 'measuring':
                if request['action'] in ('configure', 'refresh', 'delete_record', 'start', 'resume'):
                    raise Conflict('pause sampling before this operation')
                self._pause()
            self._persist_jobs()
            result = ({'record_id': self._record} if not calibration and request['action'] == 'pause'
                      else self._calibrate(request) if calibration else self._action(request))
            with self._lock:
                job.update(status='succeeded', result=result, stage='complete',
                           saved=result.get('saved') if isinstance(result, dict) else None)
                job['_finished_ns'] = time.time_ns()
                self._busy = None
        except Exception as exc:
            with self._lock:
                job.update(status='failed', error=str(exc), stage='failed',
                           saved=getattr(exc, 'saved', None), result=getattr(exc, 'detail', None))
                job['_finished_ns'] = time.time_ns()
                self._busy = None
            if self._writer_error or self._stop_error:
                self._status(state='error', error=self._writer_error or self._stop_error)
        finally:
            # START/RESUME may already be streaming. The disk worker persists
            # completion; the SDK owner must immediately return to polling.
            try:
                self._writes.put_nowait(('journal', threading.Event()))
            except queue.Full:
                self._status(error='operation journal completion pending; writer queue full')

    def _run(self):
        try:
            if self.device:
                self._session = self._factory(self.device, self.baud)
                self._session.on_measurements = self._on_measurements
                self._session.on_data = self._on_data
                cfg = self._session.get_config()
                # Attach without reconfiguring or claiming existing output is saved.
                self._status(config=asdict(cfg))
            while not self._quit.is_set():
                try:
                    key, request, calibration = self._commands.get(timeout=.01 if not self._session else 0)
                except queue.Empty:
                    pass
                else:
                    self._execute(key, request, calibration)
                if self._session:
                    self._session.poll(.01)
                    with self._lock:
                        q = self._state['quality']
                        q.update(bad_frames=self._session.decoder.errors, gaps=self._session.stats.gaps,
                                 missing=self._session.stats.known_missing,
                                 out_of_order=self._session.stats.out_of_order,
                                 unknown_config=self._session.unknown_generation_frames)
                        if self._session.config:
                            self._state['config'] = asdict(self._session.config)
                if self._fault.is_set():
                    if self._session:
                        self._session.stop()
                    self._status(state='error', error=self._writer_error or self._stop_error)
                    self._fault.clear()
        except Exception as exc:
            self._status(state='error', error=str(exc))
        finally:
            if self._session:
                try:
                    if self._state['state'] == 'measuring':
                        self._pause()
                    elif self._record and self._state['state'] == 'error':
                        self._session.stop()
                except Exception as exc:
                    self._status(error=f'cleanup failed: {exc}')
                self._session.__exit__(None, None, None)
                self._session = None
            if self._record:
                try:
                    self._barrier()
                except Exception as exc:
                    self._status(error=f'recording incomplete: {exc}')
                try:
                    self.store.finish(self._record, status='interrupted')
                except Exception as exc:
                    self._status(error=f'cannot finalize interrupted recording: {exc}')

    def close(self):
        self._quit.set()
        if self._worker:
            self._worker.join(timeout=300)
            if self._worker.is_alive():
                raise RuntimeError('device operation still running; cannot claim clean shutdown')
        if self._writer:
            done = threading.Event()
            self._writes.put(('close', done), timeout=5)
            self._writer.join(timeout=15)
            if self._writer.is_alive():
                raise RuntimeError('storage writer did not stop')
        self.store.close()
