import csv
import io
import json
import struct
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

from dvm_sdk.cli import main
from dvm_sdk.control import Config, Opcode, Parameter
from dvm_sdk.session import Session
from dvm_sdk.wire import FrameDecoder, encode_frame


class Instrument:
    def __init__(self):
        self.decoder = FrameDecoder()
        self.out = bytearray()
        self.running = False
        self.paused = False
        self.pause_supported = True
        self.resume_gap = False
        self.now = 0.0
        self.seq = 0
        self.requests = []
        self.arguments = []
        self.settings = {}
        self.rows = 0
        self.rate_override = None
        self.calibrations = {}
        self.points = {}
        self.voltage_code = -(1 << 26)
        self.raw_code = 8388608
        self.legacy = False
        self.rate_response = struct.pack('<BII', 1, 50_000, 49_960)
        self.rate_result = 0

    @property
    def in_waiting(self):
        return len(self.out)

    def snapshot(self):
        p = self.settings
        rate = self.rate_override or p.get(Parameter.RATE_MHZ, 5000)
        flags = int(self.running) << 2
        for key, bit in ((Parameter.CH0_AUTO_GAIN, 3), (Parameter.CH1_AUTO_GAIN, 4),
                         (Parameter.AUTO_ZERO, 5), (Parameter.PRE_CHARGE, 6), (Parameter.RAW, 7)):
            flags |= p.get(key, 0) << bit
        modes = p.get(Parameter.CH0_GAIN, 0) | p.get(Parameter.CH1_GAIN, 0) << 2
        channels = p.get(Parameter.CHANNELS, 1)
        raw = struct.pack('<BBBBHII', 1, flags, modes, p.get(Parameter.DAC_CODE, 140),
                          channels, rate, 1)
        count = len(Config.decode(raw).scan_channels)
        return struct.pack('<BBBBHII', 1, flags, modes, p.get(Parameter.DAC_CODE, 140),
                           channels, rate, round(count * 1e12 / rate))

    def write(self, chunk):
        for body in self.decoder.feed(chunk):
            op = body[0] & 63
            self.requests.append(op)
            self.arguments.append(body[2:])
            response = bytes((0x80, body[1]))
            if op == Opcode.SET_CONFIG:
                p = body[2:]
                if self.legacy:
                    self.out.extend(encode_frame(bytes((0x81, body[1]))))
                    continue
                # Firmware rebuilds SET_CONFIG from defaults, never patches
                # the previous configuration with a partial parameter list.
                self.settings = {}
                while p:
                    key = Parameter(p[0])
                    width = 4 if key == Parameter.RATE_MHZ else 2 if key == Parameter.CHANNELS else 1
                    self.settings[key] = int.from_bytes(p[1:1 + width], 'little')
                    p = p[1 + width:]
            if op in (Opcode.GET_CONFIG, Opcode.SET_CONFIG):
                response += self.snapshot()
            elif op == Opcode.GET_SELF_RATES:
                if self.rate_response is None:
                    continue
                response = bytes((0x80 | self.rate_result, body[1]))
                if self.rate_result == 0:
                    response += self.rate_response
            elif op == Opcode.GET_CALIBRATION:
                response += self.calibrations.get(tuple(body[2:]), bytes(14))
            elif op == Opcode.GET_CAL_POINT:
                response += self.points.get(tuple(body[2:]), bytes(8))
            elif op == Opcode.PAUSE_DATA:
                if self.pause_supported:
                    self.paused = True
                else:
                    response = bytes((0x81, body[1]))
            elif op in (Opcode.START, Opcode.STOP):
                self.resume_gap = op == Opcode.START and self.running and self.paused
                self.running = op == Opcode.START
                self.paused = False
            self.out.extend(encode_frame(response))
        return len(chunk)

    def read(self, count):
        if not self.out:
            self.now += self.timeout
            if self.running and not self.paused:
                channels = Config.decode(self.snapshot()).scan_channels
                raw = bool(self.settings.get(Parameter.RAW, 0))
                body = struct.pack('<BBH', (0 if raw else 1) | (2 if self.resume_gap else 0), 1, self.seq)
                self.resume_gap = False
                body += b''.join(struct.pack('<BI' if raw else '<Bi', ch,
                                            self.raw_code if raw else self.voltage_code) for ch in channels)
                self.seq = (self.seq + len(channels)) & 65535
                self.rows += len(channels)
                self.out.extend(encode_frame(body))
        chunk = bytes(self.out[:count])
        del self.out[:count]
        return chunk

    def close(self):
        pass


class CaptureTests(unittest.TestCase):
    def run_cli(self, instrument, *args):
        stdout, stderr = io.StringIO(), io.StringIO()
        with (patch('dvm_sdk.cli.Session.open', return_value=Session(instrument)),
              patch('dvm_sdk.cli.time.monotonic', side_effect=lambda: instrument.now),
              redirect_stdout(stdout), redirect_stderr(stderr)):
            code = main(['--device', 'test', *args])
        return code, stdout.getvalue(), stderr.getvalue()

    def test_capture_csv_file(self):
        device = Instrument()
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'samples.csv'
            code, stdout, _ = self.run_cli(device, 'capture', '--seconds', '.1', '--output', str(output))
            self.assertEqual((code, stdout), (0, ''))
            with output.open(newline='') as source:
                records = list(csv.DictReader(source))
        self.assertEqual(len(records), device.rows)
        self.assertEqual(records[0]['channel'], 'ch0')
        self.assertEqual(records[0]['adc_code'], '')
        self.assertEqual(records[0]['time_ns'], '0')
        self.assertEqual(float(records[0]['voltage_v']), -1.0)
        self.assertTrue(device.running and device.paused)
        self.assertNotIn(Opcode.STOP, device.requests)

    def test_repeated_capture_marks_initial_resume_without_failing_capture(self):
        device = Instrument()
        for expected in (0, 1):
            code, stdout, stderr = self.run_cli(device, 'capture', '--seconds', '.1')
            self.assertEqual(code, 0, stderr)
            rows = list(csv.DictReader(io.StringIO(stdout)))
            self.assertEqual(rows[0]['gap_before'], str(expected))
            summary = json.loads(stderr.splitlines()[-1])
            self.assertEqual(summary['initial_pause_gap'], expected)
            self.assertEqual(summary['gaps'], expected)
            self.assertTrue(device.running and device.paused)
        self.assertNotIn(Opcode.STOP, device.requests)

    def test_pause_rejection_reports_device_error(self):
        device = Instrument()
        device.pause_supported = False
        code, _, stderr = self.run_cli(device, 'capture', '--seconds', '.1')
        self.assertEqual(code, 1)
        self.assertIn('PAUSE_DATA: INVALID', stderr)
        self.assertEqual(device.requests, [Opcode.PAUSE_DATA])

    def test_later_gap_is_not_excused_by_session_resume(self):
        device = Instrument()
        device.running = True

        def read_with_gap(count):
            if not device.out and device.rows == 1:
                device.resume_gap = True
            return Instrument.read(device, count)

        device.read = read_with_gap
        code, _, stderr = self.run_cli(device, 'capture', '--seconds', '.2', '--no-auto-zero')
        summary = json.loads(stderr.splitlines()[-1])
        self.assertEqual(code, 2, stderr)
        self.assertEqual((summary['initial_pause_gap'], summary['gaps']), (1, 2))

    def test_voltage_capture_uses_device_values_and_no_calibration_queries(self):
        for value in (-(1 << 31), -(1 << 26), -1, 0, 1, (1 << 31) - 1):
            with self.subTest(value=value):
                device = Instrument()
                device.voltage_code = value
                code, stdout, stderr = self.run_cli(device, 'capture', '--seconds', '.1')
                reader = csv.DictReader(io.StringIO(stdout))
                rows = list(reader)
                self.assertEqual(code, 0, stderr)
                self.assertEqual(reader.fieldnames,
                                 ['segment', 'time_ns', 'host_received_ns', 'channel', 'adc_code',
                                  'voltage_v', 'gain', 'auto_zero', 'gap_before'])
                self.assertTrue(rows)
                self.assertTrue(all(float(row['voltage_v']) == value / 2**26 for row in rows))
                self.assertTrue(all(row['adc_code'] == '' for row in rows))
                self.assertNotIn(Opcode.GET_CALIBRATION, device.requests)
                self.assertNotIn(Opcode.GET_CAL_POINT, device.requests)

    def test_stdout_is_every_record_including_reference_and_dac(self):
        device = Instrument()
        code, stdout, _ = self.run_cli(device, 'capture', '--seconds', '.1',
                                      '--channels', 'ch0,ref0,dac0', '--no-auto-zero')
        records = list(csv.DictReader(io.StringIO(stdout)))
        self.assertEqual(code, 0)
        self.assertEqual(len(records), device.rows)
        self.assertEqual([r['channel'] for r in records[:3]], ['ch0', 'ref0', 'dac0'])

    def test_raw_capture_has_codes_and_empty_voltage_without_calibration_queries(self):
        for value in (0, 0x800000, 0xffffff):
            with self.subTest(value=value):
                device = Instrument()
                device.raw_code = value
                code, stdout, stderr = self.run_cli(device, 'capture', '--seconds', '.1', '--raw')
                self.assertEqual(code, 0, stderr)
                rows = list(csv.DictReader(io.StringIO(stdout)))
                self.assertTrue(rows)
                self.assertTrue(all(row['adc_code'] == str(value) for row in rows))
                self.assertTrue(all(row['voltage_v'] == '' for row in rows))
                self.assertEqual(device.settings[Parameter.RAW], 1)
                self.assertNotIn(Opcode.GET_CALIBRATION, device.requests)
                self.assertNotIn(Opcode.GET_CAL_POINT, device.requests)
                self.assertTrue(device.running and device.paused)

    def test_default_voltage_explicitly_overrides_previous_raw_mode(self):
        device = Instrument()
        self.assertEqual(self.run_cli(device, 'set', '--raw')[0], 0)
        self.assertEqual(device.settings[Parameter.RAW], 1)
        result, stdout, _ = self.run_cli(device, 'set')
        self.assertEqual(result, 0)
        self.assertFalse(json.loads(stdout)['raw'])
        self.assertEqual(device.settings[Parameter.RAW], 0)

    def test_legacy_firmware_rejection_prevents_measurement(self):
        for raw_args in ((), ('--raw',)):
            device = Instrument()
            device.legacy = True
            result, stdout, stderr = self.run_cli(device, 'capture', '--seconds', '.1', *raw_args)
            self.assertEqual(result, 1)
            self.assertIn('SET_CONFIG: INVALID', stderr)
            self.assertEqual(list(csv.DictReader(io.StringIO(stdout))), [])
            self.assertNotIn(Opcode.START, device.requests)

    def test_configuration_is_fully_determined_not_inherited(self):
        device = Instrument()
        device.settings = {key: 0 for key in Parameter}
        self.run_cli(device, 'set')
        self.assertEqual(device.settings, {
            Parameter.CHANNELS: 1, Parameter.RATE_MHZ: 5000,
            Parameter.CH0_GAIN: 1, Parameter.CH1_GAIN: 1,
            Parameter.CH0_AUTO_GAIN: 1, Parameter.CH1_AUTO_GAIN: 1,
            Parameter.AUTO_ZERO: 1, Parameter.PRE_CHARGE: 1, Parameter.DAC_CODE: 140, Parameter.RAW: 0})

    def test_start_preserves_nondefault_complete_config_without_any_set(self):
        for raw in (0, 1):
            device = Instrument()
            device.settings = {
                Parameter.CHANNELS: 2 | (1 << 7), Parameter.RATE_MHZ: 120_000,
                Parameter.CH0_GAIN: 2, Parameter.CH1_GAIN: 1,
                Parameter.CH0_AUTO_GAIN: 0, Parameter.CH1_AUTO_GAIN: 1,
                Parameter.AUTO_ZERO: 1, Parameter.PRE_CHARGE: 0,
                Parameter.DAC_CODE: 179, Parameter.RAW: raw,
            }
            before = dict(device.settings)
            session = Session(device)
            session.start()
            self.assertEqual(device.settings, before)
            self.assertEqual(device.requests, [Opcode.GET_CONFIG, Opcode.START])
            self.assertEqual(device.arguments, [b'', b''])
            self.assertEqual(session.config.channels, before[Parameter.CHANNELS])
            self.assertEqual(session.config.rate_mhz, before[Parameter.RATE_MHZ])
            self.assertEqual((session.config.ch0_gain, session.config.ch1_gain), (2, 1))
            self.assertTrue(session.config.auto_zero)
            self.assertFalse(session.config.pre_charge)
            self.assertEqual(session.config.raw, bool(raw))
            session.stop()
            device.requests.clear()
            session.start()
            self.assertEqual(device.settings, before)
            self.assertEqual(device.requests, [Opcode.GET_CONFIG, Opcode.START])

    def test_start_does_not_query_calibration_rates(self):
        device = Instrument()
        device.rate_result = 1
        Session(device).start()
        self.assertEqual(device.requests, [Opcode.GET_CONFIG, Opcode.START])

    def test_manual_gain_and_auto_are_mutually_exclusive(self):
        for gain, automatic, value in (('x10', 0, 2), ('x1', 0, 0), ('auto', 1, 1)):
            device = Instrument()
            self.assertEqual(self.run_cli(device, 'set', '--ch0-gain', gain)[0], 0)
            self.assertEqual(device.settings[Parameter.CH0_AUTO_GAIN], automatic)
            self.assertEqual(device.settings[Parameter.CH0_GAIN], value)

    def test_rate_report_is_from_device_not_cli_table(self):
        device = Instrument()
        device.rate_override = 49960
        code, _, stderr = self.run_cli(device, 'capture', '--seconds', '.1', '--rate', '50')
        self.assertEqual(code, 0)
        self.assertEqual(device.settings[Parameter.RATE_MHZ], 50000)
        self.assertIn('ADC=49.96 SPS', stderr)
        device = Instrument()
        self.assertEqual(self.run_cli(device, 'set', '--rate', '100000')[0], 0)
        self.assertEqual(device.settings[Parameter.RATE_MHZ], 100000000)

    def test_close_az_also_closes_pc(self):
        device = Instrument()
        self.run_cli(device, 'set', '--no-auto-zero')
        self.assertEqual(device.settings[Parameter.AUTO_ZERO], 0)
        self.assertEqual(device.settings[Parameter.PRE_CHARGE], 0)

    def test_existing_file_is_preserved(self):
        device = Instrument()
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'samples.csv'
            output.write_text('keep')
            code, _, _ = self.run_cli(device, 'capture', '--seconds', '.1', '--output', str(output))
            self.assertEqual(code, 1)
            self.assertEqual(output.read_text(), 'keep')
        self.assertEqual(device.requests, [])

    def test_write_error_pauses_data(self):
        device = Instrument()
        class Writer:
            def writerow(self, row): pass
            def writerows(self, rows): raise OSError('disk full')
        with patch('dvm_sdk.cli.csv.writer', return_value=Writer()):
            code, _, stderr = self.run_cli(device, 'capture', '--seconds', '.1')
        self.assertEqual(code, 1)
        self.assertIn('disk full', stderr)
        self.assertTrue(device.running and device.paused)
        self.assertNotIn(Opcode.STOP, device.requests)

    def test_live_progress_and_minimum_rate_failure_do_not_pollute_csv(self):
        device = Instrument()
        code, stdout, stderr = self.run_cli(device, 'capture', '--seconds', '6',
                                           '--min-sps', '1000', '--no-auto-zero')
        self.assertEqual(code, 2)
        self.assertIn('capture started (6s)', stderr)
        self.assertIn('5.0s, ', stderr)
        self.assertIn('below --min-sps 1000', stderr)
        summary = json.loads(stderr.splitlines()[-1])
        rows = list(csv.DictReader(io.StringIO(stdout)))
        self.assertEqual(len(rows), summary['records_per_adc_channel']['ch0'])
        self.assertEqual(len(rows), device.rows)
        self.assertTrue(device.running and device.paused)

    def test_capture_reports_no_data(self):
        device = Instrument()

        def silent_read(count):
            if not device.out:
                device.now += device.timeout
                return b''
            return Instrument.read(device, count)

        device.read = silent_read
        code, stdout, stderr = self.run_cli(device, 'capture', '--seconds', '.1')
        self.assertEqual(code, 2)
        self.assertIn('capture incomplete: no samples received', stderr)
        self.assertEqual(list(csv.DictReader(io.StringIO(stdout))), [])
        self.assertTrue(device.running and device.paused)

    def test_start_and_stop_report_ack_without_data_stdout(self):
        device = Instrument()
        code, stdout, stderr = self.run_cli(device, 'start')
        self.assertEqual((code, stdout), (0, ''))
        self.assertIn('started; this command does not capture samples', stderr)
        self.assertTrue(device.running)
        code, stdout, stderr = self.run_cli(device, 'stop')
        self.assertEqual((code, stdout), (0, ''))
        self.assertIn('streaming stopped', stderr)
        self.assertFalse(device.running)

    def test_removed_monitor_and_conflicting_options_are_rejected(self):
        for args in (('monitor',), ('set', '--ch0-auto-gain'), ('set', '--auto-zero'),
                     ('set', '--input-mode', 'full'), ('capture', '--interval', '.2')):
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.run_cli(Instrument(), *args)
