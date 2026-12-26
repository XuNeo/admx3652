"""POSIX terminal bridge for an existing DVM Session."""

import os
import select
import time
from collections.abc import Callable
from contextlib import ExitStack

from .control import SHELL_INPUT_MAX, Result
from .session import DeviceError, Session

_ESCAPE = b'\x1d'  # Ctrl-]
_BUSY_ATTEMPTS = 10
_BUSY_INTERVAL = 0.05
_OUTPUT_LIMIT = 64 * 1024


def run_shell(session: Session, source: int, sink: int, log: Callable[[str], None]) -> int:
    import termios
    import tty

    output = bytearray()
    remote_closed = False
    close_needed = False

    def flush_output() -> None:
        if output:
            try:
                sent = os.write(sink, output)
            except BlockingIOError:
                return
            del output[:sent]

    def receive(data: bytes) -> None:
        if len(output) + len(data) > _OUTPUT_LIMIT:
            raise OSError('shell stdout cannot keep up; output buffer full')
        output.extend(data)
        flush_output()

    def closed() -> None:
        nonlocal remote_closed
        remote_closed = True

    def restore_terminal(settings: list) -> None:
        try:
            # Do not leave a paste after Ctrl-] for the host shell to execute.
            termios.tcflush(source, termios.TCIFLUSH)
        finally:
            termios.tcsetattr(source, termios.TCSANOW, settings)

    try:
        with ExitStack() as cleanup:
            cleanup.callback(restore_terminal, termios.tcgetattr(source))
            cleanup.callback(os.set_blocking, sink, os.get_blocking(sink))
            cleanup.callback(setattr, session, 'on_shell_data', session.on_shell_data)
            cleanup.callback(setattr, session, 'on_shell_closed', session.on_shell_closed)
            tty.setraw(source, termios.TCSANOW)
            if os.isatty(sink):
                # Keep raw input, but make LF return the display to column zero.
                settings = termios.tcgetattr(sink)
                cleanup.callback(termios.tcsetattr, sink, termios.TCSANOW, settings)
                output_settings = settings.copy()
                output_settings[1] |= termios.OPOST | termios.ONLCR
                termios.tcsetattr(sink, termios.TCSANOW, output_settings)
            os.set_blocking(sink, False)
            session.on_shell_data = receive
            session.on_shell_closed = closed
            close_needed = True
            try:
                session.open_shell()
            except DeviceError:
                # OPEN was rejected; in particular, do not close someone else's BUSY shell.
                close_needed = False
                raise
            log('shell: Ctrl-] to exit')

            pending = b''
            attempts = 0
            retry_at = 0.0
            exiting = False
            while not remote_closed and (not exiting or pending):
                if not pending and select.select([source], [], [], 0)[0]:
                    chunk = os.read(source, SHELL_INPUT_MAX)
                    pending, escape, _ = chunk.partition(_ESCAPE)
                    exiting = bool(escape) or not chunk
                if pending and time.monotonic() >= retry_at:
                    try:
                        session.send_shell_input(pending)
                    except DeviceError as exc:
                        if exc.result != Result.BUSY:
                            raise
                        if remote_closed:
                            break
                        attempts += 1
                        if attempts == _BUSY_ATTEMPTS:
                            raise RuntimeError(f'SHELL_INPUT still BUSY; {len(pending)} input '
                                               'byte(s) not accepted') from exc
                        retry_at = time.monotonic() + _BUSY_INTERVAL
                    else:
                        pending = b''
                        attempts = 0
                        retry_at = 0.0
                if not remote_closed and (not exiting or pending):
                    session.poll(0.02)
                    flush_output()

            if pending:
                raise RuntimeError(f'device closed shell; {len(pending)} input byte(s) not accepted')
            if not remote_closed:
                close_needed = False  # close_shell already does bounded same-frame retries.
                session.close_shell()
            else:
                log('shell: closed by device')
            deadline = time.monotonic() + 1
            while output:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not select.select([], [sink], [], remaining)[1]:
                    raise OSError('shell stdout did not drain')
                flush_output()
    except termios.error as exc:
        # termios.error is not an OSError, even though it carries errno.
        raise OSError(*exc.args) from exc
    finally:
        if close_needed and not remote_closed:
            try:
                session.close_shell()
            except (OSError, ValueError, RuntimeError, KeyboardInterrupt) as exc:
                log(f'shell: could not confirm close: {exc or "interrupted"}')
    return 0
