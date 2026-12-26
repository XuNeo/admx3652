#!/usr/bin/env python3
"""Run external calibration or device-side self-calibration on one DVM channel."""

import argparse
import re
import sys
import time
from decimal import Decimal
from pathlib import Path

from dvm_sdk import CalibrationReason, DeviceError, Session
from dvm_sdk.control import MAX_REFERENCE_UV, SELF_CALIBRATION_POINTS, Result


# Firmware gain index, label, nominal span in whole microvolts.
RANGES = ((2, 'x10', 200_000), (0, 'x1', 2_000_000), (1, 'x0.1', 10_000_000))
CURVE_GAIN = 1  # Use the channel's eight middle points for the 10 V range.
INTERIOR_TENTHS = range(1, 9)  # 90% is inside the firmware's base-point window.
TOTAL = 1 + len(RANGES) + len(INTERIOR_TENTHS)
SOURCE_SETTLE_S = 3
SOURCE_TIMEOUT_S = 4
SOURCE_VOLTAGE = re.compile(rb'Real output voltage is:[ \t]*([^\r\n]+)[\r\n]')
SOURCE_RETURN = re.compile(rb'(?m)^ret[ \t]+(0x[0-9a-fA-F]+)')


class SaveUnknown(RuntimeError):
    """A calibration request may still be running or may already be saved."""


def volts(uv):
    return f'{uv // 1_000_000}.{uv % 1_000_000:06d}'


def log(message):
    print(message, file=sys.stderr, flush=True)


def set_reference(port, requested):
    if not 0 <= requested <= MAX_REFERENCE_UV:
        raise ValueError('reference command is outside 0–10 V')
    command = f'setvolt {volts(requested)}\n'.encode('ascii')
    port.reset_input_buffer()
    if port.write(command) != len(command):
        raise OSError('short write to reference source')
    reply = bytearray()
    deadline = time.monotonic() + SOURCE_TIMEOUT_S
    while time.monotonic() < deadline:
        reply.extend(port.read(min(port.in_waiting or 1, 512)))
        if len(reply) > 4096:
            raise ValueError('reference source reply exceeds 4096 bytes')
        match = SOURCE_VOLTAGE.search(reply)
        if not match or b'ush>>' not in reply[match.end():]:
            continue
        ret = SOURCE_RETURN.search(reply, match.end())
        if ret and int(ret[1], 16):
            raise ValueError('reference source rejected setvolt')
        value = match[1].strip()
        if not re.fullmatch(rb'[+-]?(?:[0-9]{1,2}(?:\.[0-9]{1,6})?|\.[0-9]{1,6})', value):
            raise ValueError('reference source must report volts in whole microvolts')
        actual = int(Decimal(value.decode('ascii')) * 1_000_000)
        if not 0 <= actual <= MAX_REFERENCE_UV:
            raise ValueError('reference source reports voltage outside 0–10 V')
        if (requested == 0 and actual != 0) or abs(actual - requested) > requested // 100:
            raise ValueError(f'reference source reports {volts(actual)} V for {volts(requested)} V')
        return actual
    raise TimeoutError(f'no complete setvolt reply for {volts(requested)} V')


def save_point(session, channel, actual, gain):
    try:
        session.calibrate(channel, actual, gain=gain)
    except DeviceError as exc:
        if exc.calibration is not None:
            reason = exc.calibration.reason
            if reason != CalibrationReason.STORAGE_FAILURE:
                raise RuntimeError(f'firmware rejected the point: {reason.name}') from exc
        elif exc.result in (Result.INVALID, Result.BUSY):
            raise RuntimeError(f'firmware rejected the point: {exc.result.name}') from exc
        raise SaveUnknown(f'{exc}; save not confirmed') from exc
    except (OSError, ValueError, KeyboardInterrupt) as exc:
        raise SaveUnknown(f'{exc or "calibration interrupted"}; save not confirmed') from exc


def calibrate(session, source, channel):
    # The old shared-pool firmware also accepts slots 0..7. Probe the first
    # out-of-range slot read-only before zero calibration can clear old points.
    session.require_channel_calibration_slots(channel)

    session.stop()
    saved = 0
    uncertain = False

    def point(requested, gain, label, *, span=0, base=None):
        nonlocal saved
        log(f'[{saved + 1}/{TOTAL}] CH{channel} {label}: set {volts(requested)} V')
        actual = set_reference(source, requested)
        if base is None and span and not span * 9 // 10 <= actual <= span * 11 // 10:
            raise ValueError('reference voltage is outside the firmware base-point window')
        if base is not None and not 0 < actual < min(base, span * 9 // 10):
            raise ValueError('reference voltage is not an interior calibration point')
        log(f'  actual {volts(actual)} V; settling {SOURCE_SETTLE_S:g} s, then calibrating')
        time.sleep(SOURCE_SETTLE_S)
        save_point(session, channel, actual, gain)
        saved += 1
        log('  save acknowledged')
        return actual

    try:
        point(0, 255, 'zero (all ranges)')
        # Keep headroom below the board limit for reference-source trim error.
        bases = {gain: point(min(span, MAX_REFERENCE_UV - 10), gain, f'{label} base', span=span)
                 for gain, label, span in RANGES}
        for gain, label, span in RANGES:
            expected = ()
            if gain == CURVE_GAIN:
                expected = tuple(point(span * fraction // 10, gain, f'{label} interior {fraction}/8',
                                       span=span, base=bases[gain]) for fraction in INTERIOR_TENTHS)
            table = session.get_calibration(channel, gain)
            if (not table.zero_ready or not table.valid or table.reference_uv != bases[gain]
                    or tuple(p.uv for p in table.points) != expected):
                raise RuntimeError(f'CH{channel} {label}: calibration readback does not match the plan')
            log(f'CH{channel} {label}: zero and {volts(table.reference_uv)} V reference verified; '
                f'{len(expected)} intermediate points')
    except SaveUnknown:
        uncertain = True
        raise
    finally:
        if saved < TOTAL:
            log(f'{saved}/{TOTAL} saves acknowledged; earlier saves are not rolled back.')
        if uncertain:
            # Do not move the source while the unconfirmed operation may still
            # be sampling. The operator can zero it after checking the device.
            log('Reference voltage left unchanged: check device status, then return the source to 0 V.')
        else:
            failing = sys.exc_info()[0] is not None
            try:
                set_reference(source, 0)
            except (OSError, ValueError, KeyboardInterrupt) as exc:
                if not failing:
                    raise RuntimeError('calibration verified, but could not confirm reference source returned to 0 V') from exc
                log(f'Warning: could not confirm reference source returned to 0 V: {exc}')


def calibrate_self(session, channel):
    if not session.get_calibration(channel, 0).valid:
        raise RuntimeError(f'CH{channel}: complete x1 external zero and reference calibration first')

    rates = session.get_self_rates()
    session.stop()
    for index, (request, actual) in enumerate(rates, 1):
        label = f'[{index}/{len(rates)}] CH{channel} self {actual / 1000:g} SPS'
        log(f'{label}: starting')

        def waiting(elapsed, attempt):
            log(f'{label}: waiting for device ({elapsed:.0f}s, attempt {attempt}/3)')

        try:
            saved = session.selfcal(channel, request, on_wait=waiting)
        except DeviceError as exc:
            reason = exc.calibration.reason.name if exc.calibration is not None else str(exc)
            raise RuntimeError(f'{label}: {reason}') from exc
        except (OSError, ValueError) as exc:
            raise SaveUnknown(f'{label}: {exc}; save not confirmed') from exc
        except KeyboardInterrupt:
            log(f'{label}: device may still be calibrating; save not confirmed')
            raise

        try:
            if saved.rate_mhz != actual:
                raise ValueError(f'device reported {saved.rate_mhz / 1000:g} SPS')
            table = session.get_self_calibration(channel, actual)
            if not table.valid or len(table.points) != SELF_CALIBRATION_POINTS:
                raise ValueError('invalid or incomplete table')
        except (OSError, ValueError, RuntimeError) as exc:
            raise RuntimeError(f'{label}: save acknowledged, readback failed: {exc}') from exc
        log(f'{label}: saved and verified ({len(table.points)} points)')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
        usage='%(prog)s CHANNEL DVM_PORT REFERENCE_PORT\n'
              '       %(prog)s CHANNEL self DVM_PORT')
    parser.add_argument('channel', choices=('0', '1', 'ch0', 'ch1'))
    parser.add_argument('device_or_mode', metavar='DVM_PORT|self')
    parser.add_argument('port', metavar='REFERENCE_PORT|DVM_PORT')
    args = parser.parse_args(argv)
    self_mode = args.device_or_mode == 'self'
    device = args.port if self_mode else args.device_or_mode
    if not self_mode and Path(device).resolve() == Path(args.port).resolve():
        parser.error('DVM and reference source must be different serial ports')

    channel = int(args.channel[-1])
    mode = 'Self' if self_mode else 'External'
    try:
        with Session.open(device) as session:
            if self_mode:
                calibrate_self(session, channel)
                log(f'CH{channel}: self-calibration verified at all supported rates; DVM stopped')
            else:
                import serial

                log(f'CH{channel}: replacing external calibration on all three ranges')
                with serial.Serial(args.port, 115200, timeout=0.1, write_timeout=0.25, exclusive=True) as source:
                    calibrate(session, source, channel)
                log(f'CH{channel}: base tables and 10 V curve verified; source at 0 V and DVM stopped')
    except KeyboardInterrupt:
        log(f'{mode} calibration interrupted')
        return 130
    except (OSError, RuntimeError, ValueError) as exc:
        log(f'{mode} calibration failed: {exc}')
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
