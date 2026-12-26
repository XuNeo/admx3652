"""Short-snapshot, exact history queries over stored rollups and boundary samples."""
from __future__ import annotations

import time

import numpy as np

from .storage_arrays import FANOUT, NS, STATS, Summary, unpack

MAX_SEGMENTS = 128
MAX_TRANSFORM_SCAN = 262_144
QUERY_SECONDS = 2.0


class _Transform:
    def __init__(self, spec, raw):
        self.spec, self.raw = spec, raw
        self.coefficient = 1.
        self.unit = 'code' if raw else 'V'
        self.function = None
        if not raw and spec is not None:
            from dvm_sdk.transforms import affine_transform, apply_transform

            affine = affine_transform(spec)
            self.function = apply_transform
            if affine is None:
                self.coefficient = None
                _, self.unit = apply_transform(np.empty(0, dtype=np.float64), spec)
            else:
                self.coefficient, offset, self.unit = affine
                if offset != 0:
                    self.coefficient = None

    def samples(self, y):
        return self.function(y, self.spec)[0] if self.function is not None else y


class _Nodes:
    """Small per-level page cache for ordered tree traversal and boundary reads."""
    def __init__(self, db, sid, start, end, check):
        self.db, self.sid, self.start, self.end, self.check = db, sid, start, end, check
        self.pages = {}

    def _row(self, level, idx):
        page = idx // 64
        cached = self.pages.get(level)
        if cached is None or cached[0] != page:
            data = self.db.execute(f'SELECT idx,t0,t1,{STATS} FROM nodes '
                                   'WHERE series=? AND level=? AND idx BETWEEN ? AND ? ORDER BY idx',
                                   (self.sid, level, page * 64, page * 64 + 63))
            cached = (page, {r[0]: tuple(r)[1:] for r in data})
            self.pages[level] = cached
        return cached[1][idx]

    def _bounds(self):
        fields = 'FROM nodes INDEXED BY nodes_time WHERE series=? AND level=0 AND t1>=?'
        first = self.db.execute(f'SELECT idx,t0 {fields} ORDER BY t1 LIMIT 1',
                                (self.sid, self.start)).fetchone()
        if first is None or first[1] >= self.end:
            return None
        # Seek from the right using t1, not a scan of all nodes ending
        # after the viewport. At most one nonoverlapping end candidate.
        last = self.db.execute('SELECT idx FROM nodes INDEXED BY nodes_time '
                               'WHERE series=? AND level=0 AND t1>=? ORDER BY t1 LIMIT 1',
                               (self.sid, self.end)).fetchone()
        if last is not None:
            idx = last[0] - (self._row(0, last[0])[0] >= self.end)
        else:
            idx = self.db.execute('SELECT MAX(idx) FROM nodes WHERE series=? AND level=0', (self.sid,)).fetchone()[0]
        return first[0], idx

    def walk(self, whole, edge, coarse=True):
        bounds = self._bounds()
        if bounds is None:
            return
        idx, last = bounds
        while idx <= last:
            width = 1
            level = 0
            if coarse:
                while idx % (width * FANOUT) == 0 and idx + width * FANOUT - 1 <= last:
                    level += 1
                    width *= FANOUT
            self._visit(level, idx // width, whole, edge)
            idx += width

    def _visit(self, level, idx, whole, edge):
        self.check()
        left, right, *fields = self._row(level, idx)
        if self.start <= left and right < self.end and whole(left, right, fields):
            return
        if level:
            for child in range(idx * FANOUT, (idx + 1) * FANOUT):
                self._visit(level - 1, child, whole, edge)
        else:
            if left >= self.end or right < self.start:
                return
            blob = self.db.execute('SELECT samples FROM chunks WHERE series=? AND idx=?',
                                   (self.sid, idx)).fetchone()[0]
            arr = unpack(blob)
            x = arr['x']
            a, b = x.searchsorted((self.start, self.end))
            if a < b:
                edge(x[a:b], arr['value'][a:b])


class _Envelope:
    def __init__(self, start, end, pixels):
        self.origin, self.span, self.pixels = start, end - start, pixels
        self.output = []
        self.pending = Summary()
        self.index = -1

    def _bucket(self, x):
        return (x - self.origin) * self.pixels // self.span

    def _add(self, index, stat):
        if index != self.index:
            self.flush()
            self.index = index
        # No moment math is needed for a waveform.
        if not self.pending.n:
            self.pending = stat
            return
        p = self.pending
        if (stat.lo, stat.lo_x) < (p.lo, p.lo_x):
            p.lo, p.lo_x = stat.lo, stat.lo_x
        if (-stat.hi, stat.hi_x) < (-p.hi, p.hi_x):
            p.hi, p.hi_x = stat.hi, stat.hi_x

    def whole(self, left, right, fields, transform):
        index = self._bucket(left)
        if index != self._bucket(right) or transform.coefficient is None:
            return False
        stat = Summary(*fields).affine(transform.coefficient)
        if stat is None:
            return False
        self._add(index, stat)
        return True

    def samples(self, x, y):
        if self.span <= np.iinfo(np.int64).max // self.pixels:
            buckets = (x - self.origin) * self.pixels // self.span
        else:
            buckets = np.fromiter((self._bucket(int(t)) for t in x), dtype=np.int64, count=len(x))
        edges = np.r_[0, np.flatnonzero(buckets[1:] != buckets[:-1]) + 1, len(x)]
        for a, b in zip(edges[:-1], edges[1:]):
            lo = a + y[a:b].argmin()
            hi = a + y[a:b].argmax()
            stat = Summary(1, float(y[lo]), float(y[hi]), int(x[lo]), int(x[hi]))
            self._add(int(buckets[a]), stat)

    def flush(self):
        p = self.pending
        if p.n:
            low, high = (p.lo_x, p.lo), (p.hi_x, p.hi)
            self.output.extend([low] if low == high else sorted((low, high)))
            self.pending = Summary()


class Query:
    def __init__(self, db, header, start, end, channels, transform):
        self.db, self.header = db, header
        self.start, self.end, self.channels = start, end, channels
        if transform is not None and not isinstance(transform, dict):
            raise ValueError('invalid transform specification')
        self.transform = transform
        self.transforms = {}
        self.scanned = 0
        self.deadline = time.monotonic() + QUERY_SECONDS

    def _check(self):
        if time.monotonic() > self.deadline:
            raise ValueError('query budget exceeded; zoom in')

    def _transform(self, channel, raw):
        key = channel, raw
        if key not in self.transforms:
            spec = self.transform
            if spec is not None and 'id' not in spec:
                spec = spec.get(channel, spec.get(str(channel)))
            self.transforms[key] = _Transform(spec, raw)
            self._check()
        return self.transforms[key]

    def _series(self, channel):
        if self.start == self.end:
            return
        # Seek both ends of the overlap. Per-channel valid segment extents
        # are disjoint and ordered by start and end, even after clock jumps.
        right = self.db.execute('SELECT x1 FROM series WHERE channel=? AND x0<? ORDER BY x0 DESC LIMIT 1',
                                (channel, self.end)).fetchone()
        if right is not None:
            yield from self.db.execute('''SELECT s.*,g.epoch,g.gap,g.anchor,g.sdk_segment
                FROM series s INDEXED BY series_time JOIN segments g ON g.id=s.segment
                WHERE s.channel=? AND s.x1 BETWEEN ? AND ? ORDER BY s.x1''',
                (channel, self.start, right[0]))

    def _samples(self, transform, y):
        if transform.coefficient is None:
            self.scanned += len(y)
            if self.scanned > MAX_TRANSFORM_SCAN:
                raise ValueError('transform query is too wide; zoom in or use an affine transform')
        result = transform.samples(y)
        self._check()
        return result

    def _base(self):
        unknown = self.header['unknown_time']
        bad = self.header['bad_frame'] + self.header['out_of_order']
        return dict(revision=self.header['revision'], unknown_time=unknown, invalid_records=bad,
                    complete=not (unknown or bad))

    def _channel_quality(self, channel):
        row = self.db.execute('SELECT unknown,invalid FROM channel_quality WHERE channel=?', (channel,)).fetchone()
        return tuple(row) if row is not None else (0, 0)

    def _domains(self, channel, found, empty):
        if not found:
            for raw in (False, True):
                if self.db.execute('SELECT 1 FROM series WHERE channel=? AND raw=? LIMIT 1',
                                   (channel, raw)).fetchone() is not None:
                    found[raw] = empty()
            if not found:
                found[False] = empty()
        return found.items()

    def waveform(self, pixels):
        result = self._base()
        result.update(channels=[], omitted_segments=0)
        for channel in self.channels:
            found = {}
            latest = {}
            emitted = 0
            for row in self._series(channel):
                raw = bool(row['raw'])
                transform = self._transform(channel, raw)
                segments = found.setdefault(raw, [])
                if emitted >= MAX_SEGMENTS:
                    # This is a lower bound: don't scan an arbitrarily
                    # fragmented history merely to count omissions.
                    result['omitted_segments'] += 1
                    result['complete'] = False
                    break
                fragments = []
                env = _Envelope(self.start, self.end, pixels)
                omitted = False

                def flush():
                    nonlocal env, omitted
                    env.flush()
                    if env.output:
                        if emitted + len(fragments) < MAX_SEGMENTS:
                            x, y = zip(*env.output)
                            fragments.append(dict(epoch=row['epoch'], segment=row['segment'],
                                                  sdk_segment=row['sdk_segment'], gap_before=bool(row['gap']),
                                                  x=[t / NS for t in x], y=list(y)))
                        else:
                            omitted = True
                    env = _Envelope(self.start, self.end, pixels)

                def edge(x, y):
                    calibrated = self._samples(transform, y)
                    valid = np.isfinite(calibrated)
                    if valid.all():
                        env.samples(x, calibrated)
                        return
                    result['complete'] = False
                    edges = np.r_[0, np.flatnonzero(valid[1:] != valid[:-1]) + 1, len(valid)]
                    for a, b in zip(edges[:-1], edges[1:]):
                        if omitted:
                            break
                        if valid[a]:
                            env.samples(x[a:b], calibrated[a:b])
                        else:
                            flush()

                nodes = _Nodes(self.db, row['id'], self.start, self.end, self._check)
                nodes.walk(lambda left, right, fields: omitted or env.whole(left, right, fields, transform),
                           edge, coarse=transform.coefficient is not None)
                # The numerical readout must not use an envelope extremum as the
                # final measurement. Read at most the last boundary chunk.
                bounds = nodes._bounds()
                if bounds is not None:
                    blob = self.db.execute('SELECT samples FROM chunks WHERE series=? AND idx=?',
                                           (row['id'], bounds[1])).fetchone()[0]
                    tail = unpack(blob)
                    position = int(tail['x'].searchsorted(self.end)) - 1
                    if position >= 0 and tail['x'][position] >= self.start:
                        value = self._samples(transform, tail['value'][position:position + 1])[0]
                        latest[raw] = ({'time': int(tail['x'][position]) / NS, 'value': float(value)}
                                       if np.isfinite(value) else None)
                flush()
                emitted += len(fragments)
                segments.extend(fragments)
                if omitted:
                    result['complete'] = False
                    result['omitted_segments'] += 1
                    break
            for raw, segments in self._domains(channel, found, list):
                transform = self._transform(channel, raw)
                unknown, invalid = self._channel_quality(channel)
                result['channels'].append(dict(channel=channel, raw=raw, unit=transform.unit,
                                               unknown_time=unknown, invalid_records=invalid, segments=segments,
                                               latest=latest.get(raw)))
        return result

    def statistics(self):
        result = self._base()
        result['channels'] = []
        for channel in self.channels:
            found = {}
            for row in self._series(channel):
                raw = bool(row['raw'])
                transform = self._transform(channel, raw)
                group = found.setdefault(raw, _Statistics())
                stats = Summary()
                first = last = None

                def add(summary, left, right):
                    nonlocal first, last
                    stats.add(summary)
                    if first is None:
                        first = left
                    last = right

                def whole(left, right, fields):
                    if transform.coefficient is None:
                        return False
                    summary = Summary(*fields).affine(transform.coefficient)
                    if summary is None:
                        return False
                    add(summary, left, right)
                    return True

                def edge(x, y):
                    y = self._samples(transform, y)
                    valid = np.isfinite(y)
                    if not valid.all():
                        group.invalid += len(y) - int(valid.sum())
                        x, y = x[valid], y[valid]
                    if len(y):
                        add(Summary.samples(x, y), int(x[0]), int(x[-1]))

                _Nodes(self.db, row['id'], self.start, self.end, self._check).walk(
                    whole, edge, coarse=transform.coefficient is not None)
                if stats.n:
                    group.summary.add(stats)
                    group.gaps += group.segments > 0 or (bool(row['gap']) and self.start <= row['anchor'])
                    group.segments += 1
                    group.span += last - first
            for raw, group in self._domains(channel, found, _Statistics):
                transform = self._transform(channel, raw)
                unknown, invalid = self._channel_quality(channel)
                complete = not (unknown or invalid or group.invalid or group.segments > 1 or group.gaps)
                result['channels'].append(dict(channel=channel, raw=raw, unit=transform.unit,
                    **group.summary.statistics(), span_s=group.span / NS if group.summary.n else None,
                    segments=group.segments, gaps=group.gaps,
                    complete=complete, timing_complete=complete, unknown_time=unknown,
                    invalid_records=invalid, invalid_transformed=group.invalid))
                result['complete'] &= complete
        return result


class _Statistics:
    def __init__(self):
        self.summary = Summary()
        self.segments = self.gaps = self.span = self.invalid = 0
