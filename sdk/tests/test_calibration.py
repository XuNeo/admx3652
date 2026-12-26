import io
import json
import struct
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest.mock import patch

from dvm_sdk import (Calibration, CalibrationReason, CalibrationResult, DeviceError,
                     SelfCalibration, Session)
from dvm_sdk.cli import main
from dvm_sdk.control import Opcode, Result, calibrate_arguments, decode_response
from dvm_sdk.wire import FrameDecoder, encode_frame

NO_CODE = -(1 << 31)


class Instrument:
    def __init__(self, result=Result.OK, payload=b'', drop_first=False):
        self.result = result
        self.payload = payload
        self.drop_first = drop_first
        self.decoder = FrameDecoder()
        self.requests = []
        self.out = bytearray()
        self.now = 0.0

    @property
    def in_waiting(self):
        return len(self.out)

    def write(self, chunk):
        for body in self.decoder.feed(chunk):
            self.requests.append(body)
            if body[0] == 0x41:
                config = struct.pack('<BBBBHII', 0, 7, 0, 0, 1, 100_000, 10_000_000)
                self.out.extend(encode_frame(bytes((0x80, body[1])) + config))
            elif body[0] == 0x46:
                self.out.extend(encode_frame(bytes((0x80, body[1])) + bytes(14)))
            elif body[0] == 0x45 and (not self.drop_first or len(self.requests) > 1):
                self.out.extend(encode_frame(bytes((0x80 | self.result, body[1])) + self.payload))
        return len(chunk)

    def read(self, count):
        if not self.out:
            self.now += self.timeout
        count = min(count, 4)
        chunk = bytes(self.out[:count])
        del self.out[:count]
        return chunk

    def close(self):
        pass


class CalibrationTests(unittest.TestCase):
    def test_decode_distinguishes_rejection_from_failed_job(self):
        args = calibrate_arguments(0, 0)
        self.assertIsNone(decode_response(Opcode.CALIBRATE, args, Result.BUSY, b''))
        payload = struct.pack('<BiiB', CalibrationReason.UNSTABLE, 123, NO_CODE, 1)
        report = decode_response(Opcode.CALIBRATE, args, Result.FAILED, payload)
        self.assertEqual(report.reason, CalibrationReason.UNSTABLE)
        self.assertEqual(report.failed_channels, (0,))
        with self.assertRaisesRegex(ValueError, 'inconsistent'):
            decode_response(Opcode.CALIBRATE, args, Result.OK, payload)
        with self.assertRaisesRegex(ValueError, 'unexpected'):
            decode_response(Opcode.STOP, b'', Result.FAILED, payload)

    def test_wire_golden(self):
        for channel, golden in ((0, '45 7d 5e 00 3e 0d 03 00 d1 70 7e'),
                                (1, '45 7d 5e 01 3e 0d 03 00 95 7b 7e')):
            with self.subTest(channel=channel):
                body = bytes((0x45, 0x7e)) + calibrate_arguments(channel, 199_998)
                self.assertEqual(encode_frame(body), bytes.fromhex(golden))

    def test_round_encoding_and_stopped_state(self):
        for channel in (0, 1):
            for uv in (0, 199_998, 2_000_012, 10_000_000):
                with self.subTest(channel=channel, reference_uv=uv):
                    codes = (0x800003, None) if channel == 0 else (None, 0x800007)
                    payload = struct.pack('<BiiB', 0, *(NO_CODE if c is None else c for c in codes), 0)
                    self.assertEqual(len(payload), 10)
                    port = Instrument(payload=payload)
                    session = Session(port)
                    self.assertTrue(session.get_config().running)
                    result = session.calibrate(channel, uv)
                    self.assertEqual(result, CalibrationResult(CalibrationReason.NONE, *codes))
                    self.assertEqual(port.requests[-1][0], 0x45)
                    self.assertEqual(port.requests[-1][2:], bytes((channel,)) + uv.to_bytes(4, 'little'))
                    self.assertEqual(len(port.requests), 2)  # GET and CAL only; no START or STOP
                    self.assertFalse(session.config.running)

    def test_invalid_sdk_arguments_are_not_sent(self):
        port = Instrument()
        session = Session(port)
        for uv in (-1, 10_000_001, 2.0, '2', True, False, None):
            with self.subTest(uv=uv), self.assertRaises(ValueError):
                session.calibrate(0, uv)
        self.assertEqual(port.requests, [])

    def test_invalid_sdk_channels_are_not_sent(self):
        port = Instrument()
        session = Session(port)
        for channel in (-1, 2, 255, 256, 0.0, 1.0, '0', 'ch1', True, False, None):
            with self.subTest(channel=channel):
                with self.assertRaises(ValueError):
                    calibrate_arguments(channel, 0)
                with self.assertRaises(ValueError):
                    session.calibrate(channel, 0)
        self.assertEqual(port.requests, [])

    def test_sdk_requires_channel_and_reference(self):
        port = Instrument()
        session = Session(port)
        for args in ((), (0,), (199_998,)):
            with self.subTest(args=args):
                with self.assertRaises(TypeError):
                    calibrate_arguments(*args)
                with self.assertRaises(TypeError):
                    session.calibrate(*args)
        self.assertEqual(port.requests, [])

    def test_nonzero_point_requires_selected_channel_zero(self):
        for channel in (0, 1):
            with self.subTest(channel=channel):
                payload = struct.pack('<BiiB', 2, NO_CODE, NO_CODE, 1 << channel)
                port = Instrument(Result.FAILED, payload)
                with self.assertRaises(DeviceError) as error:
                    Session(port).calibrate(channel, 199_998)
                self.assertEqual(error.exception.calibration.reason, CalibrationReason.ZERO_REQUIRED)
                self.assertEqual(error.exception.calibration.failed_channels, (channel,))
                self.assertEqual(port.requests[0][2:], struct.pack('<BI', channel, 199_998))
                self.assertEqual(len(port.requests), 1)

    def test_calibration_error_has_details_and_stops(self):
        port = Instrument(Result.FAILED, struct.pack('<BiiB', 5, 0x7fffe5, NO_CODE, 0x09))
        session = Session(port)
        self.assertTrue(session.get_config().running)
        with self.assertRaises(DeviceError) as error:
            session.calibrate(0, 0)
        self.assertEqual(error.exception.result, Result.FAILED)
        self.assertEqual(error.exception.calibration,
                         CalibrationResult(CalibrationReason.INPUT_MISMATCH, 0x7fffe5, None, 1, 2))
        self.assertFalse(session.config.running)

    def test_context_decodes_first_reason_mask_and_front_end_gain(self):
        for context, channels, gain in ((0x00, (), None), (0x01, (0,), 0),
                                        (0x06, (1,), 1), (0x0b, (0, 1), 2)):
            with self.subTest(context=context):
                # Both coarse values are present; membership comes only from the mask.
                packed = struct.pack('<BiiB', 4, 0, 0xffffff, context)
                detail = CalibrationResult.decode(packed)
                self.assertEqual((detail.reason, detail.failed_channels, detail.gain),
                                 (CalibrationReason.UNSTABLE, channels, gain))
        for payload in (struct.pack('<Bii', 4, 50, 60),
                        struct.pack('<BiiB', 4, 50, 60, 0x0d),
                        struct.pack('<BiiB', 4, -1, 0, 0),
                        struct.pack('<BiiB', 4, 0, 0x1000000, 0)):
            with self.assertRaises(ValueError):
                CalibrationResult.decode(payload)

    def test_generic_busy_does_not_stop_cached_stream(self):
        port = Instrument(Result.BUSY)
        session = Session(port)
        self.assertTrue(session.get_config().running)
        with self.assertRaises(DeviceError) as error:
            session.calibrate(0, 0)
        self.assertEqual(error.exception.result, Result.BUSY)
        self.assertIsNone(error.exception.calibration)
        self.assertTrue(session.config.running)

    def test_retry_resends_same_request_after_longer_window(self):
        port = Instrument(payload=struct.pack('<BiiB', 0, 0, 0, 0), drop_first=True)
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            Session(port).calibrate(1, 0)
        self.assertEqual(len(port.requests), 2)
        self.assertEqual(port.requests[0], port.requests[1])
        self.assertEqual(port.requests[0][2:], struct.pack('<BI', 1, 0))
        self.assertAlmostEqual(port.now, 6.0)

    def test_success_requires_success_diagnostic_payload(self):
        for payload in (b'', struct.pack('<BiiB', 6, 0, 0, 0)):
            with self.subTest(payload=payload):
                port = Instrument(payload=payload)
                session = Session(port)
                with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
                    with self.assertRaisesRegex(TimeoutError, 'save status unknown'):
                        session.calibrate(0, 0)
                self.assertEqual(session.invalid_packets, 3)

    def test_lost_transport_after_calibrate_write_invalidates_caches(self):
        for error in (OSError('disconnected'), KeyboardInterrupt()):
            with self.subTest(error=error):
                port = Instrument(payload=struct.pack('<BiiB', 0, 0, 0, 0))
                session = Session(port)
                session.calibrations[0, 0] = Calibration(0, 0, 0, 0, 0, 0, 0)
                session.self_calibrations[0] = SelfCalibration(0, 0, 0, False)
                with patch.object(port, 'read', side_effect=error), self.assertRaises(type(error)):
                    session.calibrate(0, 0)
                self.assertEqual(len(port.requests), 1)
                self.assertEqual(session.calibrations, {})
                self.assertEqual(session.self_calibrations, {})


class CalibrationCliTests(unittest.TestCase):
    def run_cli(self, port, *args):
        stdout, stderr = io.StringIO(), io.StringIO()
        with (patch('dvm_sdk.cli.Session.open', return_value=Session(port)),
              redirect_stdout(stdout), redirect_stderr(stderr)):
            code = main(['--device', 'test', 'calibrate', *args])
        return code, stdout.getvalue(), stderr.getvalue()

    def test_gain_success_prints_selected_channel_and_saved(self):
        port = Instrument(payload=struct.pack('<BiiB', 0, NO_CODE, 9_940_000, 0))
        code, stdout, stderr = self.run_cli(port, 'ch1', 'ext', '9.987654')
        self.assertEqual(code, 0)
        self.assertIn('ch1 ext 9.987654 V (auto gain): waiting', stderr)
        self.assertIn('saved; acquisition stopped', stderr)
        self.assertEqual(json.loads(stdout), {
            'reference_uv': 9_987_654, 'result': 'OK', 'saved': True, 'reason': 'NONE',
            'ch0_raw_code': None, 'ch1_raw_code': 9_940_000, 'failed_channels': [],
            'gain': None, 'error': None,
        })
        self.assertEqual(port.requests[0][2:], struct.pack('<BI', 1, 9_987_654))

    def test_channel_numbers_and_names(self):
        for text, channel in (('0', 0), ('1', 1), ('ch0', 0), ('ch1', 1)):
            with self.subTest(channel=text):
                port = Instrument(payload=struct.pack('<BiiB', 0, NO_CODE, NO_CODE, 0))
                self.assertEqual(self.run_cli(port, text, 'ext', '0')[0], 0)
                self.assertEqual(port.requests[0][2:], struct.pack('<BI', channel, 0))

    def test_exact_decimal_voltage(self):
        for text, uv in (('0', 0), ('0.0000000', 0), ('.199998', 199_998),
                         ('0.199998000', 199_998), ('10.000000', 10_000_000)):
            with self.subTest(text=text):
                port = Instrument(payload=struct.pack('<BiiB', 0, 0, 0, 0))
                self.assertEqual(self.run_cli(port, '0', 'ext', text)[0], 0)
                self.assertEqual(port.requests[0][2:], b'\x00' + uv.to_bytes(4, 'little'))

    def test_invalid_arguments_do_not_open_port(self):
        for args in ((), ('0',), ('ch1',), ('0.199998',), ('0.2', 'ext', '0.199998'),
                     ('0', 'ext', '10.000001'), ('1', 'ext', '2.0000001'),
                     ('0', 'ext', '9.00000000000000000000000000001'), ('0', 'ext', 'NaN'), ('0', 'ext', '.'),
                     ('0', 'ext', '-1'), ('0', 'ext', '1e-1'), ('0', 'ext', '１'), ('0', 'ext', '0', '0')):
            with (self.subTest(args=args), patch('dvm_sdk.cli.Session.open') as open_port,
                  redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error):
                main(['--device', 'test', 'calibrate', *args])
            self.assertEqual(error.exception.code, 2)
            open_port.assert_not_called()

    def test_invalid_channels_do_not_open_port(self):
        for channel in ('-1', '2', '255', 'ch2', 'ch0,ch1', 'all', 'az0', 'ref0',
                        '0.0', '00', 'True', '１', ''):
            with (self.subTest(channel=channel), patch('dvm_sdk.cli.Session.open') as open_port,
                  redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error):
                main(['--device', 'test', 'calibrate', channel, 'ext', '0'])
            self.assertEqual(error.exception.code, 2)
            open_port.assert_not_called()

    def test_nonzero_without_selected_channel_zero_is_reported(self):
        port = Instrument(Result.FAILED, struct.pack('<BiiB', 2, NO_CODE, NO_CODE, 2))
        code, stdout, stderr = self.run_cli(port, 'ch1', 'ext', '0.199998')
        self.assertEqual((code, stdout), (1, ''))
        report = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
        self.assertEqual(report['reason'], 'ZERO_REQUIRED')
        self.assertEqual(report['failed_channels'], [1])
        self.assertFalse(report['saved'])
        self.assertEqual(port.requests[0][2:], struct.pack('<BI', 1, 199_998))

    def test_error_reports_reason_and_readings_without_claiming_saved(self):
        port = Instrument(Result.FAILED, struct.pack('<BiiB', 6, 0x900000, NO_CODE, 0))
        code, stdout, stderr = self.run_cli(port, '0', 'ext', '0.2')
        self.assertEqual((code, stdout), (1, ''))
        self.assertEqual(json.loads(next(line for line in stderr.splitlines() if line.startswith('{'))), {
            'reference_uv': 200_000, 'result': 'FAILED', 'saved': False, 'reason': 'STORAGE_FAILURE',
            'ch0_raw_code': 0x900000, 'ch1_raw_code': None, 'failed_channels': [], 'gain': None,
            'error': None,
        })

    def test_zero_failure_reports_only_channels_for_first_reason_and_actual_gain(self):
        port = Instrument(Result.FAILED, struct.pack('<BiiB', 4, 0x800032, 0x7fffc4, 0x06))
        code, stdout, stderr = self.run_cli(port, 'ch1', 'ext', '0')
        self.assertEqual((code, stdout), (1, ''))
        self.assertEqual(json.loads(next(line for line in stderr.splitlines() if line.startswith('{'))), {
            'reference_uv': 0, 'result': 'FAILED', 'saved': False, 'reason': 'UNSTABLE',
            'ch0_raw_code': 0x800032, 'ch1_raw_code': 0x7fffc4, 'failed_channels': [1], 'gain': 'x0.1',
            'error': None,
        })

    def test_generic_busy_is_reported(self):
        code, stdout, stderr = self.run_cli(Instrument(Result.BUSY), '0', 'ext', '0')
        self.assertEqual((code, stdout), (1, ''))
        self.assertEqual(json.loads(next(line for line in stderr.splitlines() if line.startswith('{'))), {
            'reference_uv': 0, 'result': 'BUSY', 'saved': False, 'reason': None,
            'ch0_raw_code': None, 'ch1_raw_code': None, 'failed_channels': [], 'gain': None,
            'error': None,
        })

    def test_firmware_decides_point_windows(self):
        port = Instrument(Result.INVALID, struct.pack('<BiiB', 1, NO_CODE, NO_CODE, 0))
        code, stdout, stderr = self.run_cli(port, '1', 'ext', '1')
        self.assertEqual((code, stdout), (1, ''))
        self.assertEqual(port.requests[0][2:], struct.pack('<BI', 1, 1_000_000))
        self.assertEqual(json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))['reason'], 'INVALID_REFERENCE')

    def test_missing_board_limits_is_reported(self):
        port = Instrument(Result.FAILED, struct.pack('<BiiB', 8, NO_CODE, NO_CODE, 0))
        code, stdout, stderr = self.run_cli(port, '0', 'ext', '0')
        self.assertEqual((code, stdout), (1, ''))
        report = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
        self.assertFalse(report['saved'])
        self.assertEqual(report['reason'], 'LIMITS_UNAVAILABLE')
        self.assertIsNone(report['ch0_raw_code'])

    def test_timeout_reports_unknown_save_status(self):
        port = Instrument()
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            code, stdout, stderr = self.run_cli(port, '0', 'ext', '0')
        self.assertEqual((code, stdout), (1, ''))
        report = json.loads(next(line for line in stderr.splitlines() if line.startswith('{')))
        self.assertIsNone(report['saved'])
        self.assertIn('save status unknown', report['error'])
