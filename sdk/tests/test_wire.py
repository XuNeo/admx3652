import struct
import unittest

from dvm_sdk.wire import FrameDecoder, crc16_ibm_sdlc, encode_frame, parse_data


class WireTests(unittest.TestCase):
    def test_fcs_and_fragmentation(self):
        self.assertEqual(crc16_ibm_sdlc(b'123456789'), 0x906e)
        body = bytes.fromhex('41 7e 7d 00')
        frame = encode_frame(body)
        self.assertIn(b'\x7d\x5e\x7d\x5d', frame)
        decoder = FrameDecoder()
        self.assertEqual([result for byte in frame for result in decoder.feed(bytes((byte,)))], [body])

    def test_bad_frame_recovery(self):
        body = b'\x41\x90'
        decoder = FrameDecoder()
        self.assertEqual(decoder.feed(b'\x7e\x7d\x7e' + b'x' * 700 + b'\x7e' + encode_frame(body)), [body])
        self.assertEqual(decoder.errors, 2)
        broken = bytes((encode_frame(body)[0] ^ 1,)) + encode_frame(body)[1:]
        self.assertEqual(decoder.feed(broken + encode_frame(body)), [body])
        self.assertEqual(decoder.errors, 3)

    def test_fifo_order(self):
        samples = ((0, 0x123456), (1, 0x654321), (4, 0x7d7e00), (0, 0xabcdef))
        body = struct.pack('<BBH', 2, 9, 65534) + b''.join(struct.pack('<BI', *p) for p in samples)
        frame = parse_data(body)
        self.assertEqual(frame.records, samples)
        self.assertEqual(frame.sample_count, 4)
        self.assertTrue(frame.gap_before)
        for invalid in (body[:-1], b'\x04' + body[1:], body[:4] + struct.pack('<BI', 0, 0x1000000)):
            with self.assertRaises(ValueError):
                parse_data(invalid)

    def test_firmware_golden(self):
        get = bytes.fromhex('41 7e')
        self.assertEqual(encode_frame(get), bytes.fromhex('41 7d 5e 00 ca 7e'))
        body = bytes.fromhex('02 2a fe ff 01 7e 7d ff 00 00 01 00 80 00')
        expected = bytes.fromhex('02 2a fe ff 01 7d 5e 7d 5d ff 00 00 01 00 80 00 12 e8 7e')
        self.assertEqual(encode_frame(body), expected)
        self.assertEqual(parse_data(FrameDecoder().feed(expected)[0]).records,
                         ((1, 0xff7d7e), (0, 0x800001)))
