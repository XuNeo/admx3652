import io
import unittest
from contextlib import redirect_stderr
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from dvm_sdk import CalibrationCapabilityError, CalibrationReason, CalibrationResult, DeviceError
from dvm_sdk.control import Opcode, Result

spec = spec_from_file_location('calibrate_external',
                               Path(__file__).resolve().parents[2] / 'tools' / 'calibrate_external.py')
tool = module_from_spec(spec)
spec.loader.exec_module(tool)


class SourcePort:
    def __init__(self):
        self.in_waiting = 1
        self.requests = []
        self.reply = b''
        self.reply_override = None

    def reset_input_buffer(self):
        self.reply = b''

    def write(self, data):
        self.requests.append(data)
        _, value = data.split()
        self.reply = (self.reply_override or b'ush>>\nset output voltage to:' + value
                      + b'\r\nReal output voltage is:' + (b'0.200003' if value == b'0.200000' else value)
                      + b'\r\nret \t0x00000000\r\nush>>')
        return len(data)

    def read(self, count):
        data, self.reply = self.reply[:count], self.reply[count:]
        return data


class CalibrationScriptTests(unittest.TestCase):
    def setUp(self):
        self.port = SourcePort()
        self.session = Mock()
        self.stderr = io.StringIO()
        context = redirect_stderr(self.stderr)
        context.__enter__()
        self.addCleanup(context.__exit__, None, None, None)

    def test_full_workflow_uses_source_readback_and_selected_channel_only(self):
        def table(channel, gain):
            self.assertEqual(channel, 1)
            uv = [c.args[1] for c in self.session.calibrate.call_args_list if c.kwargs['gain'] == gain]
            return SimpleNamespace(zero_ready=True, valid=True, reference_uv=uv[0],
                                   points=[SimpleNamespace(uv=p) for p in uv[1:]])

        self.session.get_calibration.side_effect = table
        with patch.object(tool.time, 'sleep') as settle:
            tool.calibrate(self.session, self.port, 1)
        self.session.require_channel_calibration_slots.assert_called_once_with(1)
        self.session.stop.assert_called_once_with()
        calls = self.session.calibrate.call_args_list
        self.assertEqual(len(calls), 12)
        self.assertTrue(all(c.args[0] == 1 for c in calls))
        self.assertEqual(calls[0].args, (1, 0))
        self.assertEqual(calls[0].kwargs, {'gain': 255})
        self.assertEqual([c.args[1] for c in calls[1:4]], [200_003, 2_000_000, 9_999_990])
        self.assertEqual([c.args[1] for c in calls[4:]], [i * 1_000_000 for i in range(1, 9)])
        self.assertTrue(all(c.kwargs['gain'] == 1 for c in calls[4:]))
        self.session.get_calibration_points.assert_not_called()
        self.assertEqual(self.port.requests[-1], b'setvolt 0.000000\n')
        self.assertEqual(settle.call_count, 12)
        self.session.clear_calibration.assert_not_called()
        output = self.stderr.getvalue()
        self.assertIn('x10: zero and 0.200003 V reference verified; 0 intermediate points', output)
        self.assertIn('x1: zero and 2.000000 V reference verified; 0 intermediate points', output)
        self.assertIn('x0.1: zero and 9.999990 V reference verified; 8 intermediate points', output)

    def test_old_firmware_prevents_any_mutation(self):
        self.session.require_channel_calibration_slots.side_effect = CalibrationCapabilityError('update firmware')
        with self.assertRaisesRegex(CalibrationCapabilityError, 'update firmware'):
            tool.calibrate(self.session, self.port, 0)
        self.session.stop.assert_not_called()
        self.session.calibrate.assert_not_called()
        self.assertEqual(self.port.requests, [])

    def test_save_unknown_does_not_change_reference_or_submit_another_point(self):
        self.session.calibrate.side_effect = [None, TimeoutError('CALIBRATE')]
        with patch.object(tool.time, 'sleep'), self.assertRaises(tool.SaveUnknown):
            tool.calibrate(self.session, self.port, 0)
        self.assertEqual(self.port.requests, [b'setvolt 0.000000\n', b'setvolt 0.200000\n'])
        self.assertEqual(self.session.calibrate.call_count, 2)

    def test_definite_rejection_returns_source_to_zero(self):
        self.session.calibrate.side_effect = [None, DeviceError(Opcode.CALIBRATE, Result.FAILED,
            CalibrationResult(CalibrationReason.UNSTABLE, 112233, None))]
        with patch.object(tool.time, 'sleep'), self.assertRaisesRegex(RuntimeError, 'UNSTABLE'):
            tool.calibrate(self.session, self.port, 0)
        self.assertEqual(self.port.requests[-1], b'setvolt 0.000000\n')
        self.assertEqual(self.session.calibrate.call_count, 2)

    def test_successful_ack_with_wrong_readback_is_not_success(self):
        self.session.get_calibration.return_value = SimpleNamespace(zero_ready=True, valid=True,
                                                                    reference_uv=200_004, points=[])
        with patch.object(tool.time, 'sleep'), self.assertRaisesRegex(RuntimeError, 'readback'):
            tool.calibrate(self.session, self.port, 0)
        self.assertEqual(self.session.calibrate.call_count, 4)
        self.assertEqual(self.port.requests[-1], b'setvolt 0.000000\n')

    def test_source_reply_must_match_value_limits_and_complete(self):
        for value in (b'10.000001', b'-0.000001', b'0.2000031', b'0.300000', b'NaN'):
            self.port.reply_override = b'Real output voltage is:' + value + b'\r\nush>>'
            with self.subTest(value=value), self.assertRaises(ValueError):
                tool.set_reference(self.port, 200_000)
        self.port.reply_override = b'ush>>Real output voltage is:0.200003\n'
        with patch.object(tool.time, 'monotonic', side_effect=range(100)), self.assertRaises(TimeoutError):
            tool.set_reference(self.port, 200_000)

    def test_cli_refuses_the_same_serial_port(self):
        with patch.object(tool.Session, 'open') as dvm, self.assertRaises(SystemExit) as exc:
            tool.main(['ch0', '/dev/ttyUSB0', '/dev/./ttyUSB0'])
        self.assertEqual(exc.exception.code, 2)
        dvm.assert_not_called()

    def test_self_cli_runs_device_rates_on_selected_channel(self):
        rates = ((60_000, 59_920), (1_000_000, 1_000_000))
        self.session.get_calibration.return_value = SimpleNamespace(valid=True)
        self.session.get_self_rates.return_value = rates
        self.session.get_self_calibration.return_value = SimpleNamespace(valid=True, points=(None,) * 10)

        def save(channel, request, on_wait):
            self.assertEqual(channel, 1)
            on_wait(15, 1)
            return SimpleNamespace(rate_mhz=dict(rates)[request])

        self.session.selfcal.side_effect = save
        with patch.object(tool.Session, 'open') as open_port, patch.object(tool, 'set_reference') as source:
            open_port.return_value.__enter__.return_value = self.session
            self.assertEqual(tool.main(['ch1', 'self', '/dev/ttyUSB2']), 0)
            open_port.assert_called_once_with('/dev/ttyUSB2')
            source.assert_not_called()

        self.session.get_calibration.assert_called_once_with(1, 0)
        self.session.stop.assert_called_once_with()
        self.session.calibrate.assert_not_called()
        self.assertEqual([c.args for c in self.session.selfcal.call_args_list], [(1, 60_000), (1, 1_000_000)])
        self.assertEqual([c.args for c in self.session.get_self_calibration.call_args_list],
                         [(1, 59_920), (1, 1_000_000)])
        self.assertIn('[1/2] CH1 self 59.92 SPS: waiting', self.stderr.getvalue())
        self.assertIn('[2/2] CH1 self 1000 SPS: saved and verified', self.stderr.getvalue())

    def test_self_requires_valid_x1_base_before_stopping_or_running(self):
        self.session.get_calibration.return_value = SimpleNamespace(valid=False)
        with self.assertRaisesRegex(RuntimeError, 'complete x1 external'):
            tool.calibrate_self(self.session, 0)
        self.session.stop.assert_not_called()
        self.session.selfcal.assert_not_called()

    def test_self_stops_at_failed_readback(self):
        self.session.get_calibration.return_value = SimpleNamespace(valid=True)
        self.session.get_self_rates.return_value = ((60_000, 59_920), (1_000_000, 1_000_000))
        self.session.selfcal.return_value = SimpleNamespace(rate_mhz=59_920)
        self.session.get_self_calibration.return_value = SimpleNamespace(valid=False, points=())
        with self.assertRaisesRegex(RuntimeError, r'59\.92 SPS: save acknowledged, readback failed'):
            tool.calibrate_self(self.session, 0)
        self.session.selfcal.assert_called_once()
