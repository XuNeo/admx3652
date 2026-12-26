"""Batch postprocessing of calibrated volts; raw ADC counts must bypass this API.

An installed ``dvm.transforms`` entry point loads a dict with ``id`` (matching
its entry point name), ``version``, ``name``, ``unit``, ``parameters``, and an
``apply(volts, parameters)`` callable. Parameter schemas are keyed by name and
use ``type`` (number, integer, string, boolean), optional ``required`` and
``default``. Callables must be stateless and pointwise (batch length, order and
boundaries cannot change a sample's result). Input may contain NaN. These are
trusted local Python packages, not code supplied by a client.
"""

from __future__ import annotations

import math
import sys
from copy import deepcopy
from importlib.metadata import entry_points
from numbers import Integral, Real
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    import numpy as np


_BUILTINS = {
    'voltage': dict(id='voltage', version='1', name='Voltage', unit='V', parameters={}),
    'current': dict(id='current', version='1', name='Current', unit='A', parameters={
        'resistance_ohm': dict(type='number', required=True, exclusiveMinimum=0),
        'output_scale': dict(type='number', default=1),
    }),
}
_FIELDS = ('id', 'version', 'name', 'unit', 'parameters')
_TYPES = ('number', 'integer', 'string', 'boolean')


def _entry_points():
    return entry_points(group='dvm.transforms')


def _text(value):
    return isinstance(value, str) and bool(value.strip())


def _load(point):
    plugin = point.load()
    if (not isinstance(plugin, dict) or plugin.get('id') != point.name or
            not all(_text(plugin.get(key)) for key in _FIELDS[:-1]) or
            not isinstance(plugin.get('parameters'), dict) or
            not callable(plugin.get('apply'))):
        raise ValueError(f'invalid transform entry point: {point.name}')
    for key, schema in plugin['parameters'].items():
        if (not _text(key) or not isinstance(schema, dict) or
                schema.get('type') not in _TYPES or
                not isinstance(schema.get('required', False), bool)):
            raise ValueError(f'invalid parameter schema for transform: {point.name}')
    return plugin


def describe_transforms() -> list[dict]:
    """Return detached metadata (not callables) for builtins and local plugins."""
    transforms = dict(_BUILTINS)
    for point in sorted(_entry_points(), key=lambda point: point.name):
        if point.name in transforms:
            raise ValueError(f'duplicate transform id: {point.name}')
        transforms[point.name] = _load(point)
    return [deepcopy({key: transform[key] for key in _FIELDS})
            for transform in transforms.values()]


def _number(value, name):
    if isinstance(value, bool) or not isinstance(value, Real):
        raise ValueError(f'{name} must be a finite number')
    try:
        value = float(value)
    except OverflowError as exc:
        raise ValueError(f'{name} must be a finite number') from exc
    if not math.isfinite(value):
        raise ValueError(f'{name} must be a finite number')
    return value


def _parameter(value, name, kind):
    if kind == 'number':
        return _number(value, name)
    if (kind == 'integer' and isinstance(value, Integral) and not isinstance(value, bool) or
            kind == 'string' and isinstance(value, str) or
            kind == 'boolean' and isinstance(value, bool)):
        return value
    raise ValueError(f'{name} must be of type {kind}')


def _resolve(spec):
    if spec is None:
        spec = {'id': 'voltage'}
    if not isinstance(spec, dict) or set(spec) - {'id', 'version', 'unit', 'parameters'}:
        raise ValueError('invalid transform specification')
    ident = spec.get('id')
    if not _text(ident):
        raise ValueError('transform id must be a non-empty string')
    transform = _BUILTINS.get(ident)
    if transform is None:
        matches = [point for point in _entry_points() if point.name == ident]
        if not matches:
            raise ValueError(f'unknown transform: {ident}')
        if len(matches) != 1:
            raise ValueError(f'duplicate transform id: {ident}')
        transform = _load(matches[0])
    if spec.get('version', transform['version']) != transform['version']:
        raise ValueError(f'unsupported version for transform: {ident}')
    unit = spec.get('unit', transform['unit'])
    if not _text(unit):
        raise ValueError('transform unit must be a non-empty string')
    supplied = spec.get('parameters', {})
    schemas = transform['parameters']
    if not isinstance(supplied, dict) or supplied.keys() - schemas.keys():
        raise ValueError(f'invalid parameters for transform: {ident}')
    params = {}
    for key, schema in schemas.items():
        if key in supplied:
            value = supplied[key]
        elif 'default' in schema:
            value = schema['default']
        elif schema.get('required'):
            raise ValueError(f'missing required parameter: {key}')
        else:
            continue
        params[key] = _parameter(value, key, schema['type'])
    if ident == 'current' and params['resistance_ohm'] <= 0:
        raise ValueError('resistance_ohm must be positive')
    return ident, transform, params, unit


def _current_scale(params):
    output_scale = params['output_scale']
    scale = output_scale / params['resistance_ohm']
    if output_scale == 0 or sys.float_info.min <= abs(scale) <= sys.float_info.max:
        return scale
    return None


def affine_transform(spec: dict | None) -> tuple[float, float, str] | None:
    """Return (scale, offset, unit) for summary-safe affine transforms.

    None means the caller must evaluate individual samples. Invalid specs
    raise rather than falling back to voltage.
    """
    ident, _, params, unit = _resolve(spec)
    if ident == 'voltage':
        return 1.0, 0.0, unit
    if ident == 'current':
        scale = _current_scale(params)
        if scale is not None:
            return scale, 0.0, unit
    return None


def _real_batch(np, values):
    array = np.asarray(values)
    if array.ndim != 1 or array.dtype.kind not in 'iuf':
        raise ValueError('transform batches must be one-dimensional real numeric arrays')
    with np.errstate(over='ignore', under='ignore', invalid='ignore'):
        return array.astype(np.float64, copy=True)


def apply_transform(values: np.ndarray, spec: dict | None) -> tuple[np.ndarray, str]:
    """Transform one channel of calibrated volts, preserving positions and NaNs.

    The result is a new float64 array. Invalid inputs remain invalid even if a
    plugin fills them. Nonfinite outputs become NaN; other plugin errors raise.
    """
    import numpy as np

    ident, transform, params, unit = _resolve(spec)
    volts = _real_batch(np, values)
    invalid = ~np.isfinite(volts)
    volts[invalid] = np.nan
    if ident == 'voltage':
        return volts, unit
    if ident == 'current':
        scale = _current_scale(params)
        with np.errstate(over='ignore', under='ignore', invalid='ignore'):
            if scale is not None:
                result = volts * scale
            else:
                # Avoid overflow/underflow of the intermediate coefficient.
                vm, ve = np.frexp(volts)
                sm, se = math.frexp(params['output_scale'])
                rm, re = math.frexp(params['resistance_ohm'])
                result = np.ldexp(vm * (sm / rm), ve + se - re)
    else:
        with np.errstate(all='ignore'):
            result = _real_batch(np, transform['apply'](volts, params))
        if result.shape != invalid.shape:
            raise ValueError(f'transform {ident} changed the batch length')
    result[invalid | ~np.isfinite(result)] = np.nan
    return result, unit
