"""Sampling presets for the fixed SINC5 timing used by device/rate.c.

Values are wire millihertz. request_mhz is a canonical input, not the rounded
actual rate: notably 50 SPS selects 49.96 SPS, but requesting 49.96 SPS selects
20 SPS. These presets cover all fifteen ODRs accepted between 5 and 12500 SPS;
they neither restrict arbitrary SDK/CLI requests nor replace device discovery
of the supported self-calibration rates.
"""

from dataclasses import dataclass


@dataclass(frozen=True, slots=True)
class SamplingRate:
    request_mhz: int
    actual_mhz: int


SAMPLING_RATES = (
    SamplingRate(5_000, 5_000),
    SamplingRate(10_000, 10_000),
    SamplingRate(16_667, 16_661),
    SamplingRate(20_000, 20_000),
    SamplingRate(50_000, 49_960),
    SamplingRate(59_920, 59_920),
    SamplingRate(100_000, 100_000),
    SamplingRate(200_000, 200_000),
    SamplingRate(397_500, 397_500),
    SamplingRate(500_000, 500_000),
    SamplingRate(1_000_000, 1_000_000),
    SamplingRate(2_500_000, 2_500_000),
    SamplingRate(5_000_000, 5_000_000),
    SamplingRate(10_000_000, 10_000_000),
    SamplingRate(12_500_000, 12_500_000),
)
