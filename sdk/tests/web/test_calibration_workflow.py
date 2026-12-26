import json
import unittest
from dataclasses import replace
from threading import Event

from dvm_sdk import (Calibration, CalibrationCapabilityError, CalibrationPoint,
                     CalibrationReason, CalibrationResult, DeviceError,
                     SelfCalibration, SelfCalibrationResult)
from dvm_sdk.control import Opcode, Result
from dvm_web.calibration import (WorkflowError, read_calibrations, run_calibration,
                                 validate_calibration)


class FakeSession:
    rates = ((60_000, 59_920), (100_000, 100_000), (398_000, 397_500))
    points = tuple((n * 256, n * 256 + 1) for n in range(10))

    def __init__(self):
        self.calls = []
        self.faults = {}
        self.tables = {}
        self.report_override = None
        self.table_override = None

    def call(self, *key):
        self.calls.append(key)
        if key in self.faults:
            raise self.faults[key]

    def get_self_rates(self):
        self.call('rates')
        return self.rates

    def get_calibration(self, channel, gain):
        self.call('ext_get', channel, gain)
        reference = (2_000_000, 10_000_000, 200_000)[gain]
        return Calibration(channel, gain, 3, 8_380_000, 15_000_000, reference, 22,
                           (CalibrationPoint(gain, 10_000_000, reference // 4, channel, gain),))

    def get_self_calibration(self, channel, rate_mhz):
        self.call('self_get', channel, rate_mhz)
        return self.tables.get((channel, rate_mhz), SelfCalibration(channel, 0, 0, False))

    def calibrate(self, channel, reference_uv, gain):
        self.call('external', channel, reference_uv, gain)
        return CalibrationResult(CalibrationReason.NONE, None, 8_388_608)

    def selfcal(self, channel, rate_mhz, *, on_wait):
        self.call('self', channel, rate_mhz)
        on_wait(15, 1)
        on_wait(94, 2)
        actual = dict(self.rates)[rate_mhz]
        table = SelfCalibration(channel, actual, 43, True, self.points)
        self.tables[channel, actual] = self.table_override or table
        return self.report_override or SelfCalibrationResult(CalibrationReason.NONE, actual, channel)

    def clear_calibration(self, channel, gain, *, inl_only):
        self.call('clear_external', channel, gain, inl_only)

    def delete_calibration_point(self, channel, gain, slot):
        self.call('delete_external', channel, gain, slot)

    def clear_self_calibration(self, channel, rate_mhz):
        self.call('clear_self', channel, rate_mhz)
        self.tables = {key: val for key, val in self.tables.items()
                       if key[0] != channel or (rate_mhz and key[1] != rate_mhz)}


class CalibrationWorkflowTests(unittest.TestCase):
    def setUp(self):
        self.session = FakeSession()
        self.stages = []

    def run_job(self, action, channel=1, **kwargs):
        return run_calibration(self.session, {'action': action, 'channel': channel, **kwargs},
                               self.stages.append)

    def test_invalid_requests_do_not_touch_session_or_emit_progress(self):
        ext = {'action': 'external', 'channel': 1, 'reference_uv': 0}
        cases = [None, [], {}, {'action': []}, {'action': 'oops'},
                 {'action': 'refresh', 'channel': False},
                 {'action': 'external', 'channel': 0},
                 {'action': 'self', 'channel': 0},
                 {'action': 'self', 'channel': 0, 'all_rates': 1},
                 {'action': 'self', 'channel': 0, 'all_rates': True, 'rate_mhz': 100_000},
                 *({'action': 'self', 'channel': 0, 'rate_mhz': rate}
                   for rate in [50_000, 12_500_001, 100_000.0, False, None]),
                 {'action': 'clear_self', 'channel': 0, 'rate_mhz': False},
                 {'action': 'clear_self', 'channel': 0, 'all_rates': False},
                 {'action': 'clear_self', 'channel': 0, 'all_rates': 1},
                 {'action': 'clear_self', 'channel': 0, 'all_rates': True, 'rate_mhz': 100_000},
                 {'action': 'clear_external', 'channel': 0, 'inl_only': 1},
                 {'action': 'delete_external', 'channel': 0, 'slot': 7},
                 *({'action': 'delete_external', 'channel': 0, 'slot': slot, 'gain': 2}
                   for slot in [-1, 8, False, None]),
                 {'action': 'delete_external', 'channel': 0, 'slot': 0, 'gain': 255},
                 dict(ext, rate_mhz=100_000),
                 *(dict(ext, channel=ch) for ch in [-1, 2, True, '0', None]),
                 *(dict(ext, gain=g) for g in [-1, 3, 256, True, '2', 1.0, None]),
                 *(dict(ext, reference_uv=uv) for uv in [-1, 10_000_001, False, '0', 0.0, None])]
        for request in cases:
            with self.subTest(request=request), self.assertRaises(ValueError):
                run_calibration(self.session, request, self.stages.append)
        self.assertEqual(self.session.calls, [])
        self.assertEqual(self.stages, [])

    def test_validation_returns_copy_and_is_idempotent(self):
        request = {'action': 'external', 'channel': 0, 'reference_uv': 10_000_000,
                   'request_id': 'handled-by-owner'}
        normalized = validate_calibration(request)
        self.assertEqual(normalized, dict(request, gain=255))
        self.assertEqual(validate_calibration(normalized), normalized)
        self.assertNotIn('gain', request)
        self.assertEqual(validate_calibration({'action': 'refresh'}), {'action': 'refresh'})
        clear = validate_calibration({'action': 'clear_self', 'channel': 0, 'all_rates': True})
        self.assertEqual(clear, {'action': 'clear_self', 'channel': 0, 'rate_mhz': 0})
        self.assertEqual(validate_calibration(clear), clear)

    def test_full_snapshot_has_exact_json_contract_and_query_keys(self):
        self.session.tables[1, 59_920] = SelfCalibration(1, 59_920, 3, False, self.session.points)
        snapshot = read_calibrations(self.session, self.stages.append)
        self.assertEqual(snapshot, json.loads(json.dumps(snapshot)))
        self.assertEqual(set(snapshot), {'external', 'self', 'rates', 'updated_ns', 'error'})
        self.assertIsNone(snapshot['error'])
        self.assertGreater(snapshot['updated_ns'], 0)
        self.assertEqual(snapshot['rates'], [[60_000, 59_920], [100_000, 100_000], [398_000, 397_500]])
        self.assertEqual(snapshot['external'][0], {
            'channel': 0, 'gain': 0, 'zero_ready': True, 'valid': True, 'zero_code': 8_380_000,
            'reference_code': 15_000_000, 'reference_uv': 2_000_000, 'az_code': 22,
            'points': [{'slot': 0, 'code': 10_000_000, 'uv': 500_000}],
        })
        self.assertEqual([(row['channel'], row['gain']) for row in snapshot['external']],
                         [(ch, gain) for ch in (0, 1) for gain in range(3)])
        self.assertEqual(snapshot['self'][0], {'channel': 0, 'rate_mhz': 59_920, 'fp': 0,
                                               'valid': False, 'points': []})
        self.assertEqual(snapshot['self'][3]['points'], [list(p) for p in self.session.points])
        self.assertFalse(snapshot['self'][3]['valid'])
        self.assertEqual([c for c in self.session.calls if c[0] == 'self_get'],
                         [('self_get', ch, actual) for ch in (0, 1) for _, actual in self.session.rates])

    def test_refresh_is_read_only(self):
        result = run_calibration(self.session, {'action': 'refresh'}, self.stages.append)
        self.assertIsNone(result['saved'])
        self.assertEqual(len(result['snapshot']['external']), 6)
        self.assertEqual({c[0] for c in self.session.calls}, {'rates', 'ext_get', 'self_get'})

    def test_external_success_reads_full_snapshot_after_save(self):
        result = self.run_job('external', reference_uv=0, gain=2)
        self.assertEqual(self.session.calls[:2], [('external', 1, 0, 2), ('rates',)])
        self.assertIs(result['saved'], True)
        self.assertEqual(result['report']['reason'], 'NONE')
        self.assertEqual(len(result['snapshot']['external']), 6)
        self.assertEqual(len(result['snapshot']['self']), 6)

    def test_external_save_state_distinguishes_rejection_timeout_and_read_failure(self):
        command = ('external', 1, 10_000_000, 255)
        failure_report = CalibrationResult(CalibrationReason.ZERO_REQUIRED, None, None, 2, 1)
        for fault_key, exc, saved in [
            (command, DeviceError(Opcode.CALIBRATE, Result.FAILED, failure_report), False),
            (command, DeviceError(Opcode.CALIBRATE, Result.BUSY), False),
            (command, DeviceError(Opcode.CALIBRATE, Result.FAILED), None),
            (command, TimeoutError('missing reply'), None),
            (command, ValueError('unexpected payload'), None),
            (('ext_get', 1, 2), OSError('readback lost'), True),
        ]:
            with self.subTest(fault_key=fault_key, exc=exc):
                self.session.calls.clear()
                self.session.faults = {fault_key: exc}
                with self.assertRaises(WorkflowError) as cm:
                    self.run_job('external', reference_uv=10_000_000)
                self.assertIs(cm.exception.saved, saved)
                if fault_key == command:
                    self.assertEqual(self.session.calls, [command])
                if getattr(exc, 'calibration', None) is failure_report:
                    self.assertEqual(cm.exception.detail['report']['reason'], 'ZERO_REQUIRED')

    def test_management_routes_exact_gain_slot_and_actual_rate(self):
        for action, fields, call in [
            ('clear_external', {}, ('clear_external', 1, 255, False)),
            ('clear_external', {'gain': 2, 'inl_only': True}, ('clear_external', 1, 2, True)),
            ('delete_external', {'gain': 0, 'slot': 7}, ('delete_external', 1, 0, 7)),
            ('clear_self', {'rate_mhz': 59_920}, ('clear_self', 1, 59_920)),
            ('clear_self', {'all_rates': True}, ('clear_self', 1, 0)),
            ('clear_self', {}, ('clear_self', 1, 0)),
        ]:
            with self.subTest(action=action, fields=fields):
                self.session.calls.clear()
                self.assertIs(self.run_job(action, **fields)['saved'], True)
                self.assertEqual(self.session.calls[:2], [call, ('rates',)])

    def test_self_sends_discovered_request_reads_returned_actual_and_reports_wait(self):
        result = self.run_job('self', rate_mhz=60_000)
        self.assertEqual(self.session.calls[:3], [('rates',), ('self', 1, 60_000),
                                                 ('self_get', 1, 59_920)])
        self.assertEqual(result['entries'][0]['requested_rate_mhz'], 60_000)
        self.assertEqual(result['entries'][0]['rate_mhz'], 59_920)
        self.assertIs(result['saved'], True)
        self.assertTrue(any('15s elapsed (attempt 1/3)' in stage for stage in self.stages))
        self.assertTrue(any('94s elapsed (attempt 2/3)' in stage for stage in self.stages))
        self.assertFalse(any('%' in stage for stage in self.stages))

    def test_self_discovery_error_or_unlisted_rate_does_not_launch(self):
        for fault in [None, CalibrationCapabilityError('unsupported'), TimeoutError('discovery lost')]:
            self.session.calls.clear()
            self.session.faults = {('rates',): fault} if fault else {}
            with self.subTest(fault=fault), self.assertRaises(WorkflowError) as cm:
                self.run_job('self', rate_mhz=59_920)
            self.assertIs(cm.exception.saved, False)
            self.assertEqual(self.session.calls, [('rates',)])

    def test_wrong_device_result_does_not_query_wrong_table(self):
        for rate, channel in [(100_000, 1), (59_920, 0)]:
            self.session.calls.clear()
            self.session.report_override = SelfCalibrationResult(CalibrationReason.NONE, rate, channel)
            with self.subTest(rate=rate, channel=channel), self.assertRaises(WorkflowError) as cm:
                self.run_job('self', rate_mhz=60_000)
            self.assertIs(cm.exception.saved, True)
            self.assertEqual(cm.exception.detail['report']['rate_mhz'], rate)
            self.assertEqual(self.session.calls, [('rates',), ('self', 1, 60_000)])

    def test_verification_requires_same_key_valid_and_ten_points(self):
        good = SelfCalibration(1, 59_920, 43, True, self.session.points)
        for table in [replace(good, rate_mhz=100_000), replace(good, valid=False),
                      replace(good, points=()), replace(good, channel=0)]:
            with self.subTest(table=table), self.assertRaises(WorkflowError) as cm:
                self.session.table_override = table
                self.run_job('self', rate_mhz=60_000)
            self.assertIs(cm.exception.saved, True)
            self.assertEqual(cm.exception.detail['entries'], [])

    def test_all_rates_uses_firmware_order_and_keeps_confirmed_entries_on_failure(self):
        for key, fault, saved in [
            (('self', 1, 100_000), TimeoutError('lost save response'), None),
            (('self', 1, 100_000), DeviceError(Opcode.SELF_CAL, Result.BUSY), False),
            (('self_get', 1, 100_000), TimeoutError('lost readback'), True),
        ]:
            with self.subTest(key=key, fault=fault):
                self.session.calls.clear()
                self.session.faults = {key: fault}
                with self.assertRaises(WorkflowError) as cm:
                    self.run_job('self', all_rates=True)
                err = cm.exception
                self.assertIs(err.saved, saved)
                self.assertEqual(err.detail['requested_rate_mhz'], 100_000)
                self.assertEqual([entry['rate_mhz'] for entry in err.detail['entries']], [59_920])
                self.assertEqual([c for c in self.session.calls if c[0] == 'self'],
                                 [('self', 1, 60_000), ('self', 1, 100_000)])
        self.session.faults.clear()
        result = self.run_job('self', all_rates=True)
        self.assertEqual([row['rate_mhz'] for row in result['entries']],
                         [59_920, 100_000, 397_500])

    def test_cancellation_waits_for_current_rate_and_never_launches_next(self):
        cancel = Event()

        def during_sdk(stage):
            self.stages.append(stage)
            if '15s elapsed' in stage:
                cancel.set()

        request = {'action': 'self', 'channel': 1, 'all_rates': True}
        with self.assertRaises(WorkflowError) as cm:
            run_calibration(self.session, request, during_sdk, cancel)
        self.assertTrue(cm.exception.detail['cancelled'])
        self.assertIs(cm.exception.saved, True)
        self.assertEqual([row['rate_mhz'] for row in cm.exception.detail['entries']], [59_920])
        self.assertEqual(self.session.calls, [('rates',), ('self', 1, 60_000), ('self_get', 1, 59_920)])
        self.assertTrue(any('94s elapsed' in stage for stage in self.stages))
        self.session.calls.clear()
        with self.assertRaises(WorkflowError) as cm:
            run_calibration(self.session, request, self.stages.append, cancel)
        self.assertIs(cm.exception.saved, False)
        self.assertEqual(self.session.calls, [('rates',)])

    def test_cancel_on_final_inflight_rate_still_verifies_success(self):
        cancel = Event()

        def progress(stage):
            if '15s elapsed' in stage:
                cancel.set()

        result = run_calibration(self.session, {'action': 'self', 'channel': 1, 'rate_mhz': 60_000},
                                 progress, cancel)
        self.assertTrue(cancel.is_set())
        self.assertIs(result['saved'], True)
        self.assertEqual(result['entries'][0]['rate_mhz'], 59_920)

    def test_snapshot_failure_after_all_rates_retains_verified_entries(self):
        self.session.faults[('ext_get', 0, 2)] = TimeoutError('external snapshot read failed')
        with self.assertRaisesRegex(WorkflowError, 'external snapshot read failed') as cm:
            self.run_job('self', all_rates=True)
        self.assertIs(cm.exception.saved, True)
        self.assertEqual([entry['rate_mhz'] for entry in cm.exception.detail['entries']],
                         [59_920, 100_000, 397_500])
        self.assertNotIn('snapshot', cm.exception.detail)

    def test_readback_failure_does_not_return_partial_snapshot(self):
        self.session.faults[('self_get', 1, 397_500)] = TimeoutError('final read failed')
        with self.assertRaisesRegex(WorkflowError, 'final read failed') as cm:
            self.run_job('refresh')
        self.assertIsNone(cm.exception.saved)
        self.assertNotIn('snapshot', cm.exception.detail)


if __name__ == '__main__':
    unittest.main()
