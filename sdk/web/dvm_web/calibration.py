"""Synchronous calibration jobs for the instrument's sole Session owner."""

from collections.abc import Callable
from dataclasses import asdict
from threading import Event
from time import time_ns

from dvm_sdk import (CalibrationCapabilityError, CalibrationReason, DeviceError,
                     SelfCalibration, Session)
from dvm_sdk.control import (MAX_CALIBRATION_POINTS, MAX_REFERENCE_UV,
                             SELF_CALIBRATION_POINTS, Result)

Progress = Callable[[str], None]
_SDK_ERRORS = (OSError, ValueError, RuntimeError)
_GAINS = (0, 1, 2)
_MIN_SELF_RATE = 50_001
_MAX_SELF_RATE = 12_500_000
_FIELDS = {
    'external': {'gain', 'reference_uv'},
    'self': {'rate_mhz', 'all_rates'},
    'clear_external': {'gain', 'inl_only'},
    'delete_external': {'gain', 'slot'},
    'clear_self': {'rate_mhz', 'all_rates'},
    'refresh': set(),
}


class WorkflowError(RuntimeError):
    """Calibration failure with the current save outcome and JSON job detail.

    On a multi-rate failure, saved describes the failing rate, and detail's
    entries retain earlier verified saves. Cancellation has no failing rate;
    in that case saved indicates whether any earlier rate was saved.
    """

    def __init__(self, message: str, *, saved: bool | None = None,
                 detail: dict | None = None) -> None:
        super().__init__(message)
        self.saved = saved
        self.detail = {} if detail is None else detail


def _integer(request: dict, field: str, minimum: int, maximum: int) -> int:
    value = request.get(field)
    if type(value) is not int or not minimum <= value <= maximum:
        raise ValueError(f'{field} must be an integer in [{minimum}, {maximum}]')
    return value


def _boolean(request: dict, field: str) -> bool:
    value = request.setdefault(field, False)
    if type(value) is not bool:
        raise ValueError(f'{field} must be a boolean')
    return value


def validate_calibration(request: dict) -> dict:
    """Validate without I/O; return a normalized copy safe to queue."""
    if not isinstance(request, dict):
        raise ValueError('calibration request must be an object')
    action = request.get('action')
    if not isinstance(action, str) or action not in _FIELDS:
        raise ValueError('unknown calibration action')
    if request.keys() - (_FIELDS[action] | {'action', 'channel', 'request_id'}):
        raise ValueError(f'unexpected field for calibration action {action}')
    request = dict(request)
    if action != 'refresh' or 'channel' in request:
        _integer(request, 'channel', 0, 1)
    if action in ('external', 'clear_external', 'delete_external'):
        if action != 'delete_external':
            request.setdefault('gain', 255)
        gain = request.get('gain')
        if type(gain) is not int or (gain not in _GAINS and
                                    (action == 'delete_external' or gain != 255)):
            raise ValueError('gain must be 0, 1 or 2' +
                             ('' if action == 'delete_external' else ' or 255'))
    if action == 'external':
        _integer(request, 'reference_uv', 0, MAX_REFERENCE_UV)
    elif action == 'clear_external':
        _boolean(request, 'inl_only')
    elif action == 'delete_external':
        _integer(request, 'slot', 0, MAX_CALIBRATION_POINTS - 1)
    elif action == 'self':
        if _boolean(request, 'all_rates'):
            if 'rate_mhz' in request:
                raise ValueError('rate_mhz and all_rates are mutually exclusive')
        else:
            _integer(request, 'rate_mhz', _MIN_SELF_RATE, _MAX_SELF_RATE)
    elif action == 'clear_self':
        all_rates = request.pop('all_rates', 'rate_mhz' not in request)
        if type(all_rates) is not bool:
            raise ValueError('all_rates must be a boolean')
        if all_rates:
            if 'rate_mhz' in request:
                raise ValueError('rate_mhz and all_rates are mutually exclusive')
            request['rate_mhz'] = 0
        elif type(request.get('rate_mhz')) is not int or request['rate_mhz'] != 0:
            _integer(request, 'rate_mhz', _MIN_SELF_RATE, _MAX_SELF_RATE)
    return request


def _self_row(table: SelfCalibration, channel: int, actual: int) -> dict:
    # Firmware returns zero metadata for an absent table, not the queried key.
    if table.channel != channel or table.rate_mhz not in (0, actual):
        raise ValueError('self-calibration readback returned the wrong channel or rate')
    return {'channel': channel, 'rate_mhz': actual, 'fp': table.fp, 'valid': table.valid,
            'points': [list(point) for point in table.points]}


def _discover_rates(session: Session) -> tuple[tuple[int, int], ...]:
    rates = session.get_self_rates()
    if (not rates or len({request for request, _ in rates}) != len(rates)
            or any(not _MIN_SELF_RATE <= rate <= _MAX_SELF_RATE
                   for pair in rates for rate in pair)):
        raise ValueError('invalid self-calibration rate discovery')
    return rates


def read_calibrations(session: Session, progress: Progress) -> dict:
    """Read a complete snapshot; raise on failure so the owner retains its cache."""
    external = []
    tables = []
    try:
        progress('Discovering self-calibration rates')
        rates = _discover_rates(session)
        for channel in (0, 1):
            for gain in _GAINS:
                progress(f'Reading external calibration: ch{channel}, gain {gain}')
                cal = session.get_calibration(channel, gain)
                external.append({
                    'channel': channel, 'gain': gain, 'zero_ready': cal.zero_ready,
                    'valid': cal.valid, 'zero_code': cal.zero_code,
                    'reference_code': cal.reference_code, 'reference_uv': cal.reference_uv,
                    'az_code': cal.az_code, 'points': [
                        {'slot': point.slot, 'code': point.code, 'uv': point.uv}
                        for point in cal.points
                    ],
                })
            for _, actual in rates:
                progress(f'Reading self-calibration: ch{channel}, {actual / 1000:.9g} SPS')
                tables.append(_self_row(session.get_self_calibration(channel, actual),
                                        channel, actual))
    except _SDK_ERRORS as exc:
        raise WorkflowError(f'Calibration snapshot read failed: {exc}') from exc
    return {'external': external, 'self': tables, 'rates': [list(pair) for pair in rates],
            'updated_ns': time_ns(), 'error': None}


def _report(report) -> dict:
    return {**asdict(report), 'reason': report.reason.name}


def _mutation_error(exc: Exception, detail: dict) -> WorkflowError:
    if isinstance(exc, DeviceError):
        detail['result'] = exc.result.name
        if exc.calibration is not None:
            detail['report'] = _report(exc.calibration)
            return WorkflowError(f'{exc}: {exc.calibration.reason.name}', saved=False, detail=detail)
        if exc.result in (Result.INVALID, Result.BUSY):
            return WorkflowError(str(exc), saved=False, detail=detail)
        # A generic FAILED can follow a save if restoring acquisition fails.
    if isinstance(exc, CalibrationCapabilityError):
        return WorkflowError(str(exc), saved=False, detail=detail)
    return WorkflowError(f'{exc}; save not confirmed', detail=detail)


def _external(session, request, progress, _cancel) -> dict:
    channel, gain, uv = request['channel'], request['gain'], request['reference_uv']
    progress(f'Waiting for external calibration: ch{channel}, {uv} uV')
    report = session.calibrate(channel, uv, gain)
    return {'report': _report(report)}


def _clear_external(session, request, progress, _cancel) -> dict:
    progress('Clearing external calibration')
    session.clear_calibration(request['channel'], request['gain'], inl_only=request['inl_only'])
    return {}


def _delete_external(session, request, progress, _cancel) -> dict:
    progress('Deleting external calibration point')
    session.delete_calibration_point(request['channel'], request['gain'], request['slot'])
    return {}


def _clear_self(session, request, progress, _cancel) -> dict:
    progress('Clearing self-calibration')
    session.clear_self_calibration(request['channel'], request['rate_mhz'])
    return {}


def _self_step(session, channel, requested, actual, label, progress, detail) -> dict:
    def waiting(elapsed: float, attempt: int) -> None:
        progress(f'{label}: waiting for device, {elapsed:.0f}s elapsed (attempt {attempt}/3)')

    try:
        report = session.selfcal(channel, requested, on_wait=waiting)
    except _SDK_ERRORS as exc:
        raise _mutation_error(exc, detail) from exc
    detail['report'] = _report(report)
    try:
        if (report.channel != channel or report.reason != CalibrationReason.NONE
                or report.rate_mhz != actual):
            raise ValueError(f'unexpected result for ch{channel}, expected {actual / 1000:.9g} SPS; '
                             f'device reported ch{report.channel}, {report.rate_mhz / 1000:.9g} SPS')
        progress(f'{label}: saved; verifying table')
        table = session.get_self_calibration(channel, report.rate_mhz)
        if table.rate_mhz != actual or not table.valid or len(table.points) != SELF_CALIBRATION_POINTS:
            raise ValueError('saved table did not read back as valid with ten points at the expected rate')
        return {'requested_rate_mhz': requested, **_self_row(table, channel, actual)}
    except _SDK_ERRORS as exc:
        raise WorkflowError(f'Saved self-calibration, but verification failed: {exc}',
                            saved=True, detail=detail) from exc


def _self(session, request, progress, cancel) -> dict:
    channel = request['channel']
    entries = []
    progress('Discovering self-calibration rates')
    try:
        rates = _discover_rates(session)
    except _SDK_ERRORS as exc:
        raise WorkflowError(f'Self-calibration rate discovery failed: {exc}', saved=False,
                            detail={'entries': entries}) from exc
    if not request['all_rates']:
        rates = tuple(pair for pair in rates if pair[0] == request['rate_mhz'])
    if not rates:
        raise WorkflowError('No matching self-calibration request rate', saved=False,
                            detail={'entries': entries})
    for index, (requested, actual) in enumerate(rates, 1):
        label = f'Self-calibration {index}/{len(rates)}: ch{channel}, {requested / 1000:.9g} SPS request'
        progress(f'{label}: waiting for device result')
        if cancel is not None and cancel.is_set():
            raise WorkflowError('Self-calibration cancelled before the next rate',
                                saved=bool(entries), detail={'entries': entries, 'cancelled': True})
        detail = {'entries': entries, 'requested_rate_mhz': requested, 'actual_rate_mhz': actual}
        entries.append(_self_step(session, channel, requested, actual, label, progress, detail))
    return {'entries': entries}


_MUTATIONS = {'external': _external, 'self': _self, 'clear_external': _clear_external,
              'delete_external': _delete_external, 'clear_self': _clear_self}


def run_calibration(session: Session, request: dict, progress: Progress,
                    cancel_event: Event | None = None) -> dict:
    """Run a job on an already idle Session; never set config or start/stop ADC."""
    request = validate_calibration(request)
    action = request['action']
    result = {'action': action, 'saved': None}
    if action != 'refresh':
        try:
            result.update(_MUTATIONS[action](session, request, progress, cancel_event))
        except WorkflowError:
            raise
        except _SDK_ERRORS as exc:
            raise _mutation_error(exc, {'action': action}) from exc
        result['saved'] = True
    try:
        result['snapshot'] = read_calibrations(session, progress)
    except WorkflowError as exc:
        if result['saved']:
            raise WorkflowError(f'Saved, but snapshot readback failed: {exc}',
                                saved=True, detail=result) from exc
        raise
    return result
