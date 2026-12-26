import struct
import unittest
from unittest.mock import patch

from dvm_sdk.control import Opcode, Parameter
from dvm_sdk.session import Session
from dvm_sdk.wire import FrameDecoder, encode_frame


def config(gen, running=True):
    return struct.pack('<BBBBHII', gen, 1 | (4 if running else 0), 5, 140, 1,
                       12_500_000, 80_000)


def data(gen, seq, gap=False):
    return struct.pack('<BBHBI', 3 if gap else 1, gen, seq, 0, 0x7d1234)


class Instrument:
    def __init__(self):
        self.rx = FrameDecoder()
        self.out = bytearray()
        self.running = True
        self.generation = 0

    @property
    def in_waiting(self):
        return len(self.out)

    def write(self, chunk):
        for body in self.rx.feed(chunk):
            op, request_id = body[0] & 63, body[1]
            response = bytes((0x80, request_id))
            if op == Opcode.GET_CONFIG:
                self.out.extend(encode_frame(response + config(self.generation, self.running)))
            elif op == Opcode.SET_CONFIG:
                self.out.extend(encode_frame(data(self.generation, 0xfffe)))
                self.generation += 1
                self.out.extend(encode_frame(response + config(self.generation)))
                self.out.extend(encode_frame(data(self.generation, 0xffff, True)))
            elif op == Opcode.GET_CALIBRATION:
                self.out.extend(encode_frame(response + bytes(14)))
            elif op == Opcode.GET_CAL_POINT:
                self.out.extend(encode_frame(response + bytes(8)))
            elif op == Opcode.GET_SELF_RATES:
                self.out.extend(encode_frame(response + struct.pack('<BII', 1, 50_000, 49_960)))
            else:
                self.running = op == Opcode.START
                self.out.extend(encode_frame(response))
        return len(chunk)

    def read(self, count):
        count = min(count, 3)
        body = bytes(self.out[:count])
        del self.out[:count]
        return body


class SessionTests(unittest.TestCase):
    def test_set_config_rejects_noninteger_values_before_writing(self):
        port = Instrument()
        session = Session(port)
        with patch.object(port, 'write', wraps=port.write) as write:
            for parameter in Parameter:
                for value in (1.0, '1', None):
                    with self.subTest(parameter=parameter, value=value), self.assertRaises(ValueError):
                        session.set_config({parameter: value})
            write.assert_not_called()

    def test_data_callback_value_error_is_not_an_invalid_packet(self):
        for callback in ('on_data', 'on_measurements'):
            with self.subTest(callback=callback):
                port = Instrument()
                session = Session(port)
                port.out.extend(encode_frame(data(0, 0)))
                with (patch.object(session, callback, side_effect=ValueError('consumer failed')),
                      self.assertRaisesRegex(ValueError, 'consumer failed')):
                    while port.in_waiting:
                        session.poll()
                self.assertEqual(session.invalid_packets, 0)
                self.assertEqual(session.stats.records, 1)

    def test_measurements_use_the_config_at_frame_reception(self):
        port = Instrument()
        session = Session(port)
        session.get_config()
        session.on_data = lambda _: setattr(session, 'config', None)
        records = []
        session.on_measurements = records.extend
        port.out.extend(encode_frame(data(0, 0)))
        while port.in_waiting:
            session.poll()
        self.assertEqual(len(records), 1)
        self.assertEqual((records[0].time_ns, records[0].gain), (0, 1))

    def test_control_and_data_interleave(self):
        serial = Instrument()
        session = Session(serial)
        self.assertTrue(session.get_config().running)
        seen = []
        session.on_data = lambda frame: seen.append((session.config.generation, frame.first_sequence))
        self.assertEqual(session.set_config({Parameter.CH0_GAIN: 2}).generation, 1)
        while serial.in_waiting:
            session.poll()
        self.assertEqual(seen, [(0, 0xfffe), (1, 0xffff)])
        self.assertEqual(session.unknown_generation_frames, 0)
        self.assertEqual(session.stats.gaps, 1)
        session.stop()
        self.assertFalse(session.config.running)
        session.start()
        self.assertTrue(session.config.running)
