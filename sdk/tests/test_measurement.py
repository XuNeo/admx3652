import unittest
from dataclasses import replace

from dvm_sdk.control import Calibration, Config
from dvm_sdk.measurement import (DEFAULT_GAIN_CORRECTION, DEFAULT_REFERENCE_V,
                                 MeasurementDecoder, code_to_voltage)
from dvm_sdk.wire import DataFrame


def config(**changes):
    cfg = Config(1, 3, True, False, False, False, False,
                 0, 1, 140, 12_500_000, 160_000, raw=True)
    return replace(cfg, **changes)


class MeasurementTests(unittest.TestCase):
    def test_scan_time_and_sequence_wrap(self):
        decoder = MeasurementDecoder()
        first = decoder.decode(DataFrame(1, 65534, False,
                                         ((0, 8388608), (1, 9000000))), config(), 123)
        second = decoder.decode(DataFrame(1, 0, False,
                                          ((0, 8388610), (1, 9000002))), config(), 456)
        self.assertEqual([r.time_ns for r in first + second], [0, 80000, 160000, 240000])
        self.assertEqual([r.gain for r in first], [0, 1])
        self.assertEqual(second[0].host_received_ns, 456)
        self.assertTrue(all(r.segment == 0 and not r.gap_before for r in first + second))
        self.assertTrue(all(r.voltage_v is None for r in first))
        self.assertEqual(first[0].adc_code, 8388608)

    def test_default_reference_zero_negative_and_all_ranges(self):
        for channel in (0, 1):
            for gain, frontend in enumerate((1, .1, 10)):
                cfg = config(ch0_gain=gain, ch1_gain=gain)
                correction = DEFAULT_GAIN_CORRECTION[channel][gain]
                with self.subTest(channel=channel, gain=gain):
                    self.assertEqual(code_to_voltage(0x800000, channel, cfg), 0.0)
                    self.assertAlmostEqual(code_to_voltage(0xc00000, channel, cfg),
                                           DEFAULT_REFERENCE_V / frontend * .5 * correction)
                    self.assertAlmostEqual(code_to_voltage(0x400000, channel, cfg),
                                           -DEFAULT_REFERENCE_V / frontend * .5 * correction)

    def test_external_gain_correction_does_not_change_internal_diagnostics(self):
        cfg = config(ch0_gain=0, channels=1 << 6)
        self.assertAlmostEqual(code_to_voltage(0xc00000, 6, cfg), DEFAULT_REFERENCE_V * .5)
        self.assertAlmostEqual(code_to_voltage(0xc00000, 2, config()), DEFAULT_REFERENCE_V * .5)

    def test_initial_ch0_trim_matches_measured_standard(self):
        for gain, mean in ((0, 15545868.94047619), (1, 9104342.045238094)):
            self.assertAlmostEqual(code_to_voltage(mean, 0, config(ch0_gain=gain)),
                                   2.000009, places=12)
        self.assertEqual(DEFAULT_GAIN_CORRECTION[1], (1.0, 1.0, 1.0))
        self.assertEqual(DEFAULT_GAIN_CORRECTION[0][2], 1.0)

    def test_az_pc_slots_and_fifo_order(self):
        cfg = config(auto_zero=True, pre_charge=True, period_ns=6_480_000)
        records = ((ch, 8388608 + ch) for ch in range(6))
        samples = MeasurementDecoder().decode(DataFrame(1, 0, False, tuple(records)), cfg, 1)
        self.assertEqual([r.channel for r in samples], list(range(6)))
        self.assertEqual([r.time_ns for r in samples], [i * 1_080_000 for i in range(6)])
        self.assertTrue(all(r.auto_zero for r in samples))

    def test_gap_missing_and_config_change_start_new_segments(self):
        decoder = MeasurementDecoder()
        for sequence, gap, cfg in ((0, False, config()), (1, True, config()),
                                   (10, False, config()), (11, False, config(generation=2))):
            record, = decoder.decode(DataFrame(cfg.generation, sequence, gap, ((0, 1),)), cfg, 1)
            self.assertEqual(record.time_ns, 0)
        self.assertEqual(record.segment, 3)

    def test_unknown_config_never_invents_time_or_gain(self):
        record, = MeasurementDecoder().decode(DataFrame(2, 0, False, ((0, 1),)), config(), 1)
        self.assertIsNone(record.time_ns)
        self.assertIsNone(record.gain)
        self.assertIsNone(record.auto_zero)

    def test_wrong_scan_order_breaks_time_even_with_continuous_sequence(self):
        samples = MeasurementDecoder().decode(DataFrame(1, 0, False, ((0, 1), (0, 2))), config(), 1)
        self.assertEqual(samples[1].segment, 1)
        self.assertTrue(samples[1].gap_before)
        self.assertEqual(samples[1].time_ns, 0)

    def test_one_channel_has_full_period_spacing(self):
        cfg = config(channels=2, period_ns=80_000)
        samples = MeasurementDecoder().decode(DataFrame(1, 0, False, ((1, 1), (1, 2))), cfg, 1)
        self.assertEqual([r.time_ns for r in samples], [0, 80_000])

    def test_reference_dac_and_ground_are_distinct_logical_channels(self):
        cfg = config(channels=(1 << 6) | (1 << 8) | (1 << 11),
                     period_ns=6_000_000)
        rows = ((6, 0x900000), (8, 0x880000), (11, 0x800000))
        samples = MeasurementDecoder().decode(DataFrame(1, 0, False, rows), cfg, 1)
        self.assertEqual([r.channel for r in samples], [6, 8, 11])
        self.assertEqual([r.time_ns for r in samples], [0, 2_000_000, 4_000_000])
        self.assertTrue(all(r.voltage_v is None for r in samples))

    def test_two_point_exact_endpoints_per_channel_and_gain_without_initial_trim(self):
        calibrations = {}
        for channel in (0, 1):
            for gain, uv in enumerate((2_000_012, 9_999_998, 199_998)):
                zero = 0x800123 + channel * 0x100 + gain * 0x10
                span = 0x100000 + channel * 0x200 + gain * 0x20
                calibrations[channel, gain] = Calibration(channel, gain, 3, zero, zero + span,
                                                         uv, 0x801234)
        for (channel, gain), cal in calibrations.items():
            cfg = config(ch0_gain=gain, ch1_gain=gain)
            with self.subTest(channel=channel, gain=gain):
                self.assertEqual(code_to_voltage(cal.zero_code, channel, cfg, calibrations), 0.0)
                self.assertEqual(code_to_voltage(cal.reference_code, channel, cfg, calibrations),
                                 cal.reference_uv / 1_000_000)
                self.assertAlmostEqual(code_to_voltage(cal.zero_code -
                                                       (cal.reference_code - cal.zero_code),
                                                       channel, cfg, calibrations),
                                       -cal.reference_uv / 1_000_000)
                self.assertAlmostEqual(code_to_voltage((cal.zero_code + cal.reference_code) // 2,
                                                       channel, cfg, calibrations),
                                       cal.reference_uv / 2_000_000)

    def test_zero_only_uses_pending_zero_and_default_scale_initial_trim(self):
        for channel in (0, 1):
            for gain, frontend in enumerate((1, .1, 10)):
                zero = 0x800123 + channel * 0x100 + gain * 0x10
                calibrations = {(channel, gain): Calibration(channel, gain, 1, zero, 0, 0, 0)}
                cfg = config(ch0_gain=gain, ch1_gain=gain)
                expected = DEFAULT_REFERENCE_V / frontend * .5 * DEFAULT_GAIN_CORRECTION[channel][gain]
                with self.subTest(channel=channel, gain=gain):
                    self.assertEqual(code_to_voltage(zero, channel, cfg, calibrations), 0.0)
                    self.assertAlmostEqual(code_to_voltage(zero + 0x400000, channel, cfg,
                                                           calibrations), expected)
                    self.assertAlmostEqual(code_to_voltage(zero - 0x400000, channel, cfg,
                                                           calibrations), -expected)

    def test_missing_or_no_zero_calibration_retains_original_scale_and_trim(self):
        for channel in (0, 1):
            for gain in range(3):
                cfg = config(ch0_gain=gain, ch1_gain=gain)
                for table in ({}, {(channel, gain): Calibration(channel, gain, 0, 0, 0, 0, 0)}):
                    with self.subTest(channel=channel, gain=gain, table=table):
                        self.assertEqual(code_to_voltage(0x900123, channel, cfg, table),
                                         code_to_voltage(0x900123, channel, cfg))

    def test_other_channel_or_gain_calibration_is_not_reused(self):
        cfg = config(ch0_gain=0, ch1_gain=0)
        table = {(0, 1): Calibration(0, 1, 3, 0x800123, 0x900123, 10_000_000, 0x801234),
                 (1, 0): Calibration(1, 0, 3, 0x800456, 0x900456, 2_000_012, 0x801234)}
        self.assertEqual(code_to_voltage(0x900123, 0, cfg, table),
                         code_to_voltage(0x900123, 0, cfg))
        self.assertEqual(code_to_voltage(0x900456, 1, config(ch1_gain=2), table),
                         code_to_voltage(0x900456, 1, config(ch1_gain=2)))

    def test_active_paired_zero_and_other_gains_pending_zero_remain_independent(self):
        active_zero, pending_zero = 0x800123, 0x800456
        table = {(0, 0): Calibration(0, 0, 3, active_zero, 0x900123, 2_000_012, 0x801234),
                 (0, 1): Calibration(0, 1, 1, pending_zero, 0, 0, 0),
                 (0, 2): Calibration(0, 2, 1, pending_zero, 0, 0, 0)}
        self.assertEqual(code_to_voltage(active_zero, 0, config(ch0_gain=0), table), 0.0)
        self.assertEqual(code_to_voltage(0x900123, 0, config(ch0_gain=0), table), 2.000012)
        self.assertNotEqual(code_to_voltage(pending_zero, 0, config(ch0_gain=0), table), 0.0)
        for gain in (1, 2):
            self.assertEqual(code_to_voltage(pending_zero, 0, config(ch0_gain=gain), table), 0.0)

    def test_all_internal_sources_ignore_external_active_and_pending_zeros(self):
        for flags in (1, 3):
            table = {(ch, gain): Calibration(ch, gain, flags, 0x800123,
                                            0x900123 if flags == 3 else 0,
                                            (2_000_012, 9_999_998, 199_998)[gain] if flags == 3 else 0,
                                            0x801234 if flags == 3 else 0)
                     for ch in (0, 1) for gain in range(3)}
            for channel in range(2, 12):
                for gain in range(3):
                    cfg = config(ch0_gain=gain, ch1_gain=gain)
                    with self.subTest(flags=flags, channel=channel, gain=gain):
                        self.assertEqual(code_to_voltage(0x900123, channel, cfg, table),
                                         code_to_voltage(0x900123, channel, cfg))

    def test_decoder_does_not_apply_any_host_calibration_or_az(self):
        for raw in (False, True):
            for az, pc in ((False, False), (True, False), (True, True)):
                cfg = config(channels=1, auto_zero=az, pre_charge=pc, raw=raw)
                rows = tuple((ch, 0x900123 if ch == 0 else 0x804890) for ch in cfg.scan_channels)
                samples = MeasurementDecoder().decode(DataFrame(1, 0, False, rows, not raw), cfg, 1)
                for record, (_, value) in zip(samples, rows):
                    self.assertEqual(record.adc_code, value if raw else None)
                    self.assertEqual(record.voltage_v, None if raw else value / 2**26)
