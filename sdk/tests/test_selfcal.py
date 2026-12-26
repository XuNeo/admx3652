import io
import json
import struct
import unittest
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import FrozenInstanceError
from unittest.mock import patch

from dvm_sdk import (Calibration, CalibrationCapabilityError, CalibrationReason,
                     CalibrationResult, Config, DeviceError, SelfCalibration, SelfCalibrationResult, Session)
from dvm_sdk.cli import main
from dvm_sdk.control import Opcode, Result, get_self_cal_arguments, selfcal_arguments
from dvm_sdk.measurement import code_to_voltage
from dvm_sdk.wire import FrameDecoder, encode_frame

NO_CODE = -(1 << 31)


class Instrument:
    def __init__(self):
        self.decoder = FrameDecoder()
        self.out = bytearray()
        self.requests = []
        self.writes = []
        self.now = 0.0
        self.metadata = struct.pack('<IIBB4s', 999_200, 0x12345678, 1, 10, bytes(4))
        self.points = tuple((0x80000000 + i, 0x70000000 + i) for i in range(10))
        self.result = Result.OK
        self.report = None
        self.rates = ((1_000_000, 999_200),)
        self.bank_supported = True
        self.fail_second = False
        self.fail_readback = False
        self.query_result = Result.OK
        self.point_payload = None
        self.clear_result = Result.OK
        self.drop_first = False
        self.drop_all = False
        self.executions = set()

    @property
    def in_waiting(self):
        return len(self.out)

    def write(self, chunk):
        self.writes.append(chunk)
        for body in self.decoder.feed(chunk):
            self.requests.append(body)
            op = Opcode(body[0] & 63)
            args = body[2:]
            response = bytes((0x80, body[1]))
            if op == Opcode.SELF_CAL:
                self.executions.add(body)
                if self.drop_all or (self.drop_first and sum(r[0] == 0x49 for r in self.requests) == 1):
                    continue
                rate = next((actual for request, actual in self.rates
                             if request == int.from_bytes(args[1:5], 'little')), 999_200)
                result = Result.FAILED if self.fail_second and len(self.executions) > 1 else self.result
                report = self.report
                if report is None:
                    report = struct.pack('<BIB', 0 if result == Result.OK else 3,
                                         rate if result == Result.OK else 0, args[0])
                if result == Result.OK and len(self.rates) > 1:
                    self.metadata = struct.pack('<IIBB4s', rate, 0x12345678, 1, 10, bytes(4))
                response = bytes((0x80 | result, body[1])) + report
            elif op == Opcode.GET_SELF_CAL:
                query_rate = int.from_bytes(args[2:], 'little')
                status = Result.INVALID if len(args) > 2 and not self.bank_supported else self.query_result
                if self.fail_readback and self.executions and query_rate:
                    status = Result.FAILED
                response = bytes((0x80 | status, body[1]))
                if status == Result.OK:
                    metadata = self.metadata
                    if query_rate and query_rate != int.from_bytes(metadata[:4], 'little'):
                        metadata = bytes(14)
                    response += (metadata if args[1] == 255 else
                                 self.point_payload if self.point_payload is not None else
                                 struct.pack('<II', *self.points[args[1]]))
            elif op == Opcode.CLEAR_SELF_CAL:
                response = bytes((0x80 | self.clear_result, body[1]))
                if self.clear_result == Result.OK:
                    self.metadata = bytes(14)
            elif op == Opcode.GET_SELF_RATES:
                response += struct.pack('<BII', len(self.rates), *self.rates[args[0]])
            elif op == Opcode.CALIBRATE:
                response += struct.pack('<BiiB', 0, 0x800123, NO_CODE, args[0])
            else:
                raise AssertionError(f'unexpected request {op}')
            self.out.extend(encode_frame(response))
        return len(chunk)

    def read(self, count):
        if not self.out:
            self.now += self.timeout * 100
        count = min(count, 4)
        chunk = bytes(self.out[:count])
        del self.out[:count]
        return chunk

    def close(self):
        pass


def config():
    return Config(1, 1, True, False, False, False, False,
                  0, 0, 140, 999_200, 1_000_800)


class SelfCalibrationTests(unittest.TestCase):
    def test_wire_and_result_and_cache(self):
        for channel in (0, 1):
            with self.subTest(channel=channel):
                port = Instrument()
                session = Session(port)
                session._id = 0x7e
                session.config = config()
                session.calibrations[(channel, 0)] = Calibration(channel, 0, 0, 0, 0, 0, 0)
                session.self_calibrations[channel] = SelfCalibration(channel, 0, 0, False)
                result = session.selfcal(channel, 1_000_000)
                self.assertEqual(result, SelfCalibrationResult(CalibrationReason.NONE, 999_200, channel))
                body = bytes((0x49, 0x7f)) + struct.pack('<BI', channel, 1_000_000)
                self.assertEqual(port.requests[1:], [body])
                self.assertEqual(port.writes[1:], [b'\x7e' + encode_frame(body)])
                self.assertFalse(session.config.running)
                self.assertEqual(session.calibrations, {})
                self.assertEqual(session.self_calibrations, {})

    def test_metadata_then_ten_unsigned_q_points(self):
        for channel in (0, 1):
            with self.subTest(channel=channel):
                port = Instrument()
                session = Session(port)
                table = session.get_self_calibration(channel)
                self.assertEqual(table, SelfCalibration(channel, 999_200, 0x12345678,
                                                        True, port.points))
                self.assertEqual([(r[0], r[2:]) for r in port.requests],
                                 [(0x4a, bytes((channel, slot))) for slot in (255, *range(10))])
                self.assertIs(session.self_calibrations[channel], table)
                self.assertTrue(session.supports_self_calibration)
                with self.assertRaises(FrozenInstanceError):
                    table.valid = False

    def test_absent_table_and_inactive_table_are_distinct(self):
        port = Instrument()
        port.metadata = bytes(14)
        session = Session(port)
        self.assertEqual(session.get_self_calibration(1), SelfCalibration(1, 0, 0, False))
        self.assertEqual(len(port.requests), 1)
        port.metadata = struct.pack('<IIBB4s', 999_200, 123, 0, 10, bytes(4))
        table = session.get_self_calibration(1)
        self.assertEqual(table, SelfCalibration(1, 999_200, 123, False, port.points))
        self.assertEqual(len(port.requests), 12)

    def test_argument_validation_before_sending(self):
        port = Instrument()
        session = Session(port)
        for channel in (-1, 2, 255, True, False, 0.0, 'ch0', None):
            for method, args in ((session.selfcal, (channel, 1000)),
                                 (session.get_self_calibration, (channel,)),
                                 (session.clear_self_calibration, (channel,))):
                with self.subTest(channel=channel, method=method.__name__):
                    with self.assertRaises(ValueError):
                        method(*args)
        for rate in (0, -1, 1 << 32, True, 1000.0, '1000', None):
            with self.subTest(rate=rate), self.assertRaises(ValueError):
                session.selfcal(0, rate)
        for slot in (-1, 10, 254, 256, True, 0.0):
            with self.subTest(slot=slot), self.assertRaises(ValueError):
                get_self_cal_arguments(0, slot)
        self.assertEqual(selfcal_arguments(1, 0xffffffff), struct.pack('<BI', 1, 0xffffffff))
        self.assertEqual(port.requests, [])

    def test_90_second_attempt_retries_same_frame_without_repeating_save(self):
        port = Instrument()
        port.drop_first = True
        session = Session(port)
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            session.selfcal(0, 1_000_000)
        self.assertEqual(port.now, 90.0)
        self.assertEqual(len(port.writes), 3)
        self.assertEqual(port.writes[1], port.writes[2])
        self.assertEqual(len(port.executions), 1)
        self.assertIsNone(session._pending)

    def test_low_rate_attempt_timeout_uses_millihertz(self):
        for rate, expected in ((120_000, 60 + 20_480_000 / 120_000),
                               (1_000_000, 90), (12_500_000, 90)):
            with self.subTest(rate=rate):
                port = Instrument()
                port.drop_first = True
                session = Session(port)
                with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
                    session.selfcal(0, rate)
                self.assertGreaterEqual(port.now, expected)
                self.assertLess(port.now, expected + 5)
                self.assertEqual(len(port.writes), 3)
                self.assertEqual(port.writes[1], port.writes[2])
                self.assertEqual(len(port.executions), 1)

    def test_timeout_reports_unknown_save_and_invalidates_caches(self):
        port = Instrument()
        port.drop_all = True
        session = Session(port)
        session.calibrations[(0, 0)] = Calibration(0, 0, 0, 0, 0, 0, 0)
        session.self_calibrations[0] = SelfCalibration(0, 0, 0, False)
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            with self.assertRaisesRegex(TimeoutError, 'SELF_CAL; save status unknown'):
                session.selfcal(0, 1_000_000)
        self.assertEqual(port.now, 270.0)
        self.assertEqual(len(port.writes), 4)
        self.assertTrue(all(w == port.writes[1] for w in port.writes[1:]))
        self.assertEqual(len(port.executions), 1)
        self.assertEqual(session.calibrations, {})
        self.assertEqual(session.self_calibrations, {})
        self.assertIsNone(session._pending)

    def test_failure_report_stops_but_generic_busy_does_not(self):
        for result, report in ((Result.FAILED, struct.pack('<BIB', 3, 0, 1)),
                               (Result.BUSY, b'')):
            with self.subTest(result=result):
                port = Instrument()
                port.result, port.report = result, report
                session = Session(port)
                session.config = config()
                with self.assertRaises(DeviceError) as error:
                    session.selfcal(1, 1000)
                self.assertEqual(error.exception.result, result)
                self.assertEqual(session.config.running, result == Result.BUSY)
                if report:
                    self.assertEqual(error.exception.calibration.reason,
                                     CalibrationReason.INVALID_ADC_SAMPLES)
                    self.assertEqual(error.exception.calibration.channel, 1)
                else:
                    self.assertIsNone(error.exception.calibration)

    def test_unsupported_is_explicit_and_no_fallback_requests(self):
        for op in ('run', 'list', 'clear'):
            with self.subTest(op=op):
                port = Instrument()
                port.result = port.query_result = port.clear_result = Result.INVALID
                port.report = b''
                session = Session(port)
                method, args = {'run': (session.selfcal, (0, 1000)),
                                'list': (session.get_self_calibration, (0,)),
                                'clear': (session.clear_self_calibration, (0,))}[op]
                with self.assertRaises(CalibrationCapabilityError):
                    method(*args)
                with self.assertRaises(CalibrationCapabilityError):
                    method(*args)
                self.assertFalse(session.supports_self_banks if op == 'run' else session.supports_self_calibration)
                self.assertEqual(len(port.requests), 1)
                self.assertIn(port.requests[0][0], (0x49, 0x4a, 0x4b))

    def test_invalid_request_report_is_not_capability_rejection(self):
        port = Instrument()
        port.result = Result.INVALID
        port.report = struct.pack('<BIB', 7, 0, 0)
        session = Session(port)
        with self.assertRaises(DeviceError) as error:
            session.selfcal(0, 1000)
        self.assertEqual(error.exception.calibration.reason,
                         CalibrationReason.INVALID_RANGE_OR_COEFFICIENTS)
        self.assertIsNone(session.supports_self_calibration)

    def test_metadata_validation_before_point_reads(self):
        good = struct.pack('<IIBB4s', 999_200, 123, 1, 10, bytes(4))
        invalid = (good[:-1], good + b'\x00',
                   struct.pack('<IIBB4s', 999_200, 123, 2, 10, bytes(4)),
                   struct.pack('<IIBB4s', 999_200, 123, 1, 0, bytes(4)),
                   struct.pack('<IIBB4s', 999_200, 123, 0, 9, bytes(4)),
                   struct.pack('<IIBB4s', 0, 123, 1, 10, bytes(4)),
                   struct.pack('<IIBB4s', 999_200, 0, 0, 0, bytes(4)),
                   struct.pack('<IIBB4s', 999_200, 123, 1, 10, b'\x01\x00\x00\x00'))
        metadata, count = SelfCalibration.decode_metadata(good, 0)
        self.assertTrue(metadata.valid)
        self.assertEqual(metadata.points, ())
        self.assertEqual(count, 10)
        for payload in invalid:
            with self.subTest(payload=payload), self.assertRaises(ValueError):
                SelfCalibration.decode_metadata(payload, 0)
        port = Instrument()
        port.metadata = invalid[0]
        session = Session(port)
        session.self_calibrations[0] = SelfCalibration(0, 0, 0, False)
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            with self.assertRaises(TimeoutError):
                session.get_self_calibration(0)
        self.assertTrue(all(r[2:] == b'\x00\xff' for r in port.requests))
        self.assertNotIn(0, session.self_calibrations)
        self.assertGreater(session.invalid_packets, 0)

    def test_invalid_point_does_not_cache_partial_curve(self):
        port = Instrument()
        port.point_payload = bytes(7)
        session = Session(port)
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            with self.assertRaises(TimeoutError):
                session.get_self_calibration(0)
        self.assertEqual([r[2:] for r in port.requests], [b'\x00\xff'] + [b'\x00\x00'] * 3)
        self.assertEqual(session.self_calibrations, {})

    def test_clear_selected_metadata_not_external_calibration(self):
        port = Instrument()
        session = Session(port)
        session.config = config()
        session.self_calibrations = {ch: SelfCalibration(ch, 0, 0, False) for ch in (0, 1)}
        cal = Calibration(0, 0, 0, 0, 0, 0, 0)
        session.calibrations[(0, 0)] = cal
        session.clear_self_calibration(0)
        self.assertEqual([(r[0], r[2:]) for r in port.requests], [(0x4b, b'\x00')])
        self.assertNotIn(0, session.self_calibrations)
        self.assertIn(1, session.self_calibrations)
        self.assertIs(session.calibrations[(0, 0)], cal)
        self.assertFalse(session.config.running)
        self.assertFalse(session.get_self_calibration(0).valid)

    def test_clear_failure_retains_cache_and_running_state(self):
        port = Instrument()
        port.clear_result = Result.FAILED
        session = Session(port)
        session.config = config()
        table = SelfCalibration(0, 999_200, 123, False, port.points)
        session.self_calibrations[0] = table
        with self.assertRaises(DeviceError):
            session.clear_self_calibration(0)
        self.assertIs(session.self_calibrations[0], table)
        self.assertTrue(session.config.running)

    def test_getter_refreshes_metadata_and_preserves_running_state(self):
        port = Instrument()
        session = Session(port)
        session.config = config()
        before = session.get_self_calibration(0)
        port.metadata = struct.pack('<IIBB4s', 777_000, 456, 0, 10, bytes(4))
        after = session.get_self_calibration(0)
        self.assertNotEqual(before, after)
        self.assertEqual(after.rate_mhz, 777_000)
        self.assertEqual(after.fp, 456)
        self.assertFalse(after.valid)
        self.assertIs(session.self_calibrations[0], after)
        self.assertEqual(len(port.requests), 22)
        self.assertTrue(session.config.running)

    def test_malformed_self_report_does_not_claim_success(self):
        for report in (b'', bytes(9), struct.pack('<BIB', 3, 0, 0)):
            with self.subTest(report=report):
                port = Instrument()
                port.report = report
                session = Session(port)
                with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
                    with self.assertRaises(TimeoutError):
                        session.selfcal(0, 1000)
                self.assertEqual(len(port.requests), 4)
                self.assertGreater(session.invalid_packets, 0)

    def test_external_success_invalidates_self_metadata(self):
        session = Session(Instrument())
        session.self_calibrations[0] = SelfCalibration(0, 0, 0, False)
        session.calibrate(0, 0)
        self.assertEqual(session.self_calibrations, {})

    def test_data_has_no_second_self_correction(self):
        session = Session(Instrument())
        session.config = config()
        cal = Calibration(0, 0, 3, 0x800000, 0xa00000, 2_000_000, 0x800000)
        session.calibrations[(0, 0)] = cal
        code = 0x900000
        body = struct.pack('<BBHBi', 1, 1, 0, 0, 1 << 26)
        samples = []
        session.on_measurements = samples.extend
        session.port.out.extend(encode_frame(body))
        while session.port.in_waiting:
            session.poll()
        session.self_calibrations[0] = SelfCalibration(0, 999_200, 123, True,
                                                     ((0xffffffff, 1),) * 10)
        session.port.out.extend(encode_frame(body))
        while session.port.in_waiting:
            session.poll()
        self.assertEqual([r.adc_code for r in samples], [None, None])
        self.assertEqual([r.voltage_v for r in samples], [1.0, 1.0])
        self.assertEqual(samples[0].voltage_v, code_to_voltage(code, 0, session.config,
                                                             session.calibrations))


class SelfCalibrationCliTests(unittest.TestCase):
    def invoke(self, arguments, port=None):
        session = Session(port or Instrument())
        stdout, stderr = io.StringIO(), io.StringIO()
        with patch('dvm_sdk.cli.Session.open', return_value=session), \
                redirect_stdout(stdout), redirect_stderr(stderr):
            result = main(['--device', '/dev/fake', 'calibrate', *arguments])
        return result, stdout.getvalue(), stderr.getvalue(), session

    def test_positional_rate_shows_actual_rate(self):
        for args in (['ch0', 'self', '1000'], ['0', 'self', '1000'],
                     ['1', 'self', '1000.001']):
            with self.subTest(args=args):
                result, stdout, stderr, session = self.invoke(args)
                report = json.loads(stdout)
                self.assertEqual(result, 0)
                self.assertIn('waiting for device result', stderr)
                self.assertIn('saved and verified', stderr)
                self.assertTrue(report['saved'])
                self.assertEqual(report['reason'], 'NONE')
                self.assertEqual(report['rate_mhz'], 999_200)
                requested = 1_000_001 if args[0] == '1' else 1_000_000
                self.assertEqual(report['requested_rate_mhz'], requested)
                self.assertEqual(report['fp'], 0x12345678)
                self.assertEqual(len(report['points']), 10)
                self.assertEqual(session.port.requests[1][2:],
                                 struct.pack('<BI', report['channel'], requested))

    def test_list_and_clear_are_independent(self):
        result, stdout, stderr, session = self.invoke(['ch1', 'self', 'list'])
        self.assertEqual(result, 0)
        self.assertEqual(stderr, '')
        self.assertEqual(json.loads(stdout)['channel'], 1)
        self.assertTrue(all(r[0] in (0x4a, 0x4c) for r in session.port.requests))
        result, stdout, stderr, session = self.invoke(['0', 'self', 'clear'])
        self.assertEqual(result, 0)
        self.assertEqual(stderr, '')
        self.assertEqual(json.loads(stdout), {'cleared': True, 'channel': 0, 'actual_rate_mhz': None})
        self.assertEqual([(r[0], r[2:]) for r in session.port.requests], [(0x4b, b'\x00')])

    def test_bad_cli_arguments_rejected_before_open(self):
        invalid = (['0', 'self'], ['0', 'self', 'run'], ['2', 'self', '1000'],
                   ['0', 'self', '0'], ['0', 'self', '1.0001'],
                   ['0', 'self', 'nan'], ['0', 'self', '4294967.296'],
                   ['0', 'self', 'list', '--rate', '1000'], ['0', 'self', 'clear', '--rate', '1000'],
                   ['0', 'self', '1000', '--gain', 'x1'],
                   ['0', 'self', '1000', '--no-auto-zero'], ['0', 'self', 'delete'])
        for args in invalid:
            with self.subTest(args=args), patch('dvm_sdk.cli.Session.open') as opened:
                with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                    main(['--device', '/dev/fake', 'calibrate', *args])
                self.assertEqual(error.exception.code, 2)
                opened.assert_not_called()

    def test_failed_report_and_timeout_do_not_claim_save(self):
        port = Instrument()
        port.result = Result.FAILED
        port.report = struct.pack('<BIB', 3, 0, 0)
        result, stdout, stderr, _ = self.invoke(['0', 'self', '1000'], port)
        self.assertEqual(result, 1)
        self.assertEqual(stdout, '')
        report = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
        self.assertFalse(report['saved'])
        self.assertEqual(report['reason'], 'INVALID_ADC_SAMPLES')
        port = Instrument()
        port.drop_all = True
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            result, stdout, stderr, _ = self.invoke(['0', 'self', '1000'], port)
        self.assertEqual(result, 1)
        self.assertEqual(stdout, '')
        report = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
        self.assertIsNone(report['saved'])
        self.assertIn('save status unknown', report['error'])

    def test_success_then_query_error_retains_known_save_status(self):
        port = Instrument()
        port.fail_readback = True
        result, stdout, stderr, _ = self.invoke(['0', 'self', '1000'], port)
        self.assertEqual(result, 1)
        self.assertEqual(stdout, '')
        report = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
        self.assertTrue(report['saved'])
        self.assertEqual(report['reason'], 'NONE')
        self.assertIn('GET_SELF_CAL', report['error'])

    def test_all_rates_keeps_previous_success_and_stops_on_failure(self):
        for fail in (True, False):
            with self.subTest(fail=fail):
                port = Instrument()
                port.rates = ((1_000_000, 999_200), (5_000_000, 5_000_000),
                              (10_000_000, 10_000_000))
                port.fail_second = fail
                code, stdout, stderr, _ = self.invoke(['ch0', 'self', '--all-rates'], port)
                reports = [json.loads(line) for line in stdout.splitlines()]
                self.assertEqual(code, int(fail))
                self.assertEqual([r['actual_rate_mhz'] for r in reports],
                                 [999_200] if fail else [999_200, 5_000_000, 10_000_000])
                self.assertTrue(all(report['saved'] for report in reports))
                self.assertEqual(len(port.executions), 2 if fail else 3)
                if fail:
                    rejected = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
                    self.assertEqual(rejected['requested_rate_mhz'], 5_000_000)
                    self.assertFalse(rejected['saved'])
                    self.assertIn('stopped after 1/3 verified', stderr)
                    self.assertNotIn('[3/3]', stderr)
                else:
                    self.assertIn('all 3/3 rates saved and verified', stderr)
                self.assertIn('[1/3] ch0 self 1000 SPS (actual 999.2 SPS): starting', stderr)

    def test_all_rates_probes_read_only_before_mutating(self):
        port = Instrument()
        port.bank_supported = False
        code, stdout, stderr, _ = self.invoke(['ch0', 'self', '--all-rates'], port)
        self.assertEqual(code, 1)
        self.assertFalse(stdout)
        self.assertFalse(port.executions)
        self.assertIn('does not support multi-rate', stderr)

    def test_all_rates_logs_before_first_reply_and_while_waiting(self):
        class DelayedInstrument(Instrument):
            pending = b''

            def write(self, chunk):
                n = super().write(chunk)
                if self.requests[-1][0] == 0x49:
                    self.assert_started()
                    self.pending = bytes(self.out)
                    self.out.clear()
                return n

            def read(self, count):
                if self.pending and self.now >= 32:
                    self.assert_waiting()
                    self.out.extend(self.pending)
                    self.pending = b''
                return super().read(count)

        port = DelayedInstrument()
        stdout, stderr = io.StringIO(), io.StringIO()

        def assert_started():
            self.assertIn('[1/1] ch0 self 1000 SPS (actual 999.2 SPS): starting', stderr.getvalue())
            self.assertEqual(stdout.getvalue(), '')

        def assert_waiting():
            self.assertRegex(stderr.getvalue(), r'waiting for device result; 1[56]s elapsed \(attempt 1/3\)')
            self.assertEqual(stdout.getvalue(), '')

        port.assert_started = assert_started
        port.assert_waiting = assert_waiting
        with (patch('dvm_sdk.cli.Session.open', return_value=Session(port)),
              patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now),
              redirect_stdout(stdout), redirect_stderr(stderr)):
            code = main(['--device', 'test', 'calibrate', 'ch0', 'self', '--all-rates'])
        self.assertEqual(code, 0)
        self.assertTrue(json.loads(stdout.getvalue())['saved'])
        self.assertIn('all 1/1 rates saved and verified', stderr.getvalue())

    def test_retry_log_retains_same_wire_request(self):
        port = Instrument()
        port.drop_first = True
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            code, stdout, stderr, _ = self.invoke(['ch0', 'self', '1000'], port)
        self.assertEqual(code, 0)
        self.assertTrue(json.loads(stdout)['saved'])
        self.assertIn('retried same request; 90s elapsed (attempt 2/3)', stderr)
        writes = [frame for request, frame in zip(port.requests, port.writes) if request[0] == 0x49]
        self.assertEqual(len(writes), 2)
        self.assertEqual(writes[0], writes[1])

    def test_interrupt_during_request_and_readback_reports_correct_save_state(self):
        for during_readback in (False, True):
            with self.subTest(during_readback=during_readback):
                path = 'get_self_calibration' if during_readback else 'selfcal'
                with patch.object(Session, path, side_effect=KeyboardInterrupt):
                    code, stdout, stderr, _ = self.invoke(['ch0', 'self', '--all-rates'])
                self.assertEqual((code, stdout), (130, ''))
                self.assertIn('saved, readback not verified' if during_readback else 'save status unknown', stderr)
                self.assertIn('stopped after 0/1 verified', stderr)

    def test_unsupported_and_failed_clear_are_not_success(self):
        port = Instrument()
        port.result = Result.INVALID
        port.report = b''
        result, stdout, stderr, _ = self.invoke(['0', 'self', '1000'], port)
        self.assertEqual(result, 1)
        self.assertEqual(stdout, '')
        report = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
        self.assertIsNone(report['saved'])
        self.assertIn('does not support', report['error'])
        port = Instrument()
        port.clear_result = Result.FAILED
        result, stdout, stderr, _ = self.invoke(['1', 'self', 'clear'], port)
        self.assertEqual(result, 1)
        self.assertEqual(stdout, '')
        self.assertIn('CLEAR_SELF_CAL: FAILED', stderr)


if __name__ == '__main__':
    unittest.main()
