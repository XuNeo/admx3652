"""Instrument control, CSV measurement capture and live display."""

import argparse
import csv
import json
import math
import os
import re
import sys
import time
from contextlib import nullcontext
from dataclasses import asdict
from decimal import Context, Decimal, DecimalException
from pathlib import Path

from .control import (MAX_CALIBRATION_POINTS, MAX_REFERENCE_UV, CalibrationResult, Parameter, Result,
                      SelfCalibration, SelfCalibrationResult)
from .session import DeviceError, Session
from .shell import run_shell

_GAIN = {'x1': 0, 'x0.1': 1, 'x10': 2}
_GAIN_NAMES = {value: name for name, value in _GAIN.items()}
_CHANNEL_NAMES = ('ch0', 'ch1', 'az0', 'az1', 'pc0', 'pc1',
                  'ref0', 'ref1', 'dac0', 'dac1', 'gnd0', 'gnd1')


def _log(message: str) -> None:
    print(f'dvmctl: {message}', file=sys.stderr, flush=True)


def _rate_mhz(text: str) -> int:
    try:
        sps = Decimal(text)
        # Compare with the original value before scaling, so rounding cannot
        # silently accept a fractional millihertz at or below the wire limit.
        context = Context(prec=10)  # uint32 millihertz uses up to ten digits.
        exact_sps = context.quantize(sps, Decimal('0.001'))
        if sps.is_finite() and sps == exact_sps:
            mhz = int(context.scaleb(exact_sps, 3))
            if 0 < mhz <= 0xffffffff:
                return mhz
    except DecimalException:
        pass
    raise argparse.ArgumentTypeError('rate must be positive SPS with at most three decimals')


def _reference_uv(text: str) -> int:
    if re.fullmatch(r'(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)', text):
        whole, _, part = text.partition('.')
        whole = whole.lstrip('0')
        part = part.rstrip('0')
        if len(whole) <= 2 and len(part) <= 6:
            uv = int(whole or '0') * 1_000_000 + int(part.ljust(6, '0'))
            if uv <= MAX_REFERENCE_UV:
                return uv
    raise argparse.ArgumentTypeError('actual reference must be 0 to 10 V in whole microvolts')


def _channel(text: str) -> int:
    if text in ('0', 'ch0'):
        return 0
    if text in ('1', 'ch1'):
        return 1
    raise argparse.ArgumentTypeError('calibration channel must be 0/1 or ch0/ch1')


def _slot(text: str) -> int:
    try:
        slot = int(text)
        if 0 <= slot < MAX_CALIBRATION_POINTS:
            return slot
    except ValueError:
        pass
    raise argparse.ArgumentTypeError(f'calibration ID must be 0 to {MAX_CALIBRATION_POINTS - 1}')


def _calibration_management(session: Session, args: argparse.Namespace) -> int:
    gain = _GAIN[args.gain] if args.gain is not None else 255
    if args.operation == 'list':
        gains = range(3) if gain == 255 else (gain,)
        calibrations = [session.get_calibration(args.channel, g) for g in gains]
        print(json.dumps({'channel': _CHANNEL_NAMES[args.channel],
                          'calibrations': [{key: value for key, value in asdict(cal).items()
                                            if not key.startswith('_')} for cal in calibrations]}))
    elif args.operation == 'delete':
        session.delete_calibration_point(args.channel, gain, args.slot)
        print(json.dumps({'deleted': args.slot, 'channel': _CHANNEL_NAMES[args.channel],
                          'gain': args.gain}))
    else:
        session.clear_calibration(args.channel, gain, inl_only=args.inl_only)
        print(json.dumps({'cleared': True, 'channel': _CHANNEL_NAMES[args.channel],
                          'gain': args.gain or 'all', 'inl_only': args.inl_only}))
    return 0


def _calibration_json(reference_uv: int, result: Result | None, detail: CalibrationResult | None = None,
                      error: str | None = None) -> str:
    gain = detail.gain if detail is not None else None
    return json.dumps({
        'reference_uv': reference_uv,
        'result': result.name if result is not None else None,
        'saved': result == Result.OK if result is not None else None,
        'reason': detail.reason.name if detail is not None else None,
        'ch0_raw_code': detail.ch0_raw_code if detail is not None else None,
        'ch1_raw_code': detail.ch1_raw_code if detail is not None else None,
        'failed_channels': detail.failed_channels if detail is not None else (),
        'gain': _GAIN_NAMES[gain] if gain is not None else None,
        'error': error,
    })


def _selfcal_json(channel: int, rate_mhz: int, result: Result | None,
                  detail: SelfCalibrationResult | None = None, table: SelfCalibration | None = None,
                  error: str | None = None) -> str:
    report = {
        'channel': channel,
        'requested_rate_mhz': rate_mhz,
        'actual_rate_mhz': detail.rate_mhz if detail is not None and detail.rate_mhz else None,
        'result': result.name if result is not None else None,
        'saved': result == Result.OK if result is not None else None,
        'reason': detail.reason.name if detail is not None else None,
        'error': error,
    }
    if table is not None:
        report.update(asdict(table))
    return json.dumps(report)


def _selfcal_run(session: Session, channel: int, request: int, expected: int = 0,
                 step: str = '') -> int:
    label = f'{step}ch{channel} self {request / 1000:g} SPS'
    if expected and expected != request:
        label += f' (actual {expected / 1000:g} SPS)'
    _log(f'{label}: starting; waiting for device result')
    began = time.monotonic()
    last_attempt = 1

    def waiting(elapsed: float, attempt: int) -> None:
        nonlocal last_attempt
        phase = 'no reply, retried same request' if attempt != last_attempt else 'waiting for device result'
        _log(f'{label}: {phase}; {elapsed:.0f}s elapsed (attempt {attempt}/3)')
        last_attempt = attempt

    saved = None
    try:
        saved = session.selfcal(channel, request, on_wait=waiting)
        _log(f'{label}: device saved at {saved.rate_mhz / 1000:g} SPS; reading back table')
        if expected and saved.rate_mhz != expected:
            raise ValueError(f'device saved {saved.rate_mhz} mHz; expected {expected} mHz')
        table = session.get_self_calibration(channel, saved.rate_mhz)
        if not table.valid or not table.points:
            raise ValueError('saved self-calibration table is not valid on readback')
    except KeyboardInterrupt:
        _log(f'{label}: interrupted; ' + ('saved, readback not verified' if saved is not None else
                                        'device may still be calibrating; save status unknown'))
        return 130
    except (OSError, ValueError, RuntimeError) as exc:
        status, detail = None, None
        if saved is not None:
            status, detail = Result.OK, saved
            _log(f'{label}: saved but verification failed')
        elif isinstance(exc, DeviceError):
            status, detail = exc.result, exc.calibration
        print(_selfcal_json(channel, request, status, detail, error=str(exc)), file=sys.stderr, flush=True)
        return 1
    print(_selfcal_json(channel, request, Result.OK, saved, table), flush=True)
    _log(f'{label}: saved and verified ({len(table.points)} points, {time.monotonic() - began:.1f}s)')
    return 0


def _channels(text: str) -> int:
    names = text.lower().split(',')
    if not names or len(set(names)) != len(names) or any(n not in _CHANNEL_NAMES for n in names):
        raise argparse.ArgumentTypeError('channels: ' + ','.join(_CHANNEL_NAMES))
    return sum(1 << _CHANNEL_NAMES.index(name) for name in names)


def _set_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument('--channels', type=_channels, default=1,
                        help='comma-separated sources: ' + ','.join(_CHANNEL_NAMES) + ' (default: ch0)')
    parser.add_argument('--rate', type=_rate_mhz, default=5000, help='requested ADC SPS (default: 5)')
    for index in range(2):
        parser.add_argument(f'--ch{index}-gain', choices=('auto', *tuple(_GAIN)), default='auto')
    parser.add_argument('--no-auto-zero', action='store_true', help='disable AZ (default: enabled)')
    parser.add_argument('--no-pre-charge', action='store_true', help='disable pre-charge (default: enabled)')
    parser.add_argument('--dac-code', type=int, default=140)
    parser.add_argument('--raw', action='store_true',
                        help='ADC register codes before calibration/AZ instead of final voltage')


def _changes(args: argparse.Namespace) -> dict[Parameter, int]:
    values = {Parameter.CHANNELS: args.channels, Parameter.RATE_MHZ: args.rate,
              Parameter.AUTO_ZERO: int(not args.no_auto_zero),
              Parameter.PRE_CHARGE: int(not args.no_pre_charge and not args.no_auto_zero),
              Parameter.DAC_CODE: args.dac_code, Parameter.RAW: int(args.raw)}
    for index in (0, 1):
        gain = getattr(args, f'ch{index}_gain')
        values[Parameter.CH0_GAIN + index] = 1 if gain == 'auto' else _GAIN[gain]
        values[Parameter.CH0_AUTO_GAIN + index] = int(gain == 'auto')
    return values


def _capture(session: Session, args: argparse.Namespace) -> int:
    context = (args.output.open('x', encoding='utf-8', newline='', buffering=64 * 1024)
               if args.output is not None else nullcontext(sys.stdout))
    with context as output:
        writer = csv.writer(output)
        writer.writerow(('segment', 'time_ns', 'host_received_ns', 'channel',
                         'adc_code', 'voltage_v', 'gain', 'auto_zero', 'gap_before'))
        session.pause_data()
        config = session.set_config(_changes(args))
        sources = ','.join(_CHANNEL_NAMES[ch] for ch in config.scan_channels)
        _log(f'capture: requested={args.rate / 1000:g} SPS ADC={config.rate_mhz / 1000:g} SPS '
             f'per-source={1e9 / config.period_ns:g} SPS; {sources}; '
             f'{"RAW" if config.raw else "voltage"} -> {args.output or "stdout"}')

        initial_pause_gap = 0

        def write_records(records):
            nonlocal initial_pause_gap
            if config.running and session.stats.records == len(records) and records[0].gap_before:
                initial_pause_gap = 1
            writer.writerows((r.segment, r.time_ns, r.host_received_ns, _CHANNEL_NAMES[r.channel],
                              r.adc_code, r.voltage_v, _GAIN_NAMES.get(r.gain, ''),
                              int(r.auto_zero) if r.auto_zero is not None else '',
                              int(r.gap_before)) for r in records)
            if args.output is None:
                output.flush()
        session.on_measurements = write_records
        session.reset_statistics()
        phase = 'start'
        try:
            session.start()
            phase = 'receive'
            start = time.monotonic()
            end = start + args.seconds if args.seconds is not None else math.inf
            next_notice = start + 5
            duration = f'{args.seconds:g}s' if args.seconds is not None else 'until Ctrl-C'
            _log(f'capture started ({duration})')
            try:
                while (remaining := end - (now := time.monotonic())) > 0:
                    if now >= next_notice:
                        elapsed = now - start
                        total = session.stats.records
                        _log(f'capture: {elapsed:.1f}s, {total} records ({total / elapsed:.0f} SPS), '
                             f'bad_frames={session.decoder.errors}, gaps={session.stats.gaps}, '
                             f'missing_modulo={session.stats.known_missing}, '
                             f'invalid={session.invalid_packets}, unknown_config={session.unknown_generation_frames}, '
                             f'out_of_order={session.stats.out_of_order}')
                        next_notice = now + 5
                    session.poll(min(0.05, remaining))
            except KeyboardInterrupt:
                _log('capture interrupted; pausing device DATA')
        except (OSError, ValueError, RuntimeError, KeyboardInterrupt) as exc:
            # Do not let a failed pause hide the original serial/CSV error.
            session.on_measurements = None
            try:
                session.pause_data()
            except (OSError, ValueError, RuntimeError) as pause_error:
                _log(f'capture cleanup: PAUSE_DATA not confirmed: {pause_error}')
            if isinstance(exc, KeyboardInterrupt):
                raise
            raise RuntimeError(f'capture {phase} failed: {exc}') from exc
        try:
            session.pause_data()
        finally:
            session.on_measurements = None
        elapsed = time.monotonic() - start
    total = session.stats.records
    capture_sps = total / elapsed if elapsed > 0 else 0.0
    stats = {
        'elapsed_seconds': elapsed,
        'total_samples_per_second': capture_sps,
        'bad_frames': session.decoder.errors,
        'invalid_packets': session.invalid_packets,
        'unknown_config_frames': session.unknown_generation_frames,
        'gaps': session.stats.gaps,
        'initial_pause_gap': initial_pause_gap,
        'missing_records_modulo': session.stats.known_missing,
        'out_of_order': session.stats.out_of_order,
        'records_per_adc_channel': dict(zip(_CHANNEL_NAMES, session.channel_counts)),
    }
    problems = []
    if not total:
        problems.append('no samples received')
    if capture_sps < args.min_sps:
        problems.append(f'{capture_sps:.0f} SPS below --min-sps {args.min_sps:g}')
    if (session.stats.known_missing or session.stats.out_of_order or session.stats.gaps > initial_pause_gap or
            session.decoder.errors or session.invalid_packets or session.unknown_generation_frames):
        problems.append('stream discontinuity or invalid data (see counters)')
    _log('capture incomplete: ' + '; '.join(problems) if problems else
         f'capture stopped: {total} records; DATA paused, ADC still running')
    print(json.dumps(stats), file=sys.stderr, flush=True)
    return 2 if problems else 0


def _parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(prog='dvmctl')
    parser.add_argument('--device', help='instrument UART device, preferably a by-id path')
    parser.add_argument('--baud', type=int, default=921600)
    commands = parser.add_subparsers(dest='action', required=True)
    serve = commands.add_parser('serve', help='serve the browser instrument and stored recordings')
    serve.add_argument('--device', default=argparse.SUPPRESS, help='optional instrument UART device')
    serve.add_argument('--baud', type=int, default=argparse.SUPPRESS)
    serve.add_argument('--host', default='127.0.0.1')
    serve.add_argument('--port', type=int, default=8080, help='HTTP listening port')
    serve.add_argument('--no-auth', action='store_true',
                       help='disable access-key login; only use on a trusted network')
    serve.add_argument('--data-dir', type=Path, default=Path.cwd(), help='server storage directory (default: launch directory)')
    commands.add_parser('get', help='read current device configuration as JSON')
    commands.add_parser('start', help='start device streaming without saving samples')
    commands.add_parser('stop', help='stop device streaming')
    commands.add_parser('shell', help='open an interactive device shell (Ctrl-] exits)')
    calibrate = commands.add_parser('calibrate', help='external or self-calibration on CHAN',
                                    epilog='Result JSON goes to stdout; progress and errors go to stderr.')
    calibrate.add_argument('channel', type=_channel, metavar='CHAN', help='physical input: 0/1 or ch0/ch1')
    methods = calibrate.add_subparsers(dest='method', required=True)
    external = methods.add_parser('ext', help='calibrate from an external voltage, list, clear or delete')
    external.add_argument('operation', metavar='VOLTS|list|clear|delete',
                          help='actual standard voltage in V, or a management operation')
    external.add_argument('slot', nargs='?', type=_slot, metavar='ID', help='required for delete')
    external.add_argument('--gain', choices=tuple(_GAIN),
                          help='run: automatic by default; list/clear: all gains; delete: required')
    external.add_argument('--inl-only', action='store_true', help='clear only: keep the base pair')
    selfcal = methods.add_parser('self', help='run, list, clear or discover self-calibration rates')
    selfcal.add_argument('operation', nargs='?', metavar='RATE|list|clear|rates',
                         help='requested ADC SPS, a management operation, or device rate discovery')
    selfcal.add_argument('target', nargs='?', metavar='ACTUAL_RATE', type=_rate_mhz,
                         help='exact actual ADC SPS for list or clear')
    selfcal.add_argument('--all-rates', action='store_true',
                         help='save each device-discovered rate; stop on first failure')
    set_parser = commands.add_parser('set', help='apply a complete configuration and print device readback')
    _set_options(set_parser)
    capture = commands.add_parser('capture', help='stream CSV with progress and quality counters on stderr')
    capture.add_argument('--seconds', type=float, help='duration; default until Ctrl-C')
    capture.add_argument('--min-sps', type=float, default=0,
                         help='fail if measured total throughput is below this value')
    capture.add_argument('--output', type=Path, help='new CSV file; default stdout')
    _set_options(capture)
    args = parser.parse_args(argv)
    if args.action != 'serve' and not args.device:
        parser.error('--device is required for this command')
    if args.action == 'serve' and not 1 <= args.port <= 65535:
        parser.error('--port must be between 1 and 65535')
    if args.baud <= 0:
        parser.error('--baud must be positive')
    if args.action == 'shell' and (os.name != 'posix' or not sys.stdin.isatty()):
        parser.error('shell requires a POSIX terminal on stdin')
    if args.action in ('set', 'capture') and not 0 <= args.dac_code <= 255:
        parser.error('--dac-code must be 0 to 255')
    if args.action == 'capture':
        if args.seconds is not None and (not math.isfinite(args.seconds) or args.seconds <= 0):
            parser.error('--seconds must be finite and positive')
        if not math.isfinite(args.min_sps) or args.min_sps < 0:
            parser.error('--min-sps must be finite and nonnegative')
    if args.action == 'calibrate':
        if args.method == 'ext':
            if args.operation == 'delete':
                if args.slot is None or args.gain is None:
                    parser.error('calibrate CHAN ext delete requires ID and --gain')
            elif args.slot is not None:
                parser.error('ID is only valid for calibrate CHAN ext delete')
            if args.inl_only and args.operation != 'clear':
                parser.error('--inl-only is only valid for calibrate CHAN ext clear')
            if args.operation not in ('list', 'clear', 'delete'):
                try:
                    args.reference_uv = _reference_uv(args.operation)
                except argparse.ArgumentTypeError as exc:
                    parser.error(str(exc))
                args.operation = 'run'
        else:
            if args.all_rates:
                if args.operation is not None or args.target is not None:
                    parser.error('--all-rates cannot be combined with RATE, list, clear or rates')
                args.operation = 'all'
            elif args.operation is None:
                parser.error('calibrate CHAN self requires RATE, list, clear or rates')
            elif args.target is not None and args.operation not in ('list', 'clear'):
                parser.error('ACTUAL_RATE is only valid with self list or clear')
            elif args.operation not in ('list', 'clear', 'rates'):
                try:
                    args.rate = _rate_mhz(args.operation)
                except argparse.ArgumentTypeError as exc:
                    parser.error(str(exc))
                args.operation = 'run'

    return args


def main(argv: list[str] | None = None) -> int:
    args = _parse_args(argv)
    if args.action == 'serve':
        try:
            from dvm_web.server import run
        except ImportError as exc:
            print(f'dvmctl: serve requires web dependencies: uv sync --extra web ({exc})', file=sys.stderr)
            return 1
        return run(args.device, args.baud, args.host, args.port, args.data_dir.resolve(), no_auth=args.no_auth)
    context = args.action
    if args.action == 'calibrate':
        context += f' ch{args.channel} {args.method} {args.operation}'
        if args.method == 'self' and args.target is not None:
            context += f' {args.target / 1000:g} SPS'
        elif args.method == 'ext' and args.gain is not None:
            context += f' --gain {args.gain}'
    calibration_run = args.action == 'calibrate' and args.operation in ('run', 'all')
    if args.action in ('capture', 'shell') or calibration_run:
        _log(f'{context}: opening {args.device} at {args.baud} baud')
    try:
        try:
            session = Session.open(args.device, args.baud)
        except OSError as exc:
            raise OSError(f'cannot open {args.device} at {args.baud} baud: {exc}') from exc
        with session:
            if args.action == 'shell':
                sys.stdout.flush()
                return run_shell(session, sys.stdin.fileno(), sys.stdout.fileno(), _log)
            if args.action == 'capture':
                return _capture(session, args)
            if args.action == 'calibrate' and args.method == 'ext':
                if args.operation != 'run':
                    return _calibration_management(session, args)
                gain = 255 if args.gain is None else _GAIN[args.gain]
                volts = f'{args.reference_uv / 1_000_000:.6f}'.rstrip('0').rstrip('.')
                _log(f'ch{args.channel} ext {volts} V '
                     f'({args.gain or "auto gain"}): waiting for device result')
                result = session.calibrate(args.channel, args.reference_uv, gain)
                print(_calibration_json(args.reference_uv, Result.OK, result))
                _log(f'ch{args.channel} ext: saved; acquisition stopped')
                return 0
            if args.action == 'calibrate' and args.method == 'self':
                if args.operation == 'clear':
                    session.clear_self_calibration(args.channel, args.target or 0)
                    print(json.dumps({'cleared': True, 'channel': args.channel,
                                      'actual_rate_mhz': args.target}))
                elif args.operation == 'list':
                    tables = ((args.target, session.get_self_calibration(args.channel, args.target)),
                              ) if args.target else session.list_self_calibrations(args.channel)
                    print(json.dumps({'channel': args.channel, 'tables': [
                        {'actual_rate_mhz': rate, **asdict(table)} for rate, table in tables]}))
                elif args.operation == 'rates':
                    rates = session.get_self_rates()
                    print(json.dumps({'channel': args.channel,
                                      'rates': [{'request_mhz': request, 'actual_mhz': actual}
                                                for request, actual in rates]}))
                elif args.operation == 'all':
                    # Discovery never guesses at the accepted ADC ODR. The SDK's
                    # read-only bank probe rejects old firmware before the first save.
                    _log(f'ch{args.channel} self: discovering supported rates')
                    rates = session.get_self_rates()
                    completed = 0
                    for index, (request, actual) in enumerate(rates, 1):
                        ret = _selfcal_run(session, args.channel, request, actual,
                                           step=f'[{index}/{len(rates)}] ')
                        if ret:
                            _log(f'ch{args.channel} self: stopped after {completed}/{len(rates)} verified; '
                                 'earlier saves are kept. Use self list to check stored tables.')
                            return ret
                        completed += 1
                    _log(f'ch{args.channel} self: all {completed}/{len(rates)} rates saved and verified')
                else:
                    return _selfcal_run(session, args.channel, args.rate)
                return 0
            if args.action in ('start', 'stop'):
                getattr(session, args.action)()
                _log('device streaming started; this command does not capture samples' if args.action == 'start'
                     else 'device streaming stopped')
                return 0
            config = (session.set_config(_changes(args)) if args.action == 'set'
                      else session.get_config())
            print(json.dumps(asdict(config)))
    except KeyboardInterrupt:
        _log(f'{context}: interrupted; ' + ('device may still be running the command; save status unknown'
              if args.action == 'calibrate' and args.operation in ('run', 'clear', 'delete')
              else 'device state not confirmed'))
        return 130
    except (OSError, ValueError, RuntimeError, ImportError) as exc:
        if args.action == 'calibrate' and args.method == 'ext' and args.operation == 'run':
            if isinstance(exc, DeviceError):
                report = _calibration_json(args.reference_uv, exc.result, exc.calibration)
            else:
                report = _calibration_json(args.reference_uv, None, error=str(exc))
            print(report, file=sys.stderr, flush=True)
        else:
            _log(f'{context}: {exc}')
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
