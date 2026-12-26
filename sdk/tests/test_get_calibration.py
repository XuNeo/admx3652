import struct
import unittest
from unittest.mock import patch

from dvm_sdk import Calibration, CalibrationCapabilityError, CalibrationReason, CalibrationResult, DeviceError, Session
from dvm_sdk.control import Opcode, Result, get_calibration_arguments
from dvm_sdk.wire import FrameDecoder, encode_frame


def payload(flags=0, zero=0, reference=0, uv=0, az=0):
    return (bytes((flags,)) + zero.to_bytes(3, 'little')
            + reference.to_bytes(3, 'little') + uv.to_bytes(4, 'little')
            + az.to_bytes(3, 'little'))


def active(channel, gain, zero=0x800123):
    return Calibration(channel, gain, 3, zero, zero + 0x100000,
                       (2_000_012, 9_999_998, 199_998)[gain], 0x801234)


class Instrument:
    def __init__(self, channels=3):
        self.decoder = FrameDecoder()
        self.out = bytearray()
        self.requests = []
        self.now = 0.0
        self.channels = channels
        self.generation = 1
        self.running = False
        self.gains = [0, 0]
        self.calibrations = {}
        self.query_errors = {}
        self.points = {}
        self.point_errors = {}
        self.manage_result = Result.OK
        self.calibrate_result = Result.OK
        self.on_start = b''
        self.raw = False
        self.rate_result = Result.OK

    @property
    def in_waiting(self):
        return len(self.out)

    def snapshot(self):
        return struct.pack('<BBBBHII', self.generation, 0x78 | (int(self.running) << 2) | (int(self.raw) << 7),
                           self.gains[0] | (self.gains[1] << 2), 140, self.channels,
                           100_000, 10_000_000)

    def write(self, chunk):
        for body in self.decoder.feed(chunk):
            op = Opcode(body[0] & 63)
            args = body[2:]
            self.requests.append((op, args))
            response = bytes((0x80, body[1]))
            if op == Opcode.GET_CONFIG:
                response += self.snapshot()
            elif op == Opcode.GET_SELF_RATES:
                if self.rate_result == Result.OK:
                    assert args == b'\0'
                    response += struct.pack('<BII', 10, 50_000, 49_960)
                else:
                    response = bytes((0x80 | self.rate_result, body[1]))
            elif op == Opcode.GET_CALIBRATION:
                key = tuple(args)
                if key in self.query_errors:
                    error = self.query_errors[key]
                    if error is None:
                        continue
                    if isinstance(error, Result):
                        response = bytes((0x80 | error, body[1]))
                    else:
                        response += error
                else:
                    cal = self.calibrations.get(key)
                    response += (payload(cal.flags, cal.zero_code, cal.reference_code,
                                         cal.reference_uv, cal.az_code) if cal else payload())
            elif op == Opcode.GET_CAL_POINT:
                key = tuple(args)
                if key in self.point_errors:
                    error = self.point_errors[key]
                    if error is None:
                        continue
                    if isinstance(error, Result):
                        response = bytes((0x80 | error, body[1]))
                    else:
                        response += error
                else:
                    response += self.points.get(key, bytes(8))
            elif op == Opcode.MANAGE_CAL:
                response = bytes((0x80 | self.manage_result, body[1]))
                if self.manage_result == Result.OK:
                    self.running = False
                    self.generation += 1
                    ch, gain, action, value = args
                    for key in list(self.points):
                        if key[0] == ch and (gain == 255 or key[1] == gain):
                            if action == 2 or key[2] == value:
                                del self.points[key]
                    if action == 2 and value == 0:
                        for key in list(self.calibrations):
                            if key[0] == ch and (gain == 255 or key[1] == gain):
                                del self.calibrations[key]
            elif op == Opcode.CALIBRATE:
                self.running = False
                reason = (CalibrationReason.NONE if self.calibrate_result == Result.OK
                          else CalibrationReason.UNSTABLE)
                response = bytes((0x80 | self.calibrate_result, body[1]))
                response += struct.pack('<BiiB', reason, 0x800123, -(1 << 31), 0)
                self.generation += 1
            elif op in (Opcode.START, Opcode.STOP):
                self.running = op == Opcode.START
                if self.running:
                    self.out.extend(self.on_start)
            else:
                raise AssertionError(f'unexpected opcode {op}')
            self.out.extend(encode_frame(response))
        return len(chunk)

    def close(self):
        pass

    def read(self, count):
        if not self.out:
            self.now += self.timeout
        chunk = bytes(self.out[:count])
        del self.out[:count]
        return chunk


class CalibrationPayloadTests(unittest.TestCase):
    def test_little_endian_payload_and_public_dataclass(self):
        cal = Calibration.decode(bytes.fromhex('03 56 34 12 ab 89 67 90 84 1e 00 ef cd ab'), 1, 0)
        self.assertEqual(cal, Calibration(1, 0, 3, 0x123456, 0x6789ab, 2_000_016, 0xabcdef))
        self.assertTrue(cal.zero_ready)
        self.assertTrue(cal.valid)

    def test_no_calibration_and_pending_zero(self):
        for channel in (0, 1):
            for gain in range(3):
                with self.subTest(channel=channel, gain=gain):
                    empty = Calibration.decode(payload(), channel, gain)
                    self.assertFalse(empty.zero_ready)
                    self.assertFalse(empty.valid)
                    pending = Calibration.decode(payload(1, 0x800123), channel, gain)
                    self.assertTrue(pending.zero_ready)
                    self.assertFalse(pending.valid)
                    self.assertEqual(pending.zero_code, 0x800123)

    def test_reference_window_endpoints_per_gain(self):
        for gain, low, high in ((0, 1_800_000, 2_200_000), (1, 9_000_000, 10_000_000),
                                (2, 180_000, 220_000)):
            for uv in (low, high):
                with self.subTest(gain=gain, uv=uv):
                    self.assertEqual(Calibration.decode(payload(3, 1, 0xfffffe, uv, 1), 0, gain)
                                     .reference_uv, uv)
            for uv in (0, low - 1, high + 1, 10_000_001):
                with self.subTest(gain=gain, uv=uv), self.assertRaises(ValueError):
                    Calibration.decode(payload(3, 1, 2, uv, 1), 0, gain)

    def test_rejects_flags_and_inconsistent_presence(self):
        for flags in (2, 4, 7, 0x80, 0xff):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                Calibration.decode(payload(flags, 1, 2, 2_000_000, 1), 0, 0)
        with self.assertRaises(ValueError):
            Calibration.decode(payload(0, 1), 0, 0)
        for flags in (0, 1):
            for field in ('reference', 'uv', 'az'):
                with self.subTest(flags=flags, field=field), self.assertRaises(ValueError):
                    Calibration.decode(payload(flags, flags, **{field: 1}), 0, 0)

    def test_rejects_rail_codes_and_nonpositive_span(self):
        for zero in (0, 0xffffff):
            with self.subTest(zero=zero), self.assertRaises(ValueError):
                Calibration.decode(payload(1, zero), 0, 0)
        for zero, ref, az in ((0, 2, 1), (0xffffff, 2, 1), (1, 0, 1),
                              (1, 0xffffff, 1), (1, 2, 0), (1, 2, 0xffffff),
                              (2, 2, 1), (3, 2, 1)):
            with self.subTest(zero=zero, ref=ref, az=az), self.assertRaises(ValueError):
                Calibration.decode(payload(3, zero, ref, 2_000_000, az), 0, 0)

    def test_rejects_wrong_length(self):
        for body in (b'', payload()[:-1], payload() + b'\x00'):
            with self.subTest(length=len(body)), self.assertRaises(ValueError):
                Calibration.decode(body, 0, 0)

    def test_invalid_request_arguments_are_not_sent(self):
        port = Instrument()
        session = Session(port)
        for channel in (-1, 2, 0.0, True, False, '0', None):
            with self.subTest(channel=channel), self.assertRaises(ValueError):
                session.get_calibration(channel, 0)
        for gain in (-1, 3, 0.0, True, False, 'x1', None):
            with self.subTest(gain=gain), self.assertRaises(ValueError):
                session.get_calibration(0, gain)
        self.assertEqual(port.requests, [])
        self.assertEqual(get_calibration_arguments(1, 2), b'\x01\x02')


class CalibrationSessionTests(unittest.TestCase):
    def test_get_calibration_reads_and_updates_cache_per_channel_gain(self):
        port = Instrument()
        session = Session(port)
        cache = session.calibrations
        for channel in (0, 1):
            for gain in range(3):
                key = channel, gain
                port.calibrations[key] = active(*key)
                self.assertEqual(session.get_calibration(*key), port.calibrations[key])
                self.assertEqual(cache[key], port.calibrations[key])
        port.calibrations[0, 0] = active(0, 0, zero=0x800456)
        self.assertEqual(session.get_calibration(0, 0).zero_code, 0x800456)
        self.assertEqual(port.requests[-1], (Opcode.GET_CAL_POINT, b'\x00\x00\x07'))
        self.assertEqual(len(port.requests), 7 * 9)
        self.assertIs(session.calibrations, cache)

    def test_get_config_does_not_implicitly_read_or_clear_calibrations(self):
        port = Instrument()
        session = Session(port)
        session.calibrations[0, 0] = active(0, 0)
        session.get_config()
        self.assertEqual(port.requests, [(Opcode.GET_CONFIG, b'')])
        self.assertEqual(session.calibrations, {(0, 0): active(0, 0)})

    def test_start_queries_config_not_calibration(self):
        for mask in (1, 2, 3, 1 | (1 << 6), 0xffc):
            for raw in (False, True):
                with self.subTest(mask=mask, raw=raw):
                    port = Instrument(mask)
                    port.raw = raw
                    session = Session(port)
                    session.start()
                    self.assertEqual(port.requests, [(Opcode.GET_CONFIG, b''), (Opcode.START, b'')])
                    self.assertEqual(session.calibrations, {})
                    self.assertEqual(session.config.raw, raw)
                    self.assertTrue(session.config.running)

    def test_start_refreshes_config_but_leaves_diagnostic_calibration_cache(self):
        port = Instrument(1)
        port.calibrations[0, 0] = active(0, 0)
        session = Session(port)
        old = session.get_calibration(0, 0)
        session.start()
        session.stop()
        port.calibrations[0, 0] = active(0, 0, zero=0x800456)
        port.channels = 2
        port.generation += 1
        session.start()
        self.assertEqual(session.config.generation, port.generation)
        self.assertEqual(session.config.channels, 2)
        self.assertEqual(session.calibrations, {(0, 0): old})

    def test_successful_calibration_invalidates_all_cached_gains_and_channels(self):
        for uv in (0, 199_998):
            with self.subTest(uv=uv):
                port = Instrument()
                session = Session(port)
                session.start()
                cache = session.calibrations
                for ch in (0, 1):
                    for gain in range(3):
                        session.get_calibration(ch, gain)
                self.assertEqual(len(cache), 6)
                result = session.calibrate(0, uv)
                self.assertEqual(result, CalibrationResult(CalibrationReason.NONE, 0x800123, None))
                self.assertFalse(session.config.running)
                self.assertEqual(cache, {})
                self.assertIs(session.calibrations, cache)
                # CALIBRATE has no snapshot; START must fetch the new generation.
                self.assertNotEqual(session.config.generation, port.generation)
                session.start()
                self.assertEqual(session.config.generation, port.generation)

    def test_failed_calibration_still_stops_capture_without_invalidating_cache(self):
        port = Instrument()
        session = Session(port)
        session.start()
        before = dict(session.calibrations)
        port.calibrate_result = Result.FAILED
        with self.assertRaises(DeviceError):
            session.calibrate(0, 0)
        self.assertFalse(session.config.running)
        self.assertEqual(session.calibrations, before)

    def test_capture_does_not_depend_on_external_table_query_support(self):
        port = Instrument()
        port.query_errors[0, 0] = Result.INVALID
        port.point_errors[0, 0, 0] = Result.FAILED
        session = Session(port)
        session.start()
        self.assertTrue(session.config.running)
        self.assertEqual(session.calibrations, {})
        self.assertNotIn(Opcode.GET_CALIBRATION, [op for op, _ in port.requests])
        self.assertNotIn(Opcode.GET_CAL_POINT, [op for op, _ in port.requests])

    def test_missing_or_invalid_calibration_query_never_falls_back(self):
        for response in (None, b'', payload()[:-1], payload() + b'\x00',
                         payload(2, 1, 2, 2_000_000, 1), payload(3, 1, 2, 200_000, 1)):
            with self.subTest(response=response):
                port = Instrument()
                port.query_errors[0, 0] = response
                session = Session(port)
                with (patch('dvm_sdk.session.time.monotonic', side_effect=lambda: port.now),
                      self.assertRaisesRegex(TimeoutError, 'GET_CALIBRATION')):
                    session.get_calibration(0, 0)
                self.assertEqual(port.requests.count((Opcode.GET_CALIBRATION, b'\x00\x00')), 3)
                self.assertEqual(session.invalid_packets, 0 if response is None else 3)
                self.assertEqual(session.calibrations, {})
                self.assertNotIn((Opcode.START, b''), port.requests)

    def test_first_data_after_calibration_uses_device_voltage_and_new_generation(self):
        port = Instrument(1)
        session = Session(port)
        session.get_config()
        session.calibrate(0, 2_000_012)
        cal = active(0, 0)
        port.calibrations[0, 0] = cal
        port.on_start = encode_frame(struct.pack('<BBHBi', 1, port.generation, 0,
                                                0, round(cal.reference_uv / 1e6 * 2**26)))
        samples = []
        session.on_measurements = samples.extend
        session.start()
        self.assertEqual(session.unknown_generation_frames, 0)
        self.assertEqual(samples[0].voltage_v, round(cal.reference_uv / 1e6 * 2**26) / 2**26)
        self.assertIsNone(samples[0].adc_code)
        self.assertEqual(samples[0].gain, 0)

    def test_auto_gain_state_changed_keeps_device_voltage_for_each_channel(self):
        port = Instrument()
        session = Session(port)
        for ch in (0, 1):
            for gain in range(3):
                port.calibrations[ch, gain] = active(ch, gain, zero=0x800123 + ch * 10)
        session.start()
        samples = []
        session.on_measurements = samples.extend
        for gain in range(3):
            port.gains = [gain, gain]
            port.generation += 1
            port.out.extend(encode_frame(b'\xc1' + port.snapshot()))
            data = struct.pack('<BBH', 1, port.generation, gain * 2)
            data += b''.join(struct.pack('<Bi', ch, round(port.calibrations[ch, gain].reference_uv / 1e6 * 2**26))
                             for ch in (0, 1))
            port.out.extend(encode_frame(data))
            session.poll()
        self.assertEqual([row.gain for row in samples], [0, 0, 1, 1, 2, 2])
        self.assertEqual([row.voltage_v for row in samples],
                         [round(port.calibrations[ch, gain].reference_uv / 1e6 * 2**26) / 2**26
                          for gain in range(3) for ch in (0, 1)])
        self.assertEqual(session.unknown_generation_frames, 0)
        self.assertEqual(session.invalid_packets, 0)
