import io
import json
import struct
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest.mock import patch

from dvm_sdk import Calibration, CalibrationCapabilityError, Config, DeviceError, SelfCalibration, Session
from dvm_sdk.cli import main
from dvm_sdk.control import Opcode, Result
from dvm_sdk.wire import FrameDecoder, encode_frame


class Instrument:
    def __init__(self, rates=((50_000, 49_960), (1_000_000, 999_200), (12_500_000, 12_487_500))):
        self.rates = rates
        self.decoder = FrameDecoder()
        self.out = bytearray()
        self.requests = []
        self.writes = []
        self.payloads = {}
        self.results = {}
        self.drop_all = False
        self.drop_first = False
        self.now = 0.0

    @property
    def in_waiting(self):
        return len(self.out)

    def write(self, chunk):
        self.writes.append(chunk)
        for body in self.decoder.feed(chunk):
            self.requests.append(body)
            if body[0] != 0x4c or len(body) != 3:
                raise AssertionError(f'unexpected request: {body!r}')
            if self.drop_all or (self.drop_first and len(self.requests) == 1):
                continue
            index = body[2]
            result = self.results.get(index, Result.OK if index < len(self.rates) else Result.INVALID)
            response = bytes((0x80 | result, body[1]))
            if result == Result.OK:
                response += self.payloads.get(index, struct.pack('<BII', len(self.rates), *self.rates[index]))
            self.out.extend(encode_frame(response))
        return len(chunk)

    def read(self, count):
        if not self.out:
            self.now += self.timeout
        chunk = bytes(self.out[:min(count, 4)])
        del self.out[:len(chunk)]
        return chunk

    def close(self):
        pass


class SelfRatesTests(unittest.TestCase):
    def session_with_state(self, port):
        session = Session(port)
        session.config = Config(1, 1, True, False, False, False, False,
                                0, 0, 140, 999_200, 1_000_800)
        session.calibrations[(0, 0)] = Calibration(0, 0, 0, 0, 0, 0, 0)
        session.self_calibrations[0] = SelfCalibration(0, 0, 0, False)
        return session

    def assert_state_preserved(self, session, query):
        config = session.config
        calibration_cache, self_cache = session.calibrations, session.self_calibrations
        before = dict(calibration_cache), dict(self_cache)
        try:
            return query()
        finally:
            self.assertIs(session.config, config)
            self.assertTrue(session.config.running)
            self.assertIs(session.calibrations, calibration_cache)
            self.assertIs(session.self_calibrations, self_cache)
            self.assertEqual((session.calibrations, session.self_calibrations), before)
            self.assertIsNone(session.supports_self_calibration)
            self.assertIsNone(session.supports_calibration_points)
            self.assertIsNone(session._pending)

    def test_wire_golden_and_discovery_leave_running_config_and_caches_unchanged(self):
        port = Instrument()
        session = self.session_with_state(port)
        session._id = 0x7e
        rates = self.assert_state_preserved(session, session.get_self_rates)
        self.assertIs(type(rates), tuple)
        self.assertTrue(all(type(rate) is tuple for rate in rates))
        self.assertEqual(rates, port.rates)
        self.assertEqual(Opcode.GET_SELF_RATES, 12)
        self.assertEqual(port.writes[0], bytes.fromhex('7e 4c 7d 5e 00 cd 0f 7e'))
        self.assertEqual(port.requests, [bytes((0x4c, 0x7e + index, index)) for index in range(3)])
        self.assertTrue(session.supports_self_rates)

    def test_count_comes_from_device_and_each_call_refetches(self):
        for count in (1, 2, 7, 11, 255):
            with self.subTest(count=count):
                port = Instrument(tuple((50_000 + i * 1000, 49_960 + i * 1000) for i in range(count)))
                session = Session(port)
                self.assertEqual(session.get_self_rates(), port.rates)
                self.assertEqual([r[2] for r in port.requests], list(range(count)))
                port.rates = ((0xffffffff, 0xfffffffe),)
                self.assertEqual(session.get_self_rates(), port.rates)
                self.assertEqual(port.requests[-1][2], 0)

    def test_inconsistent_count_or_duplicate_actual_returns_no_partial_list(self):
        for payload, message in ((struct.pack('<BII', 2, 1_000_000, 999_200), 'inconsistent'),
                                 (struct.pack('<BII', 4, 1_000_000, 999_200), 'inconsistent'),
                                 (struct.pack('<BII', 3, 1_000_000, 49_960), 'duplicate')):
            with self.subTest(payload=payload):
                port = Instrument()
                port.payloads[1] = payload
                session = self.session_with_state(port)
                with self.assertRaisesRegex(ValueError, message):
                    self.assert_state_preserved(session, session.get_self_rates)
                self.assertEqual([r[2] for r in port.requests], [0, 1])
                self.assertTrue(session.supports_self_rates)

    def test_bad_length_zero_count_and_zero_rates_are_invalid_packets(self):
        for payload in (b'', bytes(8), bytes(10), struct.pack('<BII', 0, 50_000, 49_960),
                        struct.pack('<BII', 1, 0, 49_960), struct.pack('<BII', 1, 50_000, 0)):
            with self.subTest(payload=payload):
                port = Instrument()
                port.payloads[0] = payload
                session = self.session_with_state(port)
                with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
                    with self.assertRaisesRegex(TimeoutError, 'GET_SELF_RATES') as error:
                        self.assert_state_preserved(session, session.get_self_rates)
                self.assertNotIn('save status unknown', str(error.exception))
                self.assertEqual(session.invalid_packets, 3)
                self.assertEqual(len(port.requests), 3)
                self.assertIsNone(session.supports_self_rates)

    def test_invalid_old_firmware_is_independent_capability_failure(self):
        port = Instrument()
        port.results[0] = Result.INVALID
        session = self.session_with_state(port)
        for _ in range(2):
            with self.assertRaisesRegex(CalibrationCapabilityError, 'does not support GET_SELF_RATES'):
                self.assert_state_preserved(session, session.get_self_rates)
        self.assertFalse(session.supports_self_rates)
        self.assertEqual(len(port.requests), 1)

    def test_other_rejections_and_later_invalid_are_not_unsupported(self):
        for index, result in ((0, Result.BUSY), (0, Result.FAILED), (1, Result.INVALID)):
            with self.subTest(index=index, result=result):
                port = Instrument()
                port.results[index] = result
                session = self.session_with_state(port)
                with self.assertRaises(DeviceError) as error:
                    self.assert_state_preserved(session, session.get_self_rates)
                self.assertEqual(error.exception.result, result)
                self.assertIs(session.supports_self_rates, True if index else None)
        port = Instrument()
        session = self.session_with_state(port)
        session.get_self_rates()
        port.results[0] = Result.INVALID
        with self.assertRaises(DeviceError):
            self.assert_state_preserved(session, session.get_self_rates)
        self.assertTrue(session.supports_self_rates)

    def test_timeout_or_retry_does_not_mutate_acquisition(self):
        port = Instrument()
        port.drop_all = True
        session = self.session_with_state(port)
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            with self.assertRaises(TimeoutError) as error:
                self.assert_state_preserved(session, session.get_self_rates)
        self.assertNotIn('save status unknown', str(error.exception))
        self.assertEqual(port.writes, [port.writes[0]] * 3)
        port = Instrument()
        port.drop_first = True
        session = self.session_with_state(port)
        with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
            self.assertEqual(self.assert_state_preserved(session, session.get_self_rates), port.rates)
        self.assertEqual(port.writes[0], port.writes[1])


class SelfRatesCliTests(unittest.TestCase):
    def invoke(self, port, channel='ch0'):
        stdout, stderr = io.StringIO(), io.StringIO()
        with (patch('dvm_sdk.cli.Session.open', return_value=Session(port)),
              redirect_stdout(stdout), redirect_stderr(stderr),
              patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now)):
            result = main(['--device', '/dev/fake', 'calibrate', channel, 'self', 'rates'])
        return result, stdout.getvalue(), stderr.getvalue()

    def test_cli_returns_device_request_and_actual_rates_not_a_calibration_report(self):
        for channel in ('ch0', '1'):
            with self.subTest(channel=channel):
                port = Instrument()
                result, stdout, stderr = self.invoke(port, channel)
                self.assertEqual((result, stderr), (0, ''))
                self.assertEqual(json.loads(stdout), {
                    'channel': 0 if channel == 'ch0' else 1,
                    'rates': [{'request_mhz': request, 'actual_mhz': actual} for request, actual in port.rates],
                })
                self.assertEqual([r[0] for r in port.requests], [0x4c] * len(port.rates))

    def test_cli_errors_never_print_a_partial_or_fallback_list(self):
        for fault in ('unsupported', 'inconsistent', 'duplicate', 'timeout'):
            with self.subTest(fault=fault):
                port = Instrument()
                if fault == 'unsupported':
                    port.results[0] = Result.INVALID
                elif fault == 'inconsistent':
                    port.payloads[1] = struct.pack('<BII', 2, 1_000_000, 999_200)
                elif fault == 'duplicate':
                    port.payloads[1] = struct.pack('<BII', 3, 1_000_000, 49_960)
                else:
                    port.drop_all = True
                result, stdout, stderr = self.invoke(port)
                self.assertEqual((result, stdout), (1, ''))
                self.assertIn('GET_SELF_RATES', stderr)
                self.assertNotIn('saved', stderr)


if __name__ == '__main__':
    unittest.main()
