"""Command arguments and results for the DVM UART protocol."""

import struct
from bisect import bisect_right
from dataclasses import dataclass, field
from enum import IntEnum


class Opcode(IntEnum):
    GET_CONFIG = 1
    SET_CONFIG = 2
    START = 3
    STOP = 4
    CALIBRATE = 5
    GET_CALIBRATION = 6
    GET_CAL_POINT = 7
    MANAGE_CAL = 8
    SELF_CAL = 9
    GET_SELF_CAL = 10
    CLEAR_SELF_CAL = 11
    GET_SELF_RATES = 12
    PAUSE_DATA = 13
    SHELL_OPEN = 14
    SHELL_INPUT = 15
    SHELL_CLOSE = 16


class CalibrationAction(IntEnum):
    DELETE = 1
    CLEAR = 2


class Event(IntEnum):
    STATE_CHANGED = 1
    SHELL_DATA = 2
    SHELL_CLOSED = 3


SHELL_INPUT_MAX = 25
SHELL_DATA_MAX = 64


class Result(IntEnum):
    OK = 0
    INVALID = 1
    BUSY = 2
    FAILED = 3


class CalibrationReason(IntEnum):
    NONE = 0
    INVALID_REFERENCE = 1
    ZERO_REQUIRED = 2
    INVALID_ADC_SAMPLES = 3
    UNSTABLE = 4
    INPUT_MISMATCH = 5
    STORAGE_FAILURE = 6
    INVALID_RANGE_OR_COEFFICIENTS = 7
    LIMITS_UNAVAILABLE = 8


class Parameter(IntEnum):
    CHANNELS = 1
    RATE_MHZ = 2
    CH0_GAIN = 3
    CH1_GAIN = 4
    CH0_AUTO_GAIN = 5
    CH1_AUTO_GAIN = 6
    AUTO_ZERO = 7
    PRE_CHARGE = 8
    DAC_CODE = 10
    RAW = 11


_CONFIG = struct.Struct('<BBBBHII')
_CALIBRATION = struct.Struct('<BiiB')
MAX_REFERENCE_UV = 10_000_000
MAX_CALIBRATION_POINTS = 8  # Per physical channel, across all gains.
SELF_CALIBRATION_POINTS = 10
_SELF_CALIBRATION_METADATA = struct.Struct('<IIBB4s')


def selfcal_arguments(channel: int, rate_mhz: int) -> bytes:
    get_calibration_arguments(channel, 0)
    if type(rate_mhz) is not int or not 0 < rate_mhz <= 0xffffffff:
        raise ValueError('self-calibration rate must be positive integer millihertz')
    return struct.pack('<BI', channel, rate_mhz)


def get_self_cal_arguments(channel: int, slot: int = 255, rate_mhz: int = 0) -> bytes:
    get_calibration_arguments(channel, 0)
    if type(slot) is not int or (slot != 255 and not 0 <= slot < SELF_CALIBRATION_POINTS):
        raise ValueError('self-calibration slot must be 0 to 9 or 255 (metadata)')
    if type(rate_mhz) is not int or not 0 <= rate_mhz <= 0xffffffff:
        raise ValueError('expected an actual rate in integer millihertz')
    return bytes((channel, slot)) + (struct.pack('<I', rate_mhz) if rate_mhz else b'')


@dataclass(frozen=True, slots=True)
class SelfCalibrationResult:
    reason: CalibrationReason
    rate_mhz: int
    channel: int

    @classmethod
    def decode(cls, body: bytes, channel: int) -> 'SelfCalibrationResult':
        if len(body) != 6:
            raise ValueError('invalid SELF_CAL result length')
        reason, rate, reported_channel = struct.unpack('<BIB', body)
        if reported_channel != channel or (reason == 0 and not 50_000 < rate <= 12_500_000):
            raise ValueError('invalid SELF_CAL result channel or rate')
        return cls(CalibrationReason(reason), rate, channel)


@dataclass(frozen=True, slots=True)
class SelfCalibration:
    """Device-side x1 correction curve; points are integer (highQ, lowQ) pairs."""

    channel: int
    rate_mhz: int
    fp: int
    valid: bool
    points: tuple[tuple[int, int], ...] = ()

    def __post_init__(self) -> None:
        get_calibration_arguments(self.channel, 0)
        if type(self.rate_mhz) is not int or not 0 <= self.rate_mhz <= 0xffffffff:
            raise ValueError('invalid GET_SELF_CAL rate')
        if type(self.fp) is not int or not 0 <= self.fp <= 0xffffffff:
            raise ValueError('invalid GET_SELF_CAL fingerprint')
        if type(self.valid) is not bool or (self.valid and self.rate_mhz == 0):
            raise ValueError('invalid GET_SELF_CAL validity')
        if len(self.points) not in (0, SELF_CALIBRATION_POINTS):
            raise ValueError('invalid GET_SELF_CAL point count')
        for point in self.points:
            if len(point) != 2 or any(type(q) is not int or not 0 <= q <= 0xffffffff for q in point):
                raise ValueError('invalid GET_SELF_CAL Q point')

    @classmethod
    def decode_metadata(cls, body: bytes, channel: int) -> tuple['SelfCalibration', int]:
        if len(body) != _SELF_CALIBRATION_METADATA.size:
            raise ValueError('invalid GET_SELF_CAL metadata length')
        rate_mhz, fp, valid, count, reserved = _SELF_CALIBRATION_METADATA.unpack(body)
        if (valid not in (0, 1) or count not in (0, SELF_CALIBRATION_POINTS)
                or (valid and count != SELF_CALIBRATION_POINTS) or reserved != bytes(4)
                or (count == 0 and (rate_mhz != 0 or fp != 0)) or (count and rate_mhz == 0)):
            raise ValueError('invalid GET_SELF_CAL metadata')
        return cls(channel, rate_mhz, fp, bool(valid)), count


def get_calibration_arguments(channel: int, gain: int) -> bytes:
    if not isinstance(channel, int) or isinstance(channel, bool) or channel not in (0, 1):
        raise ValueError('calibration channel must be 0 or 1')
    if not isinstance(gain, int) or isinstance(gain, bool) or gain not in (0, 1, 2):
        raise ValueError('calibration gain must be 0 (x1), 1 (x0.1) or 2 (x10)')
    return bytes((channel, gain))


def get_cal_point_arguments(channel: int, gain: int, slot: int) -> bytes:
    args = get_calibration_arguments(channel, gain)
    if type(slot) is not int or not 0 <= slot < MAX_CALIBRATION_POINTS:
        raise ValueError(f'calibration slot must be 0 to {MAX_CALIBRATION_POINTS - 1}')
    return args + bytes((slot,))


def manage_cal_arguments(channel: int, gain: int, action: int, value: int) -> bytes:
    # Gain 255 selects all gains for CLEAR only.
    get_calibration_arguments(channel, 0 if gain == 255 and type(gain) is int else gain)
    if type(action) not in (int, CalibrationAction) or action not in (1, 2):
        raise ValueError('calibration action must be DELETE (1) or CLEAR (2)')
    if action == CalibrationAction.DELETE:
        get_cal_point_arguments(channel, gain, value)
    elif type(value) is not int or value not in (0, 1):
        raise ValueError('calibration clear value must be 0 (all user data) or 1 (INL only)')
    return bytes((channel, gain, action, value))


@dataclass(frozen=True, slots=True)
class CalibrationPoint:
    """One occupied slot of this channel; uv is integer microvolts."""

    slot: int
    code: int
    uv: int
    channel: int
    gain: int

    def __post_init__(self) -> None:
        get_cal_point_arguments(self.channel, self.gain, self.slot)
        if type(self.code) is not int or not 1 <= self.code <= 0xfffffe:
            raise ValueError('invalid GET_CAL_POINT ADC code')
        if type(self.uv) is not int or not 1 <= self.uv <= MAX_REFERENCE_UV:
            raise ValueError('invalid GET_CAL_POINT voltage')

    @classmethod
    def decode(cls, body: bytes, channel: int, gain: int,
               slot: int) -> 'CalibrationPoint | None':
        get_cal_point_arguments(channel, gain, slot)
        if len(body) != 8:
            raise ValueError('invalid GET_CAL_POINT response length')
        uv = int.from_bytes(body[3:7], 'little')
        if uv == 0:
            return None
        if body[7] != channel | (gain << 1):
            raise ValueError('unexpected GET_CAL_POINT context')
        return cls(slot, int.from_bytes(body[:3], 'little'), uv, channel, gain)


@dataclass(frozen=True, slots=True)
class Calibration:
    """External base pair and optional INL points in the default ADC code domain.

    Without valid gain data, zero_code is the pending external zero, applied
    with the default scale once zero_ready selects the default ADC code domain.
    With valid gain data it is the active zero paired with reference_code.
    az_code is the device's drift baseline, not another SDK offset to subtract.
    """

    channel: int
    gain: int
    flags: int
    zero_code: int
    reference_code: int
    reference_uv: int
    az_code: int
    points: tuple[CalibrationPoint, ...] = ()
    _anchor_codes: tuple[int, ...] = field(init=False, repr=False, compare=False)
    _anchor_uv: tuple[int, ...] = field(init=False, repr=False, compare=False)

    def __post_init__(self) -> None:
        get_calibration_arguments(self.channel, self.gain)
        if self.flags & ~3 or (self.valid and not self.zero_ready):
            raise ValueError('invalid GET_CALIBRATION flags')
        if self.zero_ready and not 1 <= self.zero_code <= 0xfffffe:
            raise ValueError('invalid GET_CALIBRATION zero code')
        if not self.zero_ready and self.zero_code != 0:
            raise ValueError('invalid GET_CALIBRATION zero code')
        if self.valid:
            if not (self.zero_code < self.reference_code <= 0xfffffe
                    and 1 <= self.az_code <= 0xfffffe):
                raise ValueError('invalid GET_CALIBRATION ADC codes')
            nominal_uv = (2_000_000, 10_000_000, 200_000)[self.gain]
            if not (nominal_uv * 9 // 10 <= self.reference_uv <= nominal_uv * 11 // 10
                    and self.reference_uv <= MAX_REFERENCE_UV):
                raise ValueError('invalid GET_CALIBRATION reference voltage')
        elif self.reference_code != 0 or self.reference_uv != 0 or self.az_code != 0:
            raise ValueError('unexpected GET_CALIBRATION inactive gain data')
        points = tuple(sorted(self.points, key=lambda point: point.code))
        if len(points) > MAX_CALIBRATION_POINTS or len({p.slot for p in points}) != len(points):
            raise ValueError('invalid calibration point slots')
        previous_code, previous_uv = self.zero_code, 0
        for point in points:
            if (not self.valid or (point.channel, point.gain) != (self.channel, self.gain)
                    or not previous_code < point.code < self.reference_code
                    or not previous_uv < point.uv < self.reference_uv):
                raise ValueError('calibration points must be ordered inside the active base pair')
            previous_code, previous_uv = point.code, point.uv
        object.__setattr__(self, 'points', points)
        object.__setattr__(self, '_anchor_codes',
                           (self.zero_code, *(p.code for p in points), self.reference_code))
        object.__setattr__(self, '_anchor_uv', (0, *(p.uv for p in points), self.reference_uv))

    def voltage_at(self, code: int) -> float:
        """Interpolate inside the base pair; outside, use only the base slope."""
        if not self.valid:
            raise ValueError('calibration has no valid base pair')
        if not self.points or code <= self.zero_code or code >= self.reference_code:
            return (self.reference_uv / 1_000_000 * (code - self.zero_code)
                    / (self.reference_code - self.zero_code))
        index = bisect_right(self._anchor_codes, code) - 1
        low_code, high_code = self._anchor_codes[index], self._anchor_codes[index + 1]
        low_uv, high_uv = self._anchor_uv[index], self._anchor_uv[index + 1]
        return (low_uv + (code - low_code) * (high_uv - low_uv)
                / (high_code - low_code)) / 1_000_000

    @property
    def zero_ready(self) -> bool:
        return bool(self.flags & 1)

    @property
    def valid(self) -> bool:
        return bool(self.flags & 2)

    @classmethod
    def decode(cls, body: bytes, channel: int, gain: int) -> 'Calibration':
        if len(body) != 14:
            raise ValueError('invalid GET_CALIBRATION response length')
        return cls(channel, gain, body[0], int.from_bytes(body[1:4], 'little'),
                   int.from_bytes(body[4:7], 'little'), int.from_bytes(body[7:11], 'little'),
                   int.from_bytes(body[11:14], 'little'))


@dataclass(frozen=True, slots=True)
class CalibrationResult:
    """Coarse raw ADC codes and the channels/gain associated with the reported reason."""

    reason: CalibrationReason
    ch0_raw_code: int | None
    ch1_raw_code: int | None
    failed_channel_mask: int = 0
    gain: int | None = None

    @property
    def failed_channels(self) -> tuple[int, ...]:
        """Channels matching reason, not necessarily every channel that failed."""
        return tuple(ch for ch in (0, 1) if self.failed_channel_mask & (1 << ch))

    @classmethod
    def decode(cls, body: bytes) -> 'CalibrationResult':
        if len(body) != _CALIBRATION.size:
            raise ValueError('invalid CALIBRATE response length')
        reason, ch0, ch1, context = _CALIBRATION.unpack(body)
        mask = context & 3
        gain = ((context >> 2) & 3) if mask else None
        if gain == 3:
            raise ValueError('invalid CALIBRATE gain')
        codes = [None if code == -(1 << 31) else code for code in (ch0, ch1)]
        if any(code is not None and not 0 <= code <= 0xffffff for code in codes):
            raise ValueError('invalid CALIBRATE raw ADC code')
        return cls(CalibrationReason(reason), *codes, mask, gain)


@dataclass(frozen=True, slots=True)
class Config:
    generation: int
    channels: int
    running: bool
    ch0_auto_gain: bool
    ch1_auto_gain: bool
    auto_zero: bool
    pre_charge: bool
    ch0_gain: int
    ch1_gain: int
    dac_code: int
    rate_mhz: int
    period_ns: int
    raw: bool = False

    @classmethod
    def decode(cls, body: bytes) -> 'Config':
        if len(body) != _CONFIG.size:
            raise ValueError('invalid configuration length')
        generation, flags, modes, dac, channels, rate, period = _CONFIG.unpack(body)
        gain0, gain1 = modes & 3, (modes >> 2) & 3
        if (not channels or channels >= (1 << 12) or modes & 0xf0
                or gain0 == 3 or gain1 == 3 or not rate or not period):
            raise ValueError('invalid effective configuration')
        return cls(generation, channels, *(bool(flags & (1 << bit)) for bit in range(2, 7)),
                   gain0, gain1, dac, rate, period, bool(flags & 0x80))

    @property
    def scan_channels(self) -> tuple[int, ...]:
        mask = self.channels
        if self.auto_zero:
            mask |= (self.channels & 3) << 2
        if self.pre_charge and self.auto_zero:
            mask |= (self.channels & 3) << 4
        return tuple(ch for ch in range(12) if mask & (1 << ch))


def set_arguments(values: dict[Parameter, int]) -> bytes:
    """Encode a nonempty atomic update. Each parameter appears at most once."""
    if not values:
        raise ValueError('no parameters to set')
    out = bytearray()
    for parameter, value in values.items():
        parameter = Parameter(parameter)
        if parameter == Parameter.RAW and type(value) not in (int, bool):
            raise ValueError('RAW must be a boolean or integer 0/1')
        if not isinstance(value, int):
            raise ValueError(f'{parameter.name} must be an integer')
        if parameter == Parameter.RATE_MHZ:
            low, high, size = 1, 0xffffffff, 4
        elif parameter == Parameter.CHANNELS:
            low, high, size = 1, (1 << 12) - 1, 2
        elif parameter in (Parameter.CH0_GAIN, Parameter.CH1_GAIN):
            low, high, size = 0, 2, 1
        elif parameter == Parameter.DAC_CODE:
            low, high, size = 0, 255, 1
        else:
            low, high, size = 0, 1, 1
        if not low <= value <= high:
            raise ValueError(f'invalid value for {parameter.name}: {value}')
        out.append(parameter)
        out.extend(value.to_bytes(size, 'little'))
    return bytes(out)


def calibrate_arguments(channel: int, reference_uv: int, gain: int = 255) -> bytes:
    if not isinstance(channel, int) or isinstance(channel, bool) or channel not in (0, 1):
        raise ValueError('calibration channel must be 0 or 1')
    if not isinstance(reference_uv, int) or isinstance(reference_uv, bool):
        raise ValueError('actual reference must be an integer in microvolts')
    if not 0 <= reference_uv <= MAX_REFERENCE_UV:
        raise ValueError('actual reference must be between 0 and 10000000 microvolts')
    get_calibration_arguments(channel, 0 if type(gain) is int and gain == 255 else gain)
    args = struct.pack('<BI', channel, reference_uv)
    return args if gain == 255 else args + bytes((gain,))


CalibrationReply = (CalibrationResult | SelfCalibrationResult | Calibration | CalibrationPoint
                    | tuple[SelfCalibration, int] | tuple[int, int] | tuple[int, int, int] | None)


def decode_response(opcode: Opcode, args: bytes, result: Result, payload: bytes) -> Config | CalibrationReply:
    """Validate a matched reply before the session changes any cached state."""
    if result != Result.OK and not payload:
        return None  # Generic rejection, e.g. BUSY before a job starts.
    if opcode in (Opcode.CALIBRATE, Opcode.SELF_CAL):
        report = (SelfCalibrationResult.decode(payload, args[0]) if opcode == Opcode.SELF_CAL
                  else CalibrationResult.decode(payload))
        if (result == Result.OK) != (report.reason == CalibrationReason.NONE):
            raise ValueError(f'inconsistent {opcode.name} status and reason')
        return report
    if result != Result.OK:
        raise ValueError('unexpected RESPONSE payload')
    if opcode in (Opcode.GET_CONFIG, Opcode.SET_CONFIG):
        return Config.decode(payload)
    if opcode == Opcode.GET_CALIBRATION:
        return Calibration.decode(payload, *args)
    if opcode == Opcode.GET_CAL_POINT:
        channel, gain, slot = args
        if slot < MAX_CALIBRATION_POINTS:
            return CalibrationPoint.decode(payload, channel, gain, slot)
        # Legacy firmware may accept the out-of-range slot capability probe.
        if len(payload) != 8:
            raise ValueError('invalid GET_CAL_POINT response length')
        return None
    if opcode == Opcode.GET_SELF_CAL:
        channel, slot = args[:2]
        if slot == 255:
            return SelfCalibration.decode_metadata(payload, channel)
        if len(payload) != 8:
            raise ValueError('invalid GET_SELF_CAL point length')
        return struct.unpack('<II', payload)
    if opcode == Opcode.GET_SELF_RATES:
        if len(payload) != 9:
            raise ValueError('invalid GET_SELF_RATES length')
        rates = struct.unpack('<BII', payload)
        if not all(rates):
            raise ValueError('invalid GET_SELF_RATES count or rate')
        return rates
    if payload:
        raise ValueError('unexpected RESPONSE payload')
    return None
