import io
import json
import struct
import unittest
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import replace
from unittest.mock import patch

from dvm_sdk import (Calibration, CalibrationCapabilityError, CalibrationPoint,
                     DeviceError, Session)
from dvm_sdk.cli import main
from dvm_sdk.control import (CalibrationAction, Config, Opcode, Result, calibrate_arguments,
                             get_cal_point_arguments, manage_cal_arguments)
from dvm_sdk.measurement import MeasurementDecoder, code_to_voltage
from dvm_sdk.wire import DataFrame, encode_frame
from test_get_calibration import Instrument, active


def point_payload(code, uv, channel=0, gain=0):
    return code.to_bytes(3, 'little') + struct.pack('<IB', uv, channel | (gain << 1))


def curve(channel=0, gain=0):
    base = active(channel, gain)
    span = base.reference_code - base.zero_code
    # Slots are deliberately not in code order. Retain 1 uV on the first point.
    points = (CalibrationPoint(3, base.zero_code + span * 3 // 4,
                               base.reference_uv * 7 // 10, channel, gain),
              CalibrationPoint(6, base.zero_code + span // 4,
                               base.reference_uv // 5 + 1, channel, gain))
    return replace(base, points=points)


def config(channel=0, gain=0, auto_zero=False):
    return Config(generation=1, channels=1 << channel, running=False,
                  ch0_auto_gain=False, ch1_auto_gain=False, auto_zero=auto_zero,
                  pre_charge=False, ch0_gain=gain, ch1_gain=gain, dac_code=140,
                  rate_mhz=100_000, period_ns=10_000_000)


class PointProtocolTests(unittest.TestCase):
    def test_opcodes_and_exact_argument_layout(self):
        self.assertEqual(int(Opcode.GET_CAL_POINT), 7)
        self.assertEqual(int(Opcode.MANAGE_CAL), 8)
        self.assertEqual(get_cal_point_arguments(1, 2, 7), b'\x01\x02\x07')
        self.assertEqual(manage_cal_arguments(1, 2, CalibrationAction.DELETE, 7),
                         b'\x01\x02\x01\x07')
        self.assertEqual(manage_cal_arguments(1, 255, CalibrationAction.CLEAR, 0),
                         b'\x01\xff\x02\x00')
        self.assertEqual(manage_cal_arguments(0, 0, 2, 1), b'\x00\x00\x02\x01')
        for gain in (0, 1, 2):
            self.assertEqual(calibrate_arguments(1, 1_234_567, gain),
                             struct.pack('<BIB', 1, 1_234_567, gain))
        self.assertEqual(calibrate_arguments(1, 1_234_567), struct.pack('<BI', 1, 1_234_567))
        self.assertEqual(calibrate_arguments(1, 1_234_567, 255),
                         calibrate_arguments(1, 1_234_567))

    def test_eight_byte_point_response_and_all_contexts(self):
        for channel in (0, 1):
            for gain in range(3):
                body = point_payload(0xabcdef, 123_457, channel, gain)
                self.assertEqual(len(body), 8)
                self.assertEqual(CalibrationPoint.decode(body, channel, gain, 7),
                                 CalibrationPoint(7, 0xabcdef, 123_457, channel, gain))
        self.assertEqual(point_payload(0x123456, 0x010203, 1, 2).hex(), '5634120302010005')

    def test_uv_zero_is_ignored_and_other_context_or_rails_rejected(self):
        for body in (bytes(8), point_payload(0xffffff, 0, 1, 2)):
            self.assertIsNone(CalibrationPoint.decode(body, 0, 0, 0))
        for body in (bytes(7), bytes(9), point_payload(10, 1, 1, 0),
                     point_payload(0, 1), point_payload(0xffffff, 1),
                     point_payload(10, 10_000_001), point_payload(10, 1)[:-1] + b'\x80'):
            with self.subTest(body=body), self.assertRaises(ValueError):
                CalibrationPoint.decode(body, 0, 0, 0)

    def test_invalid_requests_never_reach_port(self):
        port = Instrument()
        session = Session(port)
        for slot in (-1, 8, 255, 0.0, True, None):
            with self.subTest(slot=slot):
                with self.assertRaises(ValueError):
                    session.get_calibration_point(0, 0, slot)
                with self.assertRaises(ValueError):
                    session.delete_calibration_point(0, 0, slot)
        for gain in (-1, 3, True, 255.0, 'x1', None):
            with self.subTest(gain=gain):
                with self.assertRaises(ValueError):
                    session.calibrate(0, 1, gain)
                with self.assertRaises(ValueError):
                    session.clear_calibration(0, gain)
        for args in ((0, 255, 1, 0), (0, 0, 0, 0), (0, 0, 3, 0),
                     (0, 0, True, 0), (0, 0, 2, 2), (0, 0, 2, True)):
            with self.subTest(args=args), self.assertRaises(ValueError):
                manage_cal_arguments(*args)
        with self.assertRaises(ValueError):
            session.clear_calibration(0, inl_only=1)
        self.assertEqual(port.requests, [])


class CurveConversionTests(unittest.TestCase):
    def test_points_sort_by_code_keep_slot_and_exact_uv(self):
        cal = curve()
        self.assertEqual([point.slot for point in cal.points], [6, 3])
        self.assertEqual(cal.points[0].uv, cal.reference_uv // 5 + 1)
        self.assertIsInstance(cal.points[0].uv, int)

    def test_piecewise_endpoints_interpolation_and_base_only_extrapolation(self):
        for channel in (0, 1):
            for gain in range(3):
                cal = curve(channel, gain)
                cfg = config(channel, gain, auto_zero=True)
                mapping = {(channel, gain): cal}
                anchors = [(cal.zero_code, 0), *((p.code, p.uv) for p in cal.points),
                           (cal.reference_code, cal.reference_uv)]
                for code, uv in anchors:
                    with self.subTest(channel=channel, gain=gain, code=code):
                        self.assertEqual(code_to_voltage(code, channel, cfg, mapping), uv / 1e6)
                for (low_code, low_uv), (high_code, high_uv) in zip(anchors, anchors[1:]):
                    midpoint = (low_code + high_code) // 2
                    expected = (low_uv + (midpoint - low_code) * (high_uv - low_uv)
                                / (high_code - low_code)) / 1e6
                    self.assertEqual(code_to_voltage(midpoint, channel, cfg, mapping), expected)
                for code in (cal.zero_code - 100, cal.reference_code + 100, 0, 0xffffff):
                    self.assertEqual(code_to_voltage(code, channel, cfg, mapping),
                                     code_to_voltage(code, channel, cfg,
                                                     {(channel, gain): replace(cal, points=())}))

    def test_decoder_preserves_true_raw_without_curve_conversion(self):
        cal = curve()
        rows = ((0, cal.zero_code), (0, cal.points[0].code),
                (0, cal.points[1].code), (0, cal.reference_code))
        decoder = MeasurementDecoder()
        decoded = decoder.decode(DataFrame(1, 0, False, rows), replace(config(), raw=True), 10)
        self.assertEqual(tuple(r.adc_code for r in decoded), tuple(code for _, code in rows))
        self.assertTrue(all(r.voltage_v is None for r in decoded))

    def test_interior_validation_and_no_unusable_curve(self):
        cal = curve()
        first, second = cal.points
        invalid = ((replace(first, code=cal.zero_code),),
                   (replace(first, code=cal.reference_code),),
                   (replace(first, uv=cal.reference_uv),),
                   (replace(first, channel=1),), (replace(first, gain=1),),
                   (first, replace(second, code=first.code)),
                   (first, replace(second, uv=first.uv)),
                   (first, replace(second, slot=first.slot)))
        for points in invalid:
            with self.subTest(points=points), self.assertRaises(ValueError):
                replace(cal, points=points)
        with self.assertRaises(ValueError):
            Calibration(0, 0, 1, cal.zero_code, 0, 0, 0, (first,))


class PointSessionTests(unittest.TestCase):
    def device_with_curve(self):
        port = Instrument(1)
        cal = curve()
        port.calibrations[0, 0] = replace(cal, points=())
        for point in cal.points:
            port.points[0, 0, point.slot] = point_payload(point.code, point.uv)
        return port, cal

    def test_getpoint_does_not_change_cached_config_or_running_state(self):
        for running in (False, True):
            with self.subTest(running=running):
                port, cal = self.device_with_curve()
                port.running = running
                session = Session(port)
                before = session.get_config()
                for slot in (0, 6, 3, 7):
                    session.get_calibration_point(0, 0, slot)
                    self.assertIs(session.config, before)
                    self.assertEqual(session.config.running, running)
                    self.assertEqual(port.running, running)
                self.assertEqual(session.get_calibration(0, 0), cal)
                self.assertIs(session.config, before)
                self.assertTrue(session.supports_calibration_points)

    def test_updated_device_voltage_does_not_require_sdk_curve_refresh(self):
        port, cal = self.device_with_curve()
        session = Session(port)
        session.get_calibration(0, 0)
        session.start()
        session.stop()
        point = replace(cal.points[0], code=cal.points[0].code + 1, uv=cal.points[0].uv + 2)
        port.points[0, 0, point.slot] = point_payload(point.code, point.uv)
        value = round(point.uv / 1e6 * 2**26)
        port.on_start = encode_frame(struct.pack('<BBHBi', 1, port.generation, 0, 0, value))
        samples = []
        session.on_measurements = samples.extend
        session.start()
        self.assertEqual(session.calibrations[0, 0], cal)
        self.assertEqual(samples[0].voltage_v, value / 2**26)
        self.assertIsNone(samples[0].adc_code)

    def test_session_exit_invalidates_diagnostic_curve_cache(self):
        port, cal = self.device_with_curve()
        session = Session(port)
        cache = session.calibrations
        with session:
            session.get_calibration(0, 0)
            self.assertEqual(cache[0, 0], cal)
        self.assertEqual(cache, {})

    def test_legacy_points_query_reports_capability_without_blocking_voltage_capture(self):
        port = Instrument(1)
        port.point_errors[0, 0, 0] = Result.INVALID
        session = Session(port)
        with self.assertRaisesRegex(CalibrationCapabilityError, 'does not support GET_CAL_POINT'):
            session.get_calibration(0, 0)
        self.assertIs(session.supports_calibration_points, False)
        self.assertEqual(session.calibrations, {})
        self.assertNotIn((Opcode.START, b''), port.requests)
        before = list(port.requests)
        with self.assertRaises(CalibrationCapabilityError):
            session.get_calibration_points(0, 0)
        self.assertEqual(port.requests, before)
        session.start()
        self.assertTrue(session.config.running)
        # The legacy 5-byte calibration command still works.
        session.calibrate(0, 0)
        self.assertEqual(port.requests[-1], (Opcode.CALIBRATE, bytes(5)))

    def test_bad_tail_point_rejects_partial_diagnostic_cache(self):
        for response in (Result.FAILED, bytes(7), point_payload(1, 1, 1, 0)):
            with self.subTest(response=response):
                port, _ = self.device_with_curve()
                port.point_errors[0, 1, 7] = response
                session = Session(port)
                with patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now):
                    with self.assertRaises((DeviceError, TimeoutError)):
                        session.get_calibration(0, 1)
                self.assertEqual(session.calibrations, {})
                self.assertNotIn((Opcode.START, b''), port.requests)
                self.assertIs(session.supports_calibration_points, True)

    def test_bulk_calibration_slot_check_only_reads_selected_channel(self):
        for result in (Result.INVALID, Result.OK, Result.FAILED):
            with self.subTest(result=result):
                port = Instrument()
                if result != Result.OK:
                    port.point_errors[1, 0, 8] = result
                session = Session(port)
                if result == Result.INVALID:
                    session.require_channel_calibration_slots(1)
                else:
                    error = CalibrationCapabilityError if result == Result.OK else DeviceError
                    with self.assertRaises(error):
                        session.require_channel_calibration_slots(1)
                self.assertEqual(port.requests, [(Opcode.GET_CAL_POINT, b'\x01\x00\x00'),
                                                 (Opcode.GET_CAL_POINT, b'\x01\x00\x08')])

    def test_explicit_gain_calibration_and_management_invalidate_cache(self):
        port, cal = self.device_with_curve()
        session = Session(port)
        cache = session.calibrations
        session.get_calibration(0, 0)
        session.calibrate(0, 1_234_567, 0)
        self.assertEqual(port.requests[-1], (Opcode.CALIBRATE, struct.pack('<BIB', 0, 1_234_567, 0)))
        self.assertEqual(cache, {})
        session.get_calibration(0, 0)
        session.delete_calibration_point(0, 0, 6)
        self.assertEqual(port.requests[-1], (Opcode.MANAGE_CAL, b'\x00\x00\x01\x06'))
        self.assertEqual(cache, {})
        self.assertEqual([p.slot for p in session.get_calibration(0, 0).points], [3])
        session.clear_calibration(0, 0, inl_only=True)
        self.assertEqual(port.requests[-1], (Opcode.MANAGE_CAL, b'\x00\x00\x02\x01'))
        self.assertEqual(cache, {})
        self.assertEqual(session.get_calibration(0, 0), replace(cal, points=()))
        session.clear_calibration(0)
        self.assertEqual(port.requests[-1], (Opcode.MANAGE_CAL, b'\x00\xff\x02\x00'))
        self.assertEqual(cache, {})
        self.assertFalse(session.get_calibration(0, 0).valid)

    def test_clear_single_gain_retains_other_active_gain_snapshot(self):
        port = Instrument(1)
        for gain in range(3):
            port.calibrations[0, gain] = active(0, gain)
        session = Session(port)
        session.start()
        before = session.config
        session.clear_calibration(0, 0)
        self.assertEqual(session.config, replace(before, running=False))
        self.assertFalse(port.running)
        self.assertEqual(session.calibrations, {})
        self.assertFalse(session.get_calibration(0, 0).zero_ready)
        for gain in (1, 2):
            cal = session.get_calibration(0, gain)
            self.assertTrue(cal.valid)
            self.assertTrue(cal.zero_ready)

    def test_successful_management_stops_capture_and_clears_curve_cache(self):
        for action in ('delete', 'clear'):
            with self.subTest(action=action):
                port, _ = self.device_with_curve()
                session = Session(port)
                session.start()
                self.assertTrue(session.config.running)
                self.assertTrue(session.get_calibration(0, 0).points)
                cache = session.calibrations
                if action == 'delete':
                    session.delete_calibration_point(0, 0, 6)
                else:
                    session.clear_calibration(0, 0, inl_only=True)
                self.assertFalse(session.config.running)
                self.assertFalse(port.running)
                self.assertEqual(cache, {})
                session.start()
                self.assertTrue(session.config.running)
                self.assertEqual(session.config.generation, port.generation)
                self.assertEqual(len(session.get_calibration(0, 0).points), 1 if action == 'delete' else 0)

    def test_management_failure_retains_cache_and_timeout_invalidates_unknown_state(self):
        port, _ = self.device_with_curve()
        session = Session(port)
        session.get_calibration(0, 0)
        before = dict(session.calibrations)
        port.manage_result = Result.BUSY
        with self.assertRaisesRegex(DeviceError, 'MANAGE_CAL: BUSY'):
            session.clear_calibration(0)
        self.assertEqual(session.calibrations, before)
        write = port.write

        def lose_reply(chunk):
            size = write(chunk)
            port.out.clear()
            return size

        port.manage_result = Result.OK
        with (patch.object(port, 'write', side_effect=lose_reply),
              patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now),
              self.assertRaisesRegex(TimeoutError, 'save status unknown')):
            session.clear_calibration(0)
        self.assertEqual(session.calibrations, {})


class PointCliTests(unittest.TestCase):
    def run_cli(self, port, *args):
        stdout, stderr = io.StringIO(), io.StringIO()
        with (patch('dvm_sdk.cli.Session.open', return_value=Session(port)),
              redirect_stdout(stdout), redirect_stderr(stderr)):
            result = main(['--device', 'fake', *args])
        return result, stdout.getvalue(), stderr.getvalue()

    def test_list_shows_base_and_sorted_stable_ids_without_internal_cache_fields(self):
        port, cal = PointSessionTests().device_with_curve()
        result, stdout, stderr = self.run_cli(port, 'calibrate', 'ch0', 'ext', 'list', '--gain', 'x1')
        self.assertEqual((result, stderr), (0, ''))
        report = json.loads(stdout)
        self.assertEqual(report['channel'], 'ch0')
        self.assertEqual(len(report['calibrations']), 1)
        self.assertEqual([p['slot'] for p in report['calibrations'][0]['points']], [6, 3])
        self.assertEqual(report['calibrations'][0]['reference_uv'], cal.reference_uv)
        self.assertFalse(any(k.startswith('_') for k in report['calibrations'][0]))
        result, stdout, _ = self.run_cli(Instrument(1), 'calibrate', 'ch0', 'ext', 'list')
        self.assertEqual(result, 0)
        self.assertEqual([c['gain'] for c in json.loads(stdout)['calibrations']], [0, 1, 2])

    def test_calibrate_gain_and_exact_interior_voltage(self):
        for name, gain in (('x1', 0), ('x0.1', 1), ('x10', 2)):
            port = Instrument(1)
            result, _, stderr = self.run_cli(port, 'calibrate', 'ch1', 'ext', '.123457', '--gain', name)
            self.assertEqual(result, 0)
            self.assertIn(f'ch1 ext 0.123457 V ({name}): waiting', stderr)
            self.assertEqual(port.requests[-1], (Opcode.CALIBRATE, struct.pack('<BIB', 1, 123_457, gain)))

    def test_delete_clear_and_inl_only_wire_commands(self):
        cases = ((('delete', '7', '--gain', 'x10'), b'\x01\x02\x01\x07'),
                 (('clear',), b'\x01\xff\x02\x00'),
                 (('clear', '--gain', 'x0.1'), b'\x01\x01\x02\x00'),
                 (('clear', '--inl-only'), b'\x01\xff\x02\x01'),
                 (('clear', '--gain', 'x1', '--inl-only'), b'\x01\x00\x02\x01'))
        for args, wire in cases:
            with self.subTest(args=args):
                port = Instrument()
                result, _, stderr = self.run_cli(port, 'calibrate', 'ch1', 'ext', *args)
                self.assertEqual((result, stderr), (0, ''))
                self.assertEqual(port.requests, [(Opcode.MANAGE_CAL, wire)])

    def test_extra_voltage_precision_and_invalid_management_rejected_before_open(self):
        cases = (('calibrate', 'ch0', 'ext', '.1234567'),
                 ('calibrate', 'ch0', 'ext', '0.0000001', '--gain', 'x10'),
                 ('calibrate', 'ch0', 'ext', 'delete', '0'),
                 ('calibrate', 'ch0', 'ext', 'delete', '8', '--gain', 'x1'),
                 ('calibrate', 'ch0', 'ext', 'clear', '--gain', 'auto'))
        for args in cases:
            with (self.subTest(args=args), patch('dvm_sdk.cli.Session.open') as opened,
                  redirect_stderr(io.StringIO()), self.assertRaises(SystemExit)):
                main(['--device', 'fake', *args])
            opened.assert_not_called()

    def test_unsupported_list_and_failed_management_are_not_success(self):
        port = Instrument(1)
        port.point_errors[0, 0, 0] = Result.INVALID
        result, stdout, stderr = self.run_cli(port, 'calibrate', 'ch0', 'ext', 'list')
        self.assertEqual((result, stdout), (1, ''))
        self.assertIn('does not support GET_CAL_POINT', stderr)
        port = Instrument(1)
        port.manage_result = Result.INVALID
        result, stdout, stderr = self.run_cli(port, 'calibrate', 'ch0', 'ext', 'clear')
        self.assertEqual((result, stdout), (1, ''))
        self.assertIn('MANAGE_CAL: INVALID', stderr)


if __name__ == '__main__':
    unittest.main()
