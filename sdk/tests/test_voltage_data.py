import struct
import unittest
from dataclasses import replace
from unittest.mock import patch

from dvm_sdk import Calibration, Config, Parameter, SelfCalibration, Session
from dvm_sdk.control import set_arguments
from dvm_sdk.measurement import MeasurementDecoder
from dvm_sdk.wire import DataFrame, FrameDecoder, encode_frame, parse_data


def config(raw=False):
    return Config(1, 1, True, False, False, False, False, 0, 0, 140, 50_000, 20_000_000, raw)


def data(values, voltage=True, gap=False, generation=1):
    header = struct.pack('<BBH', int(voltage) | (int(gap) << 1), generation, 0)
    return header + b''.join(struct.pack('<Bi' if voltage else '<BI', 0, value) for value in values)


class VoltageWireTests(unittest.TestCase):
    def test_signed_q26_voltage_boundaries_and_fragmented_frame(self):
        values = (-(1 << 31), -(1 << 26), -1, 0, 1, 1 << 26, (1 << 31) - 1)
        body = data(values, gap=True)
        self.assertEqual(len(body), 4 + 5 * len(values))
        decoder = FrameDecoder()
        decoded = [body for byte in encode_frame(body) for body in decoder.feed(bytes((byte,)))]
        frame = parse_data(decoded[0])
        self.assertTrue(frame.voltage)
        self.assertTrue(frame.gap_before)
        self.assertEqual(frame.records, tuple((0, value) for value in values))
        samples = MeasurementDecoder().decode(frame, config(), 42)
        self.assertEqual([r.voltage_v for r in samples], [v / 2**26 for v in values])
        self.assertTrue(all(r.adc_code is None for r in samples))
        self.assertEqual(samples[0].voltage_v, -32)
        self.assertEqual(samples[-1].voltage_v, 32 - 2**-26)

    def test_raw_u24_boundaries_and_no_voltage(self):
        frame = parse_data(data((0, 0x800000, 0xffffff), voltage=False))
        self.assertFalse(frame.voltage)
        samples = MeasurementDecoder().decode(frame, config(raw=True), 42)
        self.assertEqual([r.adc_code for r in samples], [0, 0x800000, 0xffffff])
        self.assertTrue(all(r.voltage_v is None for r in samples))
        self.assertFalse(DataFrame(1, 0, False, ((0, 1),)).voltage)

    def test_all_flag_bytes_lengths_channels_and_raw_overflow(self):
        body = data((0,))
        for flags in range(256):
            with self.subTest(flags=flags):
                candidate = bytes((flags,)) + body[1:]
                if flags <= 3:
                    self.assertEqual(parse_data(candidate).voltage, bool(flags & 1))
                else:
                    with self.assertRaises(ValueError):
                        parse_data(candidate)
        for bad in (b'', body[:4], body[:-1], body + b'\0', data((0,) * 65),
                    data((0x1000000,), voltage=False), data((0xffffffff,), voltage=False),
                    body[:4] + bytes((12,)) + body[5:], body[:4] + bytes((255,)) + body[5:]):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                parse_data(bad)
        self.assertEqual(parse_data(data((0,) * 64)).sample_count, 64)


class RawConfigTests(unittest.TestCase):
    def test_config_raw_flag_does_not_shift_existing_five_boolean_fields(self):
        for flags in range(256):
            with self.subTest(flags=flags):
                snapshot = struct.pack('<BBBBHII', 1, flags, 9, 140, 1, 50_000, 20_000_000)
                decoded = Config.decode(snapshot)
                self.assertEqual((decoded.running, decoded.ch0_auto_gain, decoded.ch1_auto_gain,
                                  decoded.auto_zero, decoded.pre_charge),
                                 tuple(bool(flags & (1 << bit)) for bit in range(2, 7)))
                self.assertEqual(decoded.raw, bool(flags & 128))
                self.assertEqual((decoded.ch0_gain, decoded.ch1_gain), (1, 2))
        self.assertFalse(Config(1, 1, False, False, False, False, False,
                                0, 0, 140, 50_000, 20_000_000).raw)

    def test_raw_parameter_has_exact_boolean_encoding(self):
        self.assertEqual(Parameter.RAW, 11)
        for value in (0, 1, False, True):
            self.assertEqual(set_arguments({Parameter.RAW: value}), bytes((11, value)))
        for value in (-1, 2, 255, None, '1', 1.0):
            with self.subTest(value=value), self.assertRaises(ValueError):
                set_arguments({Parameter.RAW: value})

    def test_set_config_requires_raw_mode_readback_match(self):
        session = Session(None)
        session.config = config()
        with patch.object(session, '_command'):
            with self.assertRaisesRegex(ValueError, 'requested RAW mode'):
                session.set_config({Parameter.RAW: 1})


class VoltageMeasurementTests(unittest.TestCase):
    def test_no_calibration_or_az_in_both_modes_even_with_populated_sdk_caches(self):
        from test_capture import Instrument

        for raw in (False, True):
            port = Instrument()
            session = Session(port)
            session.config = replace(config(raw), auto_zero=True, pre_charge=True)
            session.calibrations[(0, 0)] = Calibration(0, 0, 3, 0x700000, 0x900000, 2_000_000, 0x800000)
            session.self_calibrations[0] = SelfCalibration(0, 49_960, 123, True, ((1, 2),) * 10)
            received = []
            frames = []
            session.on_measurements = received.extend
            session.on_data = frames.append
            port.out.extend(encode_frame(data((0x900000,), voltage=not raw)))
            with patch('dvm_sdk.measurement.code_to_voltage', side_effect=AssertionError('double calibration')):
                session.poll()
            self.assertEqual(received[0].adc_code, 0x900000 if raw else None)
            self.assertEqual(received[0].voltage_v, None if raw else 0x900000 / 2**26)
            self.assertEqual(frames[0].voltage, not raw)
            self.assertEqual(len(session.calibrations), 1)

    def test_same_generation_mode_mismatch_rejected_before_any_callback_or_stats(self):
        for raw in (False, True):
            frame = parse_data(data((1,), voltage=raw))
            with self.assertRaisesRegex(ValueError, 'RAW mode'):
                MeasurementDecoder().decode(frame, config(raw), 1)
            session = Session(None)
            session.config = config(raw)
            seen = []
            session.on_data = seen.append
            session.on_measurements = seen.extend
            with self.assertRaisesRegex(ValueError, 'RAW mode'):
                session._accept(data((1,), voltage=raw))
            self.assertEqual(seen, [])
            self.assertEqual(session.stats.records, 0)
            self.assertEqual(session.channel_counts, [0] * 12)

    def test_poll_counts_mode_mismatch_and_recovers_on_next_valid_frame(self):
        from test_capture import Instrument
        port = Instrument()
        port.out.extend(encode_frame(data((1,), voltage=False)) + encode_frame(data((-1,))))
        session = Session(port)
        session.config = config()
        seen = []
        session.on_measurements = seen.extend
        session.poll()
        self.assertEqual(session.invalid_packets, 1)
        self.assertEqual(session.stats.records, 1)
        self.assertEqual(seen[0].voltage_v, -2**-26)

    def test_unknown_config_retains_wire_value_but_not_invented_time_or_gain(self):
        for raw in (False, True):
            for cfg in (None, replace(config(not raw), generation=2)):
                frame = parse_data(data((1,), voltage=not raw))
                record, = MeasurementDecoder().decode(frame, cfg, 1)
                self.assertIsNone(record.time_ns)
                self.assertIsNone(record.gain)
                self.assertIsNone(record.auto_zero)
                self.assertEqual(record.adc_code, 1 if raw else None)
                self.assertEqual(record.voltage_v, None if raw else 2**-26)

    def test_raw_mode_transition_starts_new_segment(self):
        decoder = MeasurementDecoder()
        voltage, = decoder.decode(parse_data(data((1,))), config(), 1)
        raw, = decoder.decode(parse_data(data((2,), voltage=False, generation=2)),
                              replace(config(True), generation=2), 2)
        self.assertEqual((voltage.segment, raw.segment), (0, 1))
        self.assertEqual((voltage.time_ns, raw.time_ns), (0, 0))
        self.assertIsNone(voltage.adc_code)
        self.assertIsNone(raw.voltage_v)


if __name__ == '__main__':
    unittest.main()
