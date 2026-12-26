"""Independent integrity regressions: real Instrument, gated SDK/storage edges.

No device or production hooks. Gates model arbitrarily slow journal I/O without
using wall-clock throughput assertions. All gates are released in finally.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from queue import Queue
from tempfile import TemporaryDirectory
from threading import Event, Thread, get_ident
import unittest
from unittest.mock import patch

from dvm_web.calibration import WorkflowError
from dvm_web.instrument import Conflict, Instrument

from .web_fakes import (CLIENT, REQUEST_CONFIG, FakeSession, FakeStore, eventually,
                        measurement, operation)


class ObservedSession(FakeSession):
    def __init__(self):
        super().__init__()
        self.callback_entered = Event()
        self.callback_finished = Event()

    def _emit(self, rows, out_of_order):
        self.callback_entered.set()
        super()._emit(rows, out_of_order)
        self.callback_finished.set()


class IntegrityEdgesTests(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.store = FakeStore(self.directory)
        self.session = ObservedSession()
        self.instrument = Instrument(self.store, 'fake-device', 123, self.session.open)
        self.instrument.claim(CLIENT)
        self.addCleanup(self.instrument.close)

    def connect(self):
        self.instrument.start()
        eventually(self.instrument.state, lambda state: state['config'] is not None)

    def done(self, job, expected='succeeded'):
        result = eventually(lambda: self.instrument.job(job['id']),
                            lambda value: value['status'] in ('succeeded', 'failed'))
        eventually(lambda: self.instrument._busy is None)
        self.assertEqual(result['status'], expected, result)
        return result

    def submit(self, action, **fields):
        return self.instrument.submit(operation(action, **fields), CLIENT)

    def acquire(self):
        self.connect()
        self.done(self.submit('start', config=REQUEST_CONFIG))

    def test_failed_submit_journal_can_retry_same_id_without_phantom_queued_job(self):
        # Connection marker suffices: no SDK command may execute before enqueue.
        self.instrument._session = self.session
        self.addCleanup(setattr, self.instrument, '_session', None)
        request = operation('configure', config=REQUEST_CONFIG)
        persist = self.instrument._persist_jobs
        with patch.object(self.instrument, '_persist_jobs', side_effect=OSError('journal full')):
            with self.assertRaisesRegex(OSError, 'journal full'):
                self.instrument.submit(request, CLIENT)
        self.assertTrue(self.instrument._commands.empty())
        self.assertIsNone(self.instrument._busy)
        with patch.object(self.instrument, '_persist_jobs', wraps=persist) as retry_write:
            replay = self.instrument.submit(request, CLIENT)
        self.assertEqual(replay['status'], 'queued')
        self.assertEqual(self.instrument._commands.qsize(), 1,
                         'journal failure left an unretryable queued job that was never enqueued')
        self.assertTrue(retry_write.called)

    def test_corrupt_operation_journal_fails_closed_instead_of_replaying_mutations(self):
        journal = self.directory / '.dvm-web-jobs.json'
        journal.write_text('{truncated job journal')
        recovered = Instrument(self.store)
        self.addCleanup(recovered.close)
        recovered.claim(CLIENT)
        self.assertIn('recover', recovered.state()['error'])
        request = operation('delete_record', record_id='a' * 32)
        with self.assertRaises((Conflict, OSError, RuntimeError),
                               msg='lost replay history must prohibit new destructive operations'):
            recovered.submit(request, CLIENT)
        self.assertTrue(recovered._commands.empty())
        self.assertEqual(journal.read_text(), '{truncated job journal')

    def test_recovered_queued_job_stays_unknown_without_reexecution(self):
        self.instrument._session = self.session
        self.addCleanup(setattr, self.instrument, '_session', None)
        request = operation('configure', config=REQUEST_CONFIG)
        self.instrument.submit(request, CLIENT)
        recovered = Instrument(self.store)
        self.addCleanup(recovered.close)
        recovered.claim(CLIENT)
        result = recovered.submit(request, CLIENT)
        self.assertEqual(result['status'], 'failed')
        self.assertIsNone(result['saved'])
        self.assertIn('unknown', result['error'])
        self.assertTrue(recovered._commands.empty())
        with self.assertRaises(Conflict):
            recovered.submit({**request, 'config': {**REQUEST_CONFIG, 'dac_code': 0}}, CLIENT)

    def test_bounded_job_journal_rejects_new_ids_and_retains_restart_replays(self):
        # Seed the fixed bound without driving thousands of SDK operations.
        self.instrument._session = self.session
        self.addCleanup(setattr, self.instrument, '_session', None)
        original = operation('configure', config=REQUEST_CONFIG)
        self.instrument.submit(original, CLIENT)
        self.instrument._commands.get_nowait()
        seed = self.instrument._jobs[original['request_id']]
        seed.update(status='succeeded', stage='complete', _finished_ns=seed['_started_ns'])
        self.instrument._busy = None
        for i in range(4095):
            key = f'completed-history-{i:04d}'
            self.instrument._jobs[key] = dict(seed, id=key)
        self.instrument._persist_jobs()
        expected = self.instrument.job(original['request_id'])
        with self.assertRaisesRegex(Conflict, '4096'):
            self.instrument.submit(operation('configure', config=REQUEST_CONFIG), CLIENT)
        self.assertEqual(len(self.instrument._jobs), 4096)
        self.assertEqual(self.instrument.submit(original, CLIENT), expected)
        recovered = Instrument(self.store)
        self.addCleanup(recovered.close)
        recovered.claim(CLIENT)
        self.assertEqual(recovered.submit(original, CLIENT), expected)
        self.assertTrue(recovered._commands.empty())
        with self.assertRaisesRegex(Conflict, '4096'):
            recovered.submit(operation('delete_record', record_id='a' * 32), CLIENT)

    def test_overflow_preserves_every_previously_accepted_batch(self):
        # Saturate a small queue deterministically before starting the real writer.
        self.instrument._session = self.session
        self.instrument._record = self.store.id
        self.instrument._writes = Queue(maxsize=2)
        self.addCleanup(setattr, self.instrument, '_session', None)
        for value in (1., 2., 3.):
            self.instrument._on_measurements((measurement(value),))
        self.assertEqual(self.instrument._state['received'], 3)
        self.assertEqual(self.instrument._state['quality']['app_dropped'], 1)
        self.instrument._writer = Thread(target=self.instrument._write_loop, daemon=True)
        self.instrument._writer.start()
        with self.assertRaises(OSError):
            self.instrument._barrier()
        committed_values = [row.voltage_v for _, _, rows, _, _ in self.store.batches for row in rows]
        self.assertEqual(committed_values, [1., 2.],
                         'queue overflow must not discard batches already accepted by the writer')
        self.assertEqual(self.instrument._state['committed'], 2)

    def test_queue_loss_can_finish_incomplete_after_all_accepted_data_commits(self):
        self.acquire()
        self.session.frames.put(((measurement(3.),), False))
        eventually(self.instrument.state, lambda state: state['received'] == 1)
        self.done(self.submit('pause'))
        self.instrument._stop_error = 'storage queue full; recording is incomplete'
        self.instrument._status(state='error')
        result = self.done(self.submit('finish'))
        self.assertFalse(result['result']['complete'])
        self.assertEqual(self.store.finished, [(self.store.id, 'incomplete')])
        self.assertEqual(self.instrument.state()['committed'], 1)
        self.assertEqual(self.instrument.state()['state'], 'idle')

    def test_known_queue_loss_does_not_hide_a_new_barrier_timeout(self):
        # No real timeout wait: inject at the flush boundary while preserving the
        # real action/worker flow. The pending writer's durability is unknown.
        self.acquire()
        self.done(self.submit('pause'))
        self.instrument._stop_error = 'storage queue full; recording is incomplete'
        self.instrument._status(state='error')
        with patch.object(self.instrument, '_barrier',
                          side_effect=OSError('storage flush timed out; durability unknown')):
            result = self.done(self.submit('finish'), 'failed')
        self.assertIn('timed out', result['error'])
        self.assertEqual(self.store.finished, [],
                         'cannot close storage while accepted batches may still be pending')
        self.assertEqual(self.instrument.state()['record_id'], self.store.id)

    def test_submit_journal_fsync_does_not_lock_out_sampling_callback(self):
        self.acquire()
        entered, release = Event(), Event()

        def sync(_fd):
            entered.set()
            if not release.wait(4):
                raise AssertionError('journal gate not released')

        with ThreadPoolExecutor(max_workers=1) as caller:
            with patch('dvm_web.instrument.os.fsync', side_effect=sync):
                future = caller.submit(self.submit, 'pause')
                try:
                    self.assertTrue(entered.wait(2))
                    self.session.frames.put(((measurement(1.),), False))
                    self.assertTrue(self.session.callback_entered.wait(2))
                    self.assertTrue(self.session.callback_finished.wait(.5),
                                    'journal fsync holds the sampling callback state lock')
                finally:
                    release.set()
                self.done(future.result(timeout=4))
        self.assertEqual(self.instrument.state()['committed'], 1)

    def test_worker_stops_and_flushes_tail_before_running_journal_fsync(self):
        self.acquire()
        self.session.tail = (measurement(7.),)
        entered, release = Event(), Event()

        def sync(_fd):
            if get_ident() == self.session.owner:
                entered.set()
                if not release.wait(4):
                    raise AssertionError('worker journal gate not released')

        with patch('dvm_web.instrument.os.fsync', side_effect=sync):
            job = self.submit('pause')
            try:
                self.assertTrue(entered.wait(2))
                self.assertTrue(self.session.stop_called.is_set(),
                                'SDK thread entered blocking journal I/O before issuing STOP')
                self.assertEqual(self.instrument._state['committed'], 1,
                                 'DATA tail must be durable before worker journal I/O')
            finally:
                release.set()
            self.done(job)

    def test_start_completion_journal_does_not_block_sdk_poll(self):
        self.connect()
        entered, release = Event(), Event()

        def sync(_fd):
            if self.session.config.running:
                entered.set()
                if not release.wait(4):
                    raise AssertionError('completion journal gate not released')

        with patch('dvm_web.instrument.os.fsync', side_effect=sync):
            job = self.submit('start', config=REQUEST_CONFIG)
            try:
                self.assertTrue(entered.wait(2), 'test needs completion persistence after START')
                self.session.frames.put(((measurement(2.),), False))
                self.assertTrue(self.session.callback_finished.wait(.5),
                                'successful START completion fsync blocks SDK polling while ADC runs')
            finally:
                release.set()
            self.done(job)
        self.done(self.submit('pause'))
        self.assertEqual(self.instrument.state()['committed'], 1)

    def test_unknown_calibration_outcome_blocks_resume_and_configure(self):
        self.acquire()
        self.session.tail = (measurement(5.),)
        failure = WorkflowError('calibration reply lost', saved=None)
        with patch('dvm_web.calibration.run_calibration', side_effect=failure):
            job = self.instrument.submit(operation('self', channel=0, all_rates=True),
                                         CLIENT, calibration=True)
            result = self.done(job, 'failed')
        self.assertIsNone(result['saved'])
        self.assertEqual(self.instrument.state()['state'], 'error',
                         'unknown device calibration outcome cannot be reported as safely paused')
        starts = sum(name == 'start' for name, _ in self.session.calls)
        sets = sum(name == 'set_config' for name, _ in self.session.calls)
        for action, fields in [('resume', {}), ('configure', {'config': REQUEST_CONFIG})]:
            try:
                job = self.submit(action, **fields)
            except Conflict:
                pass
            else:
                self.done(job, 'failed')
        self.assertEqual(sum(name == 'start' for name, _ in self.session.calls), starts)
        self.assertEqual(sum(name == 'set_config' for name, _ in self.session.calls), sets)
        stops = sum(name == 'stop' for name, _ in self.session.calls)
        self.done(self.submit('finish'))
        self.assertGreater(sum(name == 'stop' for name, _ in self.session.calls), stops)
        self.assertEqual(self.instrument.state()['committed'], 1)

    def test_delete_history_rejected_without_touching_disk_while_measuring(self):
        self.acquire()
        with patch.object(self.store, 'delete', create=True) as delete:
            try:
                job = self.submit('delete_record', record_id='a' * 32)
            except Conflict:
                pass
            else:
                self.done(job, 'failed')
            delete.assert_not_called()
        self.assertEqual(self.instrument.state()['state'], 'measuring')
        self.assertFalse(self.session.stop_called.is_set())

    def test_unknown_configure_outcome_cannot_resume_stale_record_configuration(self):
        self.acquire()
        self.done(self.submit('pause'))
        with patch.object(self.session, 'set_config', side_effect=TimeoutError('SET reply lost')):
            self.done(self.submit('configure', config=REQUEST_CONFIG), 'failed')
        self.assertEqual(self.instrument.state()['state'], 'error',
                         'SET timeout does not prove the previous configuration remains installed')
        starts = sum(name == 'start' for name, _ in self.session.calls)
        try:
            job = self.submit('resume')
        except Conflict:
            pass
        else:
            self.done(job, 'failed')
        self.assertEqual(sum(name == 'start' for name, _ in self.session.calls), starts)

    def test_http_state_remains_responsive_during_submission_fsync(self):
        from fastapi.testclient import TestClient
        from dvm_web.server import create_app

        app = create_app(self.directory, instrument=self.instrument)
        entered, release = Event(), Event()

        def sync(_fd):
            entered.set()
            if not release.wait(4):
                raise AssertionError('HTTP submission journal gate not released')

        with TestClient(app) as client:
            eventually(self.instrument.state, lambda state: state['config'] is not None)
            self.done(self.submit('start', config=REQUEST_CONFIG))
            self.instrument._barrier()
            with ThreadPoolExecutor(max_workers=2) as callers:
                with patch('dvm_web.instrument.os.fsync', side_effect=sync):
                    future = callers.submit(client.post, '/api/actions', json=operation('pause'),
                                            headers={'X-DVM-Client': CLIENT})
                    try:
                        self.assertTrue(entered.wait(2))
                        response = callers.submit(client.get, '/api/state').result(timeout=.5)
                        self.assertEqual(response.status_code, 200)
                        self.assertEqual(response.json()['state'], 'measuring')
                    finally:
                        release.set()
                    response = future.result(timeout=4)
                    self.assertEqual(response.status_code, 200, response.text)
                    self.done(response.json())


if __name__ == '__main__':
    unittest.main()
