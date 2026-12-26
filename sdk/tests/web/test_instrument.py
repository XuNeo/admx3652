from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Event, get_ident
import unittest
from unittest.mock import patch

from dvm_sdk.control import Parameter
from dvm_web.calibration import WorkflowError
from dvm_web.instrument import Conflict, Instrument, validate_config

from .web_fakes import (CLIENT, REQUEST_CONFIG, FakeSession, FakeStore, eventually,
                        measurement, operation)


class InstrumentTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)
        self.session = FakeSession()
        self.store = FakeStore(self.directory)
        self.instrument = Instrument(self.store, 'fake-device', 123, self.session.open)
        self.instrument.claim(CLIENT)
        self.instrument.start()
        self.addCleanup(self.close)
        eventually(self.instrument.state, lambda s: s['config'] is not None)

    def close(self):
        if self.instrument:
            self.store.append_release.set()
            self.instrument.close()
            self.instrument = None

    def submit(self, action, **fields):
        req = operation(action, **fields)
        return self.instrument.submit(req, CLIENT)['id']

    def done(self, key, status='succeeded'):
        result = eventually(lambda: self.instrument.job(key),
                            lambda j: j['status'] in {'succeeded', 'failed'})
        self.assertEqual(result['status'], status, result)
        return result

    def acquire(self):
        result = self.done(self.submit('start', config=REQUEST_CONFIG, name='record'))
        self.assertEqual(result['result']['record_id'], self.store.id)
        self.assertEqual(self.instrument.state()['state'], 'measuring')

    def test_pause_waits_for_tail_commit_resume_new_epoch_and_finish(self):
        self.acquire()
        self.assertEqual(self.store.created[0], 'record')
        snapshot = self.store.created[1]
        self.assertEqual(snapshot['config']['rate_mhz'], 49_960)
        self.assertEqual(snapshot['requested_config'], REQUEST_CONFIG)
        self.assertEqual(snapshot['calibration']['source'], 'not_read')
        self.assertIsNone(snapshot['calibration']['updated_ns'])
        self.assertNotEqual(self.session.owner, get_ident())
        self.store.append_release.clear()
        self.session.frames.put(((measurement(1),), False))
        self.session.frames.put(((measurement(2),), True))
        eventually(self.instrument.state, lambda s: s['received'] == 2)
        self.session.tail = (measurement(3),)
        job_key = self.submit('pause')
        self.assertTrue(self.session.stop_called.wait(4))
        self.assertTrue(self.store.append_entered.wait(4))
        self.assertEqual(self.instrument.job(job_key)['status'], 'running')
        eventually(self.instrument.state, lambda s: s['received'] == 3)
        self.store.append_release.set()
        self.done(job_key)
        s = self.instrument.state()
        self.assertEqual((s['state'], s['received'], s['committed']), ('paused', 3, 3))
        self.assertEqual(s['quality']['out_of_order'], 1)
        self.done(self.submit('resume'))
        self.assertEqual(self.instrument.state()['record_id'], self.store.id)
        self.session.tail = (measurement(4),)
        self.done(self.submit('finish'))
        self.assertEqual(self.store.finished, [(self.store.id, 'complete')])
        trace = [(epoch, row.voltage_v, quality) for record, epoch, rows, cfg, quality
                 in self.store.batches for row in rows]
        self.assertEqual(trace, [(0, 1, 'valid'), (0, 2, 'out_of_order'),
                                 (0, 3, 'valid'), (1, 4, 'valid')])
        self.assertEqual(len(self.store.writer_threads), 1)
        self.assertNotIn(self.session.owner, self.store.writer_threads)
        s = self.instrument.state()
        self.assertEqual((s['state'], s['record_id'], s['committed']), ('idle', None, 4))
        # Actual rate can differ from user request. Resume never sends another SET.
        sets = [arg for name, arg in self.session.calls if name == 'set_config']
        self.assertEqual([params[Parameter.RATE_MHZ] for params in sets], [50_000])

    def test_start_and_resume_never_request_calibration_tables(self):
        cached = {'external': [], 'self': [], 'rates': [[59_920, 59_920]],
                  'updated_ns': 123, 'error': None}
        with patch('dvm_web.calibration.run_calibration',
                   return_value={'saved': None, 'snapshot': cached}):
            job = self.instrument.submit(operation('refresh'), CLIENT, calibration=True)
            self.done(job['id'])
        with patch('dvm_web.calibration.read_calibrations') as read:
            self.acquire()
            self.assertEqual(self.store.created[1]['calibration'], {**cached, 'source': 'cached'})
            self.session.tail = (measurement(1),)
            self.done(self.submit('pause'))
            self.done(self.submit('resume'))
            self.session.tail = (measurement(2),)
            self.done(self.submit('finish'))
        read.assert_not_called()
        self.assertEqual(self.instrument.calibration(), cached)
        self.assertEqual([(epoch, cfg['_calibration']) for _, epoch, _, cfg, _ in self.store.batches],
                         [(0, {**cached, 'source': 'cached'}), (1, {**cached, 'source': 'cached'})])

    def test_full_config_validated_before_enqueue(self):
        invalid = [{k: v for k, v in REQUEST_CONFIG.items() if k != 'raw'},
                   {**REQUEST_CONFIG, 'extra': 1}]
        invalid += [{**REQUEST_CONFIG, key: value} for key, value in (
            ('channels', True), ('channels', 4096), ('rate_mhz', 4999),
            ('rate_mhz', 12_500_001), ('dac_code', 256), ('auto_zero', 0),
            ('auto_zero', False), ('raw', 'false'), ('ch0_gain', []),
            ('ch1_gain', 'unknown'))]
        for cfg in invalid:
            with self.subTest(config=cfg), self.assertRaises(ValueError):
                self.submit('configure', config=cfg)
        self.assertFalse(any(name == 'set_config' for name, _ in self.session.calls))
        cfg = {**REQUEST_CONFIG, 'raw': True}
        self.done(self.submit('configure', config=cfg))
        self.assertEqual(self.instrument.state()['requested_config'], cfg)
        params = next(arg for name, arg in self.session.calls if name == 'set_config')
        self.assertEqual(params, {Parameter.CHANNELS: 3, Parameter.RATE_MHZ: 50_000,
                                 Parameter.CH0_GAIN: 0, Parameter.CH1_GAIN: 2,
                                 Parameter.CH0_AUTO_GAIN: 1, Parameter.CH1_AUTO_GAIN: 0,
                                 Parameter.AUTO_ZERO: 1, Parameter.PRE_CHARGE: 1,
                                 Parameter.DAC_CODE: 151, Parameter.RAW: 1})

    def test_calibration_serializes_consumers_and_replays_uncertain_result(self):
        self.acquire()
        initial = {'external': [{'channel': 1, 'gain': 0, 'valid': True}],
                   'self': [], 'rates': [[59_920, 59_920]], 'updated_ns': 123, 'error': None}
        self.done(self.submit('pause'))
        with patch('dvm_web.calibration.run_calibration',
                   return_value={'saved': None, 'snapshot': initial}):
            job = self.instrument.submit(operation('refresh'), CLIENT, calibration=True)
            self.done(job['id'])
        self.assertEqual(self.instrument.calibration(), initial)
        self.done(self.submit('resume'))
        self.session.tail = (measurement(.25),)
        req = operation('self', channel=0, all_rates=True)
        entered, release = Event(), Event()
        cancelled = []
        calls = []
        detail = {'entries': [{'rate_mhz': 59_920, 'saved': True}], 'rate_mhz': 100_000}

        def workflow(session, request, progress, cancel_event):
            calls.append((session, request, get_ident()))
            progress('waiting for device at 100 SPS')
            entered.set()
            if not release.wait(5):
                raise AssertionError('test calibration gate never released')
            cancelled.append(cancel_event.is_set())
            raise WorkflowError('response timeout; save outcome unknown', saved=None, detail=detail)

        with patch('dvm_web.calibration.run_calibration', side_effect=workflow):
            job = self.instrument.submit(req, CLIENT, calibration=True)
            try:
                self.assertTrue(entered.wait(4))
                state = self.instrument.state()
                self.assertEqual((state['state'], state['committed']), ('calibrating', 1))
                self.assertEqual(state['job']['stage'], 'waiting for device at 100 SPS')
                with self.assertRaises(Conflict):
                    self.submit('resume')
                with self.assertRaises(Conflict):
                    self.instrument.submit({**req, 'channel': 1}, CLIENT, calibration=True)
                with self.assertRaises(Conflict):
                    self.instrument.cancel_remaining(job['id'], 'other-browser')
                self.instrument.cancel_remaining(job['id'], CLIENT)
                replay = self.instrument.submit(req, CLIENT, calibration=True)
                self.assertEqual((replay['id'], replay['status']), (job['id'], 'running'))
            finally:
                release.set()
            result = self.done(job['id'], 'failed')
            self.assertIsNone(result['saved'])
            self.assertIn('timeout', result['error'])
            self.assertEqual(result['result'], detail)
            self.assertEqual(self.instrument.state()['state'], 'error')
            self.assertIn('calibration outcome uncertain', self.instrument.state()['error'])
            cache = self.instrument.calibration()
            self.assertIn('save outcome unknown', cache.pop('error'))
            self.assertEqual(cache, {k: v for k, v in initial.items() if k != 'error'})
            self.assertEqual(self.instrument.submit(req, CLIENT, calibration=True), result)
            commands_before = list(self.session.calls)
            self.done(self.submit('resume'), 'failed')
            self.done(self.submit('configure', config=REQUEST_CONFIG), 'failed')
            another = operation('self', channel=1, all_rates=True)
            rejected = self.instrument.submit(another, CLIENT, calibration=True)
            self.done(rejected['id'], 'failed')
            self.assertEqual(self.session.calls, commands_before)
            self.assertEqual(calls, [(self.session, req, self.session.owner)])
            self.assertEqual(self.instrument.state()['state'], 'error')
            self.assertEqual(self.instrument.submit(req, CLIENT, calibration=True), result)
            # The old STOP readback is not proof that the timed-out calibration
            # has stopped. Finish must issue another STOP even with running=False.
            self.assertFalse(self.session.config.running)
            stops = sum(name == 'stop' for name, _ in self.session.calls)
            self.done(self.submit('finish'))
            self.assertEqual(sum(name == 'stop' for name, _ in self.session.calls), stops + 1)
            self.assertEqual(self.store.finished, [(self.store.id, 'complete')])
            self.assertEqual(self.instrument.state()['state'], 'idle')
            self.assertEqual(self.instrument.submit(req, CLIENT, calibration=True), result)
        self.assertEqual(calls, [(self.session, req, self.session.owner)])
        self.assertEqual(cancelled, [True])
        self.close()
        recovered = Instrument(self.store)
        recovered.claim(CLIENT)
        self.assertEqual(recovered.submit(req, CLIENT, calibration=True), result)

    def test_storage_failure_keeps_received_distinct_from_committed(self):
        self.acquire()
        self.store.append_error = OSError('test disk write failed')
        self.session.tail = (measurement(),)
        result = self.done(self.submit('pause'), 'failed')
        self.assertIn('test disk write failed', result['error'])
        state = self.instrument.state()
        self.assertEqual((state['state'], state['received'], state['committed']), ('error', 1, 0))
        self.assertIn('test disk write failed', state['error'])
        self.close()
        self.assertEqual(self.store.finished, [(self.store.id, 'interrupted')])

    def test_pause_stop_timeout_does_not_claim_paused(self):
        self.acquire()
        self.session.fail_stop = True
        job = self.done(self.submit('pause'), 'failed')
        self.assertIn('STOP reply missing', job['error'])
        self.assertEqual(self.instrument.state()['state'], 'error')
        self.session.tail = (measurement(2),)
        self.done(self.submit('finish'))
        self.assertEqual(self.instrument.state()['committed'], 1)
        self.assertFalse(self.session.config.running)

    def test_resume_timeout_requires_stop_before_finishing(self):
        self.acquire()
        self.done(self.submit('pause'))
        self.session.fail_start = True
        job = self.done(self.submit('resume'), 'failed')
        self.assertIn('START reply missing', job['error'])
        self.assertEqual(self.instrument.state()['state'], 'error')
        # Stale read-back still says stopped; a lost START ACK does not prove it.
        self.assertFalse(self.session.config.running)
        cfg_job = self.submit('configure', config=REQUEST_CONFIG)
        self.done(cfg_job, 'failed')
        with patch('dvm_web.calibration.run_calibration') as workflow:
            cal_job = self.instrument.submit(operation('refresh'), CLIENT, calibration=True)
            self.done(cal_job['id'], 'failed')
            workflow.assert_not_called()
        self.session.tail = (measurement(.125),)
        self.done(self.submit('finish'))
        self.assertEqual(self.instrument.state()['committed'], 1)
        self.assertEqual(self.store.batches[-1][1], 1)

    def test_refresh_during_sampling_does_not_stop_or_enter_workflow(self):
        self.acquire()

        def unused(*_):
            self.fail('refresh should not begin while measuring')

        with patch('dvm_web.calibration.run_calibration', side_effect=unused) as workflow:
            job = self.instrument.submit(operation('refresh'), CLIENT, calibration=True)
            result = self.done(job['id'], 'failed')
            self.assertIn('pause sampling', result['error'])
            self.assertEqual(self.instrument.state()['state'], 'measuring')
            self.assertFalse(self.session.stop_called.is_set())
            workflow.assert_not_called()

    def test_background_writer_error_stops_acquisition_and_marks_incomplete(self):
        self.acquire()
        self.store.append_error = OSError('test background storage failure')
        self.session.frames.put(((measurement(),), False))
        state = eventually(self.instrument.state, lambda s: s['state'] == 'error')
        self.assertEqual((state['received'], state['committed']), (1, 0))
        self.assertIn('test background storage failure', state['error'])
        self.assertTrue(self.session.stop_called.is_set())
        self.close()
        self.assertEqual(self.store.finished, [(self.store.id, 'interrupted')])

    def test_takeover_during_validation_revokes_pending_submission(self):
        entered, release = Event(), Event()
        req = operation('configure', config=REQUEST_CONFIG)

        def validate(value):
            result = validate_config(value)
            entered.set()
            if not release.wait(5):
                raise AssertionError('test validation gate never released')
            return result

        with ThreadPoolExecutor(max_workers=1) as caller:
            with patch('dvm_web.instrument.validate_config', side_effect=validate):
                future = caller.submit(self.instrument.submit, req, CLIENT)
                try:
                    self.assertTrue(entered.wait(4))
                    self.instrument.claim('replacement-owner', takeover=True)
                finally:
                    release.set()
                with self.assertRaises(Conflict):
                    future.result(timeout=4)
        with self.assertRaises(KeyError):
            self.instrument.job(req['request_id'])
        self.assertFalse(any(name == 'set_config' for name, _ in self.session.calls))
