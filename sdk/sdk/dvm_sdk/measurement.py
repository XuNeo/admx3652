"""Application measurements, independent of the UART frame envelope."""

from dataclasses import dataclass
from collections.abc import Mapping

from .control import Calibration, Config
from .wire import DataFrame


DEFAULT_REFERENCE_V = 2.34410646
FRONTEND_GAIN = (1.0, 0.1, 10.0)

# Initial corrections for this board, channel-major and x1/x0.1/x10 order.
# Unmeasured channel/ranges retain unit gain and zero offset correction.
# CH0, 2.000009 V, AZ off, 49.96 SPS, 420 settled samples per range:
# mean ADC codes x1=15545868.94047619, x0.1=9104342.045238094.
# These are initial one-point scale trims, not a zero/INL calibration.
DEFAULT_GAIN_CORRECTION = ((0.9999946291378461, 0.9999835200564443, 1.0),
                          (1.0, 1.0, 1.0))


def code_to_voltage(code: int, channel: int, config: Config,
                    calibrations: Mapping[tuple[int, int], Calibration] | None = None) -> float:
    """Legacy offline conversion only; never apply to current voltage or RAW DATA."""
    gain = config.ch1_gain if channel & 1 else config.ch0_gain
    zero_code = 0x800000
    if channel < 2 and calibrations is not None:
        calibration = calibrations.get((channel, gain))
        if calibration is not None and calibration.valid:
            # DATA already has device AZ drift compensation relative to az_code.
            # This slope includes the frontend gain; do not apply either trim again.
            return calibration.voltage_at(code)
        if calibration is not None and calibration.zero_ready:
            # Zero-only external DATA is also in the default ADC code domain.
            zero_code = calibration.zero_code
    voltage = (code - zero_code) * DEFAULT_REFERENCE_V / 0x800000 / FRONTEND_GAIN[gain]
    if channel < 2:
        voltage *= DEFAULT_GAIN_CORRECTION[channel][gain]
    return voltage


@dataclass(frozen=True, slots=True)
class Measurement:
    segment: int
    time_ns: int | None
    host_received_ns: int
    channel: int
    adc_code: int | None
    voltage_v: float | None
    gain: int | None
    auto_zero: bool | None
    gap_before: bool


class MeasurementDecoder:
    """Reconstruct relative time only within a continuous, known scan.

    There is no ADC timestamp on the wire. Each segment starts at zero at
    its first observed sample; host_received_ns is reception, not acquisition.
    Voltage DATA is already fully calibrated by the device, in units of 2**-26 V.
    RAW DATA is the ADC register reading before calibration/AZ, not a voltage.
    """

    def __init__(self) -> None:
        self.segment = -1
        self._config: Config | None = None
        self._next_sequence: int | None = None
        self._position = 0
        self._previous_channel: int | None = None

    def decode(self, frame: DataFrame, config: Config | None,
               host_received_ns: int) -> tuple[Measurement, ...]:
        if config is not None and config.generation != frame.config_generation:
            config = None
        if config is not None and frame.voltage == config.raw:
            raise ValueError('DATA voltage flag disagrees with configuration RAW mode')
        channels = config.scan_channels if config is not None else ()
        if any(ch not in channels for ch, _ in frame.records):
            config = None
            channels = ()

        gap = frame.gap_before or (self._next_sequence is not None and
                                  frame.first_sequence != self._next_sequence)
        new_segment = self.segment < 0 or gap or config != self._config
        if new_segment:
            self.segment += 1
            self._position = 0
            self._previous_channel = None
        self._config = config
        records = []
        for index, (channel, code) in enumerate(frame.records):
            record_gap = gap and index == 0
            if channels and self._previous_channel is not None:
                expected = channels[(channels.index(self._previous_channel) + 1) % len(channels)]
                if channel != expected:
                    self.segment += 1
                    self._position = 0
                    record_gap = True
            time_ns = None
            if config is not None:
                # period_ns is for the same channel, including AZ/PC slots.
                time_ns = self._position * config.period_ns // len(channels)
            records.append(Measurement(
                segment=self.segment, time_ns=time_ns,
                host_received_ns=host_received_ns, channel=channel,
                adc_code=None if frame.voltage else code,
                voltage_v=code / (1 << 26) if frame.voltage else None,
                gain=(config.ch1_gain if channel & 1 else config.ch0_gain)
                if config is not None else None,
                auto_zero=config.auto_zero if config is not None else None,
                gap_before=record_gap,
            ))
            self._position += 1
            self._previous_channel = channel
        self._next_sequence = (frame.first_sequence + frame.sample_count) & 0xffff
        return tuple(records)
