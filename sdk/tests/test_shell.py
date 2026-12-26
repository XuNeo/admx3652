import io
import os
import select
import struct
import unittest
from collections import deque
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from itertools import count
from unittest.mock import patch

from dvm_sdk.cli import main
from dvm_sdk.control import Result
from dvm_sdk.session import DeviceError, Session
from dvm_sdk.shell import run_shell
from dvm_sdk.wire import FrameDecoder, crc16_ibm_sdlc, encode_frame


class Instrument:
    def __init__(self):
        self.rx = FrameDecoder()
        self.queue = bytearray()
        self.commands = []
        self.responses = deque()
        self.before_reply = b''

    @property
    def in_waiting(self):
        return len(self.queue)

    def write(self, frame):
        for body in self.rx.feed(frame):
            self.commands.append(body)
            self.queue.extend(self.before_reply)
            self.before_reply = b''
            result = self.responses.popleft() if self.responses else Result.OK
            if result is not None:
                self.queue.extend(encode_frame(bytes((0x80 | result, body[1]))))
        return len(frame)

    def read(self, count):
        data = bytes(self.queue[:count])
        del self.queue[:count]
        return data

    def close(self):
        pass


class ShellProtocolTests(unittest.TestCase):
    def test_commands_and_event_dispatch_while_waiting_for_replies(self):
        port = Instrument()
        session = Session(port)
        seen = []
        session.on_shell_data = seen.append
        session.on_shell_closed = lambda: seen.append('closed')
        session.on_data = lambda _: seen.append('measurement')
        payload = b'\x00\xff\x7e\x7d' * 16
        port.before_reply = (encode_frame(struct.pack('<BBHBI', 0, 0, 0, 0, 1))
                             + encode_frame(b'\xc2' + payload))
        session.open_shell()
        self.assertEqual(seen, ['measurement', payload])
        session.send_shell_input(payload[:25])
        session.send_shell_input(payload[:1])
        session.close_shell()
        session.close_shell()
        self.assertEqual(seen, ['measurement', payload])
        port.queue.extend(encode_frame(b'\xc3'))
        session.poll()
        self.assertEqual(seen, ['measurement', payload, 'closed'])
        self.assertEqual([(body[0], body[2:]) for body in port.commands],
                         [(0x4e, b''), (0x4f, payload[:25]), (0x4f, payload[:1]),
                          (0x50, b''), (0x50, b'')])

    def test_reject_bad_lengths_and_recover(self):
        port = Instrument()
        session = Session(port)
        seen = []
        session.on_shell_data = seen.append
        session.on_shell_closed = lambda: seen.append('closed')
        for data in (b'', bytes(26)):
            with self.assertRaises(ValueError):
                session.send_shell_input(data)
        self.assertEqual(port.commands, [])
        for body in (b'\xc2', b'\x80'):
            with self.assertRaises(ValueError):
                encode_frame(body)
            fcs = crc16_ibm_sdlc(body).to_bytes(2, 'little')
            frame = (body + fcs).replace(b'\x7d', b'\x7d\x5d').replace(b'\x7e', b'\x7d\x5e')
            port.queue.extend(frame + b'\x7e')
        for body in (b'\xc2' + bytes(65), b'\xc3\x00', b'\xc2z', b'\xc3'):
            port.queue.extend(encode_frame(body))
        session.poll()
        self.assertEqual((session.decoder.errors, session.invalid_packets), (2, 2))
        self.assertEqual(seen, [b'z', 'closed'])

    def test_reject_extra_response_payload_before_accepting_valid_ack(self):
        port = Instrument()
        session = Session(port)
        write = port.write

        def send_invalid_then_valid(frame):
            result = write(frame)
            port.queue[:0] = encode_frame(bytes((0x80, port.commands[-1][1], 1)))
            return result

        with patch.object(port, 'write', side_effect=send_invalid_then_valid):
            session.open_shell()
            session.send_shell_input(b'x')
            session.close_shell()
        self.assertEqual(session.invalid_packets, 3)
        self.assertEqual(len(port.commands), 3)

    def test_busy_failed_and_timeout(self):
        port = Instrument()
        session = Session(port)
        port.responses.extend((Result.BUSY, Result.FAILED, None, None, None))
        for result in (Result.BUSY, Result.FAILED):
            with self.assertRaises(DeviceError) as exc:
                session.send_shell_input(b'x')
            self.assertEqual(exc.exception.result, result)
        with (patch('dvm_sdk.session.time.monotonic', side_effect=range(100)),
              self.assertRaisesRegex(TimeoutError, 'input acceptance unknown')):
            session.send_shell_input(b'y')
        self.assertEqual(port.commands[2:], [port.commands[2]] * 3)
        self.assertEqual(port.commands[2][2:], b'y')


@unittest.skipUnless(os.name == 'posix', 'requires a POSIX terminal')
class ShellTerminalTests(unittest.TestCase):
    def setUp(self):
        import pty
        import termios

        cleanup = ExitStack()
        self.addCleanup(cleanup.close)
        self.master, self.source = pty.openpty()
        self.reader, self.sink = os.pipe()
        for fd in (self.master, self.source, self.reader, self.sink):
            cleanup.callback(os.close, fd)
        self.saved = termios.tcgetattr(self.source)
        self.port = Instrument()
        self.session = Session(self.port)
        self.logs = []

    def assert_restored(self):
        import termios

        self.assertEqual(termios.tcgetattr(self.source), self.saved)
        self.assertTrue(os.get_blocking(self.sink))
        self.assertEqual(select.select([self.source], [], [], 0)[0], [])

    def interaction(self, data=b'', before_reply=b'', responses=()):
        self.port.before_reply = before_reply
        self.port.responses.extend(responses)
        real_write = self.port.write

        def type_after_open(frame):
            if not self.port.commands and data:
                os.write(self.master, data)
            return real_write(frame)

        return patch.object(self.port, 'write', side_effect=type_after_open)

    def test_cli_raw_terminal_escape_binary_output_and_restore(self):
        raw = b'\x00\xff\x7e\x7d\x03\r\x13\n'
        frame = encode_frame(b'\xc2' + raw)
        measurement = encode_frame(struct.pack('<BBHBI', 0, 0, 0, 0, 1))
        with (open(self.source, 'r', closefd=False) as source,
              open(self.sink, 'w', closefd=False) as sink,
              patch('sys.stdin', source), redirect_stdout(sink),
              redirect_stderr(io.StringIO()) as err, patch('dvm_sdk.cli.Session.open',
                                                         return_value=self.session) as opened,
              self.interaction(raw + b'\x1d' + b'ignored\n' * 6, measurement + frame)):
            self.assertEqual(main(['--device', '/dev/fake', 'shell']), 0)
        opened.assert_called_once_with('/dev/fake', 921600)
        self.assertIn('Ctrl-]', err.getvalue())
        self.assertEqual(os.read(self.reader, 4096), raw)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14, 15, 16])
        self.assertEqual(self.port.commands[1][2:], raw)
        self.assert_restored()

    def test_terminal_output_returns_to_column_zero_after_newline(self):
        with self.interaction(b'echo hi\r\x1d', encode_frame(b'\xc2hi\nnsh> ')):
            self.assertEqual(run_shell(self.session, self.source, self.source, self.logs.append), 0)
        self.assertTrue(select.select([self.master], [], [], 0)[0])
        self.assertEqual(os.read(self.master, 4096), b'hi\r\nnsh> ')
        self.assertEqual(self.port.commands[1][2:], b'echo hi\r')
        self.assertTrue(os.get_blocking(self.source))
        self.assert_restored()

    def test_busy_retries_only_after_rejection_keeps_later_input(self):
        first, second = b'a' * 25, b'b' * 5
        with (self.interaction(first + second + b'\x1d', responses=(Result.OK, Result.BUSY)),
              patch('dvm_sdk.shell._BUSY_INTERVAL', 0)):
            self.assertEqual(run_shell(self.session, self.source, self.sink, self.logs.append), 0)
        first_try, retry, remainder = self.port.commands[1:-1]
        self.assertNotEqual(first_try[1], retry[1])
        self.assertEqual([body[2:] for body in (first_try, retry, remainder)], [first, first, second])
        self.assert_restored()

    def test_busy_exhaustion_reports_input_and_closes(self):
        with (self.interaction(b'abc\x1d', responses=(Result.OK, Result.BUSY, Result.BUSY)),
              patch('dvm_sdk.shell._BUSY_INTERVAL', 0), patch('dvm_sdk.shell._BUSY_ATTEMPTS', 2),
              self.assertRaisesRegex(RuntimeError, r'3 input byte\(s\) not accepted')):
            run_shell(self.session, self.source, self.sink, self.logs.append)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14, 15, 15, 16])
        self.assert_restored()

    def test_input_timeout_does_not_retry_with_a_new_id(self):
        with (self.interaction(b'abc', responses=(Result.OK, None, None, None)),
              patch('dvm_sdk.session.time.monotonic', side_effect=count(step=0.05)),
              self.assertRaisesRegex(TimeoutError, 'input acceptance unknown')):
            run_shell(self.session, self.source, self.sink, self.logs.append)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14, 15, 15, 15, 16])
        self.assertEqual(self.port.commands[1:4], [self.port.commands[1]] * 3)
        self.assert_restored()

    def test_remote_close_and_rejected_open_do_not_issue_close(self):
        with self.interaction(before_reply=encode_frame(b'\xc3')):
            self.assertEqual(run_shell(self.session, self.source, self.sink, self.logs.append), 0)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14])
        self.assertIn('shell: closed by device', self.logs)
        self.assert_restored()
        self.port.commands.clear()
        with self.interaction(responses=(Result.BUSY,)), self.assertRaises(DeviceError):
            run_shell(self.session, self.source, self.sink, self.logs.append)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14])
        self.assert_restored()

    def test_remote_close_during_busy_input_reports_unsent_bytes(self):
        write = self.port.write

        def close_during_input(frame):
            size = write(frame)
            if self.port.commands[-1][0] == 0x4f:
                self.port.queue.extend(encode_frame(b'\xc3'))
            return size

        with (patch.object(self.port, 'write', side_effect=close_during_input),
              self.interaction(b'abc', responses=(Result.OK, Result.BUSY)),
              self.assertRaisesRegex(RuntimeError, 'device closed shell; 3 input')):
            run_shell(self.session, self.source, self.sink, self.logs.append)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14, 15])
        self.assert_restored()

    def test_cli_reports_termios_failure_without_traceback(self):
        import errno
        import termios

        with (open(self.source, 'r', closefd=False) as source,
              open(self.sink, 'w', closefd=False) as sink,
              patch('sys.stdin', source), redirect_stdout(sink),
              redirect_stderr(io.StringIO()) as err,
              patch('dvm_sdk.cli.Session.open', return_value=self.session),
              patch('termios.tcgetattr', side_effect=termios.error(errno.EIO, 'terminal disconnected'))):
            self.assertEqual(main(['--device', '/dev/fake', 'shell']), 1)
        self.assertIn('shell: [Errno 5] terminal disconnected', err.getvalue())
        self.assertEqual(self.port.commands, [])
        self.assert_restored()

    def test_keyboard_interrupt_restores_terminal_and_attempts_close(self):
        original_poll = self.session.poll
        first = True

        def interrupt_open(timeout):
            nonlocal first
            if first:
                first = False
                raise KeyboardInterrupt
            original_poll(timeout)

        with (patch.object(self.session, 'poll', side_effect=interrupt_open),
              self.assertRaises(KeyboardInterrupt)):
            run_shell(self.session, self.source, self.sink, self.logs.append)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14, 16])
        self.assert_restored()

    def test_backpressured_output_does_not_block_replies(self):
        os.set_blocking(self.sink, False)
        try:
            while True:
                os.write(self.sink, b'X' * 4096)
        except BlockingIOError:
            pass
        os.set_blocking(self.sink, True)
        real_select = select.select
        with (self.interaction(b'\x1d', encode_frame(b'\xc2blocked')),
              patch('dvm_sdk.shell.select.select', side_effect=lambda r, w, x, t:
                    real_select(r, w, x, 0)),
              self.assertRaisesRegex(OSError, 'stdout did not drain')):
            run_shell(self.session, self.source, self.sink, self.logs.append)
        self.assertEqual([body[0] & 63 for body in self.port.commands], [14, 16])
        self.assert_restored()

    def test_cli_requires_tty_before_opening_port(self):
        with (patch('sys.stdin', io.StringIO()), redirect_stderr(io.StringIO()) as err,
              patch('dvm_sdk.cli.Session.open') as opened, self.assertRaises(SystemExit) as exc):
            main(['--device', '/dev/fake', 'shell'])
        self.assertEqual(exc.exception.code, 2)
        self.assertIn('requires a POSIX terminal', err.getvalue())
        opened.assert_not_called()
