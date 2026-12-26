"""Synchronous, single-request DVM client. DATA and events dispatch during commands."""

import secrets
import struct
import time
from collections.abc import Callable
from dataclasses import dataclass, replace
from functools import partial

from .control import (MAX_CALIBRATION_POINTS, SHELL_DATA_MAX, SHELL_INPUT_MAX,
                      Calibration, CalibrationAction, CalibrationPoint,
                      CalibrationReply, CalibrationResult, Config, Event, Opcode, Parameter,
                      Result, SelfCalibration, SelfCalibrationResult, calibrate_arguments,
                      decode_response, get_cal_point_arguments, get_calibration_arguments,
                      get_self_cal_arguments, manage_cal_arguments, selfcal_arguments, set_arguments)
from .measurement import MeasurementDecoder
from .wire import (FLAG, TYPE_COMMAND, TYPE_DATA, TYPE_EVENT, TYPE_MASK,
                   TYPE_RESPONSE, FrameDecoder, encode_frame, parse_data)


class DeviceError(RuntimeError):
    def __init__(self, opcode: Opcode, result: Result,
                 calibration: CalibrationResult | SelfCalibrationResult | None = None) -> None:
        super().__init__(f'{opcode.name}: {result.name}')
        self.result = result
        self.calibration = calibration


class CalibrationCapabilityError(RuntimeError):
    """The device explicitly rejected a required calibration protocol."""


@dataclass
class CaptureStats:
    records: int = 0
    known_missing: int = 0
    out_of_order: int = 0
    gaps: int = 0
    next_sequence: int | None = None

    def add(self, frame) -> None:
        if self.next_sequence is not None:
            distance = (frame.first_sequence - self.next_sequence) & 0xffff
            if distance >= 0x8000:
                if not frame.gap_before:
                    self.out_of_order += 1
                    return
            else:
                self.known_missing += distance
        self.records += frame.sample_count
        self.gaps += frame.gap_before
        self.next_sequence = (frame.first_sequence + frame.sample_count) & 0xffff


class Session:
    def __init__(self, port) -> None:
        self.port = port
        self.config: Config | None = None
        self.calibrations: dict[tuple[int, int], Calibration] = {}
        self.supports_calibration_points: bool | None = None
        self.self_calibrations: dict[int, SelfCalibration] = {}
        self.supports_self_calibration: bool | None = None
        self.supports_self_rates: bool | None = None
        self.supports_self_banks: bool | None = None
        self.decoder = FrameDecoder()
        self.stats = CaptureStats()
        self.channel_counts = [0] * 12
        self.invalid_packets = 0
        self.unknown_generation_frames = 0
        self.on_payload = None
        self.on_data = None
        self.on_measurements = None
        self.on_shell_data: Callable[[bytes], None] | None = None
        self.on_shell_closed: Callable[[], None] | None = None
        self._measurements = MeasurementDecoder()
        self._id = secrets.randbelow(256)
        self._pending = None
        self._reply = None

    @classmethod
    def open(cls, device: str, baud: int = 921600) -> 'Session':
        import serial

        return cls(serial.Serial(device, baudrate=baud, timeout=0.02,
                                 write_timeout=0.25, exclusive=True))

    def __enter__(self) -> 'Session':
        return self

    def __exit__(self, *exc) -> None:
        try:
            self.port.close()
        finally:
            self.calibrations.clear()
            self.self_calibrations.clear()

    def reset_statistics(self) -> None:
        self.stats = CaptureStats()
        self.channel_counts = [0] * 12
        self.decoder.errors = 0
        self.invalid_packets = 0
        self.unknown_generation_frames = 0

    def poll(self, timeout: float = 0.05) -> None:
        self.port.timeout = timeout
        for body in self.decoder.feed(self.port.read(min(self.port.in_waiting or 1, 4096))):
            try:
                notify = self._accept(body)
            except ValueError:
                self.invalid_packets += 1
                continue
            if notify is not None:
                notify()
            if self.on_payload is not None:
                self.on_payload(body)

    def _accept(self, body: bytes) -> Callable[[], None] | None:
        kind = body[0] & TYPE_MASK
        field = body[0] & ~TYPE_MASK
        if kind == TYPE_DATA:
            return self._accept_data(body)
        elif kind == TYPE_EVENT and field == Event.STATE_CHANGED:
            self.config = Config.decode(body[1:])
        elif kind == TYPE_EVENT and field == Event.SHELL_DATA:
            if not 1 <= len(body) - 1 <= SHELL_DATA_MAX:
                raise ValueError('invalid SHELL_DATA length')
            if self.on_shell_data is not None:
                return partial(self.on_shell_data, body[1:])
        elif kind == TYPE_EVENT and field == Event.SHELL_CLOSED:
            if len(body) != 1:
                raise ValueError('unexpected SHELL_CLOSED payload')
            return self.on_shell_closed
        elif kind == TYPE_RESPONSE:
            result = Result(field)
            if self._pending is None or self._pending[0] != body[1] or self._reply is not None:
                return
            _, opcode, args = self._pending
            reply = decode_response(opcode, args, result, body[2:])
            if isinstance(reply, Config):
                self.config = reply
                reply = None
            else:
                self._update_state(opcode, args, result, reply)
            self._reply = result, reply
        else:
            raise ValueError('unexpected packet')
        return None

    def _update_state(self, opcode: Opcode, args: bytes, result: Result,
                      reply: CalibrationReply) -> None:
        # A report means the device ran the job and stopped acquisition,
        # even if calibration failed. A generic rejection changes nothing.
        if result != Result.OK and not isinstance(reply, (CalibrationResult, SelfCalibrationResult)):
            return
        if opcode in (Opcode.CALIBRATE, Opcode.SELF_CAL, Opcode.MANAGE_CAL):
            if result == Result.OK:
                self.calibrations.clear()
            if result == Result.OK or opcode == Opcode.SELF_CAL:
                self.self_calibrations.clear()
        elif opcode == Opcode.CLEAR_SELF_CAL:
            self.self_calibrations.pop(args[0], None)
        elif opcode not in (Opcode.START, Opcode.STOP):
            return
        if self.config is not None:
            self.config = replace(self.config, running=opcode == Opcode.START)

    def _accept_data(self, body: bytes) -> Callable[[], None] | None:
        frame = parse_data(body)
        config = self.config
        if config is None or frame.config_generation != config.generation:
            self.unknown_generation_frames += 1
        elif frame.voltage == config.raw:
            raise ValueError('DATA voltage flag disagrees with configuration RAW mode')
        self.stats.add(frame)
        for channel, _ in frame.records:
            self.channel_counts[channel] += 1
        if self.on_measurements is None:
            return partial(self.on_data, frame) if self.on_data is not None else None

        records = self._measurements.decode(frame, config, time.time_ns())

        def notify() -> None:
            if self.on_data is not None:
                self.on_data(frame)
            if self.on_measurements is not None:
                self.on_measurements(records)

        return notify

    def _command(self, opcode: Opcode, args: bytes = b'', *,
                 on_wait: Callable[[float, int], None] | None = None) -> CalibrationReply:
        if self._pending is not None:
            raise RuntimeError('command already in progress')
        request_id = self._id
        self._id = (request_id + 1) & 0xff
        frame = bytes((FLAG,)) + encode_frame(bytes((TYPE_COMMAND | opcode, request_id)) + args)
        self._pending = (request_id, opcode, args)
        self._reply = None
        mutating_calibration = opcode in (Opcode.CALIBRATE, Opcode.MANAGE_CAL,
                                         Opcode.SELF_CAL, Opcode.CLEAR_SELF_CAL)
        response_timeout = (6.0 if opcode == Opcode.CALIBRATE else 0.5)
        if opcode == Opcode.SELF_CAL:
            requested_mhz = int.from_bytes(args[1:5], 'little')
            # Allow slow targets without a host-side list of device rates.
            response_timeout = max(90.0, 60.0 + 20_480_000 / max(requested_mhz, 50_000))
        try:
            started = time.monotonic()
            next_notice = started + 15
            for attempt in range(1, 4):
                if self.port.write(frame) != len(frame):
                    raise OSError('short command write')
                sent = time.monotonic()
                deadline = sent + response_timeout
                if on_wait is not None and attempt > 1:
                    on_wait(sent - started, attempt)
                    next_notice = sent + 15
                while self._reply is None:
                    now = time.monotonic()
                    remaining = deadline - now
                    if remaining <= 0:
                        break
                    if on_wait is not None and now >= next_notice:
                        on_wait(now - started, attempt)
                        next_notice = now + 15
                    self.poll(min(0.02, remaining))
                if self._reply is not None:
                    result, calibration = self._reply
                    if result != Result.OK:
                        raise DeviceError(opcode, result, calibration)
                    return calibration
            detail = '; save status unknown' if mutating_calibration else ''
            if opcode == Opcode.SHELL_INPUT:
                detail = '; input acceptance unknown; do not resend with a new request ID'
            raise TimeoutError(f'no response to {opcode.name}{detail}')
        finally:
            if mutating_calibration and self._reply is None:
                # A timeout, transport error or interrupt leaves the save unconfirmed.
                self.calibrations.clear()
                self.self_calibrations.clear()
            self._pending = None

    def get_config(self) -> Config:
        self._command(Opcode.GET_CONFIG)
        assert self.config is not None
        return self.config

    def set_config(self, values: dict[Parameter, int]) -> Config:
        """Set desired values; firmware fills omitted settings from defaults, not current state."""
        self._command(Opcode.SET_CONFIG, set_arguments(values))
        assert self.config is not None
        if Parameter.RAW in values and self.config.raw != bool(values[Parameter.RAW]):
            raise ValueError('device did not apply requested RAW mode')
        return self.config

    def start(self) -> None:
        self.get_config()
        self._measurements = MeasurementDecoder()
        self._command(Opcode.START)

    def stop(self) -> None:
        """Stop conversions and put the ADC in standby."""
        self._command(Opcode.STOP)

    def pause_data(self) -> None:
        """Stop DATA after the in-flight frame; keep ADC conversions running."""
        self._command(Opcode.PAUSE_DATA)

    def open_shell(self) -> None:
        """Open the one remote shell. Install callbacks before calling this method.

        Callbacks run inside poll (including during commands). They must return
        promptly and must not call commands on this Session.
        """
        self._command(Opcode.SHELL_OPEN)

    def send_shell_input(self, data: bytes) -> None:
        """Send 1..25 bytes as one command, returning only on full acceptance.

        BUSY guarantees no bytes were accepted. After a timeout, acceptance is
        unknown; do not call again with the same bytes using a new request ID.
        """
        if not 1 <= len(data) <= SHELL_INPUT_MAX:
            raise ValueError('SHELL_INPUT requires 1 to 25 bytes')
        self._command(Opcode.SHELL_INPUT, data)

    def close_shell(self) -> None:
        """Close the remote shell; safe to call when it is already closed."""
        self._command(Opcode.SHELL_CLOSE)

    def get_calibration(self, channel: int, gain: int) -> Calibration:
        """Read base and the channel's eight slots, caching points sorted by ADC code.

        Fails explicitly on firmware without GET_CAL_POINT; no empty-curve fallback.
        Gain is 0=x1, 1=x0.1, 2=x10. Call while idle for a consistent snapshot.
        """
        args = get_calibration_arguments(channel, gain)
        self.calibrations.pop((channel, gain), None)
        result = self._command(Opcode.GET_CALIBRATION, args)
        assert isinstance(result, Calibration)
        result = replace(result, points=self.get_calibration_points(channel, gain))
        self.calibrations[channel, gain] = result
        return result

    def get_calibration_point(self, channel: int, gain: int,
                              slot: int) -> CalibrationPoint | None:
        """Read one slot of this channel, returning None if empty or for another gain."""
        args = get_cal_point_arguments(channel, gain, slot)
        if self.supports_calibration_points is False:
            raise CalibrationCapabilityError('device does not support GET_CAL_POINT (multipoint calibration)')
        try:
            result = self._command(Opcode.GET_CAL_POINT, args)
        except DeviceError as exc:
            if exc.result == Result.INVALID and self.supports_calibration_points is None:
                self.supports_calibration_points = False
                raise CalibrationCapabilityError(
                    'device does not support GET_CAL_POINT (multipoint calibration)') from exc
            raise
        self.supports_calibration_points = True
        assert result is None or isinstance(result, CalibrationPoint)
        return result

    def get_calibration_points(self, channel: int, gain: int) -> tuple[CalibrationPoint, ...]:
        """List occupied slots for this channel/gain in ADC code order."""
        get_calibration_arguments(channel, gain)
        points = []
        for slot in range(MAX_CALIBRATION_POINTS):
            point = self.get_calibration_point(channel, gain, slot)
            if point is not None:
                points.append(point)
        return tuple(sorted(points, key=lambda point: point.code))

    def require_channel_calibration_slots(self, channel: int) -> None:
        """Before a bulk rewrite, reject firmware using the old shared slots."""
        self.get_calibration_point(channel, 0, 0)
        try:
            self._command(Opcode.GET_CAL_POINT, bytes((channel, 0, MAX_CALIBRATION_POINTS)))
        except DeviceError as exc:
            if exc.result == Result.INVALID:
                return
            raise
        raise CalibrationCapabilityError('update DVM firmware to use independent calibration slots')

    def delete_calibration_point(self, channel: int, gain: int, slot: int) -> None:
        """Delete one slot for the selected channel/gain."""
        self._command(Opcode.MANAGE_CAL,
                      manage_cal_arguments(channel, gain, CalibrationAction.DELETE, slot))

    def clear_calibration(self, channel: int, gain: int = 255, *, inl_only: bool = False) -> None:
        """Clear user calibration, or only INL points; gain 255 selects all gains."""
        if type(inl_only) is not bool:
            raise ValueError('inl_only must be a boolean')
        self._command(Opcode.MANAGE_CAL,
                      manage_cal_arguments(channel, gain, CalibrationAction.CLEAR, int(inl_only)))

    def calibrate(self, channel: int, reference_uv: int, gain: int = 255) -> CalibrationResult:
        """Calibrate channel 0 or 1 using the actual reference in microvolts.

        Nonzero points require this channel's saved zero calibration. Interior
        points also require a valid base pair. Gain 255 preserves the legacy
        automatic 5-byte request; gains 0/1/2 add an explicit sixth byte.
        """
        result = self._command(Opcode.CALIBRATE, calibrate_arguments(channel, reference_uv, gain))
        assert isinstance(result, CalibrationResult)
        return result

    def _self_cal_command(self, opcode: Opcode, args: bytes, *,
                          on_wait: Callable[[float, int], None] | None = None):
        if self.supports_self_calibration is False:
            raise CalibrationCapabilityError('device does not support self-calibration')
        try:
            result = self._command(opcode, args, on_wait=on_wait)
        except DeviceError as exc:
            if (exc.result == Result.INVALID and exc.calibration is None
                    and self.supports_self_calibration is None):
                self.supports_self_calibration = False
                raise CalibrationCapabilityError('device does not support self-calibration') from exc
            raise
        self.supports_self_calibration = True
        return result

    def _get_self_rate(self, index: int) -> tuple[int, int, int]:
        if self.supports_self_rates is False:
            raise CalibrationCapabilityError('device does not support GET_SELF_RATES')
        try:
            reply = self._command(Opcode.GET_SELF_RATES, bytes((index,)))
        except DeviceError as exc:
            if exc.result == Result.INVALID and index == 0 and self.supports_self_rates is None:
                self.supports_self_rates = False
                raise CalibrationCapabilityError('device does not support GET_SELF_RATES') from exc
            raise
        self.supports_self_rates = True
        return reply

    def get_self_rates(self) -> tuple[tuple[int, int], ...]:
        """Read device-provided (request_mhz, actual_mhz) pairs without changing acquisition.

        The first reply supplies the count; later replies must agree. Requests
        and actual rates may differ. Discovery is separate from self-calibration
        support, and never falls back to a host-side rate list.
        """
        rates = []
        actual_rates = set()
        count = 1
        while len(rates) < count:
            reply_count, request_mhz, actual_mhz = self._get_self_rate(len(rates))
            if rates and reply_count != count:
                raise ValueError('inconsistent GET_SELF_RATES count')
            if actual_mhz in actual_rates:
                raise ValueError('duplicate GET_SELF_RATES actual rate')
            count = reply_count
            actual_rates.add(actual_mhz)
            rates.append((request_mhz, actual_mhz))
        return tuple(rates)

    def selfcal(self, channel: int, rate_mhz: int, *,
                on_wait: Callable[[float, int], None] | None = None) -> SelfCalibrationResult:
        """Save ten device-side DAC points at fixed x1; wait at least 90 seconds per attempt.

        Requires this channel's valid low-speed x1 table. Retries reuse the
        request ID so firmware can replay a reply without repeating the save.
        Acquisition stays stopped; DATA correction remains entirely device-side.
        Optional on_wait(elapsed_seconds, attempt) runs every 15 seconds and
        on retry; it reports host-side waiting, not device point progress.
        """
        args = selfcal_arguments(channel, rate_mhz)
        self._require_self_banks(channel)
        result = self._self_cal_command(Opcode.SELF_CAL, args, on_wait=on_wait)
        assert isinstance(result, SelfCalibrationResult)
        return result

    def get_self_calibration(self, channel: int, rate_mhz: int = 0) -> SelfCalibration:
        """Read metadata and all saved Q points, including an invalidated curve.

        An absent table returns valid=False and no points, not an unsupported
        capability error. Read while idle for a consistent snapshot.
        """
        args = get_self_cal_arguments(channel, rate_mhz=rate_mhz)
        if not rate_mhz:
            self.self_calibrations.pop(channel, None)
        metadata, count = self._self_cal_command(Opcode.GET_SELF_CAL, args)
        if rate_mhz and metadata.rate_mhz not in (0, rate_mhz):
            raise ValueError('GET_SELF_CAL returned a different actual rate')
        points = tuple(self._self_cal_command(Opcode.GET_SELF_CAL,
                                             get_self_cal_arguments(channel, slot, rate_mhz))
                       for slot in range(count))
        result = replace(metadata, points=points)
        if not rate_mhz:
            self.self_calibrations[channel] = result
        return result

    def _require_self_banks(self, channel: int) -> None:
        if self.supports_self_banks is None:
            try:
                # Explicit zero selects the active rate without modifying it.
                self._command(Opcode.GET_SELF_CAL, bytes((channel, 255)) + bytes(4))
            except DeviceError as exc:
                if exc.result != Result.INVALID:
                    raise
                self.supports_self_banks = False
            else:
                self.supports_self_banks = True
        if not self.supports_self_banks:
            raise CalibrationCapabilityError('device does not support multi-rate self-calibration')

    def list_self_calibrations(self, channel: int) -> tuple[tuple[int, SelfCalibration], ...]:
        get_self_cal_arguments(channel)
        self._require_self_banks(channel)
        return tuple((actual, self.get_self_calibration(channel, actual))
                     for _, actual in self.get_self_rates())

    def clear_self_calibration(self, channel: int, rate_mhz: int = 0) -> None:
        """Clear one exact rate, or all self tables on this channel when rate is zero."""
        get_self_cal_arguments(channel, rate_mhz=rate_mhz)
        args = bytes((channel,)) + (struct.pack('<I', rate_mhz) if rate_mhz else b'')
        self._self_cal_command(Opcode.CLEAR_SELF_CAL, args)
