"""Bounded, pickle-free recording arrays and mergeable numerical summaries."""
from __future__ import annotations

import io
import math
from dataclasses import dataclass
from functools import lru_cache

import numpy as np

CHUNK_SIZE = 4096
FANOUT = 8
NS = 1_000_000_000
STATS = 'n,lo,hi,lo_x,hi_x,mean,m2'
SAMPLES = np.dtype([
    ('seq', '<i8'), ('time', '<i8'), ('x', '<i8'), ('received', '<i8'),
    ('value', '<f8'), ('gain', 'i1'), ('az', 'i1'), ('gap', '?'),
])


def pack(array):
    output = io.BytesIO()
    np.save(output, array, allow_pickle=False)
    return output.getvalue()


@lru_cache(maxsize=32)
def _sample_header(count):
    buffer = io.BytesIO()
    np.lib.format.write_array_header_1_0(buffer, {
        'descr': np.lib.format.dtype_to_descr(SAMPLES), 'fortran_order': False, 'shape': (count,),
    })
    return buffer.getvalue()


# This dtype and all allowed shape lengths fit the same NPY v1 header size.
_SAMPLE_HEADER_SIZE = len(_sample_header(CHUNK_SIZE))


def unpack(blob):
    # Fast path for our canonical NPY, with full header and size verification.
    # Unlike np.load this does not reparse a Python dtype literal per chunk.
    count, remainder = divmod(len(blob) - _SAMPLE_HEADER_SIZE, SAMPLES.itemsize)
    if (not remainder and 0 < count <= CHUNK_SIZE and
            blob.startswith(_sample_header(count))):
        return np.frombuffer(blob, dtype=SAMPLES, count=count, offset=_SAMPLE_HEADER_SIZE)
    raise ValueError('invalid recording chunk')


@dataclass
class Summary:
    n: int = 0
    lo: float = 0.
    hi: float = 0.
    lo_x: int = 0
    hi_x: int = 0
    mean: float = 0.  # normalized by max absolute extremum
    m2: float = 0.    # normalized by its square

    @property
    def scale(self):
        return max(abs(self.lo), abs(self.hi))

    @classmethod
    def samples(cls, x, y):
        low = int(y.argmin())
        high = int(y.argmax())
        lo, hi = float(y[low]), float(y[high])
        scale = max(abs(lo), abs(hi))
        if scale:
            with np.errstate(under='ignore'):
                norm = y / scale
                mean = float(norm.mean())
                m2 = float(np.square(norm - mean).sum())
        else:
            mean = m2 = 0.
        return cls(len(y), lo, hi, int(x[low]), int(x[high]), mean, m2)

    def fields(self):
        return self.n, self.lo, self.hi, self.lo_x, self.hi_x, self.mean, self.m2

    def add(self, other):
        if not self.n:
            self.n, self.lo, self.hi, self.lo_x, self.hi_x, self.mean, self.m2 = other.fields()
            return
        scale = max(self.scale, other.scale)
        total = self.n + other.n
        if scale:
            old_scale, new_scale = self.scale / scale, other.scale / scale
            first, second = self.mean * old_scale, other.mean * new_scale
            delta = second - first
            self.mean = first + delta * (other.n / total)
            self.m2 = (self.m2 * old_scale**2 + other.m2 * new_scale**2
                       + delta**2 * (self.n / total) * other.n)
        if (other.lo, other.lo_x) < (self.lo, self.lo_x):
            self.lo, self.lo_x = other.lo, other.lo_x
        if (-other.hi, other.hi_x) < (-self.hi, self.hi_x):
            self.hi, self.hi_x = other.hi, other.hi_x
        self.n = total

    def affine(self, scale):
        low, high = self.lo * scale, self.hi * scale
        if not math.isfinite(low) or not math.isfinite(high):
            return None
        if not scale:
            return Summary(self.n, 0., 0., self.lo_x, self.hi_x)
        # Near underflow the transformed values are quantized individually.
        if self.scale and abs(scale) != 1 and max(abs(low), abs(high)) < 1e-290:
            return None
        if scale < 0:
            return Summary(self.n, high, low, self.hi_x, self.lo_x, -self.mean, self.m2)
        return Summary(self.n, low, high, self.lo_x, self.hi_x, self.mean, self.m2)

    def statistics(self):
        if not self.n:
            return dict(count=0, min=None, max=None, mean=None, std=None, rms=None)
        scale = self.scale
        std = math.sqrt(self.m2 / (self.n - 1)) * scale if self.n > 1 else None
        rms = min(1., math.hypot(self.mean, math.sqrt(self.m2 / self.n))) * scale
        return dict(count=self.n, min=self.lo, max=self.hi,
                    mean=min(1., max(-1., self.mean)) * scale,
                    std=None if std is not None and not math.isfinite(std) else std, rms=rms)
