"""Read-only stability queries over committed recording data, not plot summaries."""
import json
import time

import numpy as np

from . import stability_math
from .storage import _range
from .storage_arrays import NS, unpack

MAX_SAMPLES = 1_048_576
MAX_SEGMENTS = 128
ANALYSIS_SECONDS = 4


def _number(value, name, minimum=0, limit=1e9):
    if type(value) not in (float, int) or not minimum <= value <= limit:
        raise ValueError(f'{name} 超出范围')
    return value


def _catalogue(db, channel, lo, hi, check):
    """Use the existing time and level-0 indexes for timed valid series."""
    right = db.execute('SELECT x1 FROM series WHERE channel=? AND x0<? ORDER BY x0 DESC LIMIT 1',
                       (channel, hi)).fetchone()
    if right is None:
        return
    for row in db.execute('''SELECT s.id,s.segment,s.raw,s.x0,s.x1,g.epoch,g.gap,c.config
        FROM series s INDEXED BY series_time JOIN segments g ON g.id=s.segment
        JOIN configs c ON g.config=c.id WHERE s.channel=? AND s.x1 BETWEEN ? AND ? ORDER BY s.x1''',
                          (channel, lo, right[0])):
        check()
        cfg = json.loads(row['config'])
        period = cfg.get('period_ns')
        timed = type(period) is int and period > 0
        start, end = max(lo, row['x0']), min(hi, row['x1']+1)
        yield dict(series=row['id'], segment=row['segment'], epoch=row['epoch'], raw=bool(row['raw']),
                   start=start/NS, end=end/NS, gap=bool(row['gap']),
                   period_ns=period if timed else None, sps=NS/period if timed else None,
                   gain=cfg.get(f'ch{channel}_gain'), az=cfg.get('auto_zero'),
                   pre_charge=cfg.get('pre_charge'), generation=cfg.get('generation'))


def _samples(db, sid, lo, hi, period, check):
    groups = []
    count = 0
    previous = gain = az = first = last = None
    # First/last candidates by indexed end time, then read only those chunks.
    seek = '''SELECT idx FROM nodes INDEXED BY nodes_time
              WHERE series=? AND level=0 AND t1>=? ORDER BY t1 LIMIT 1'''
    left = db.execute(seek, (sid, lo)).fetchone()
    if left is None:
        raise ValueError('连续有效样本不足（至少 2 个）')
    right = db.execute(seek, (sid, hi)).fetchone()
    right = right[0] if right is not None else 2**63 - 1
    for row in db.execute('''SELECT samples FROM chunks WHERE series=? AND idx BETWEEN ? AND ?
                            ORDER BY idx''', (sid, left[0], right)):
        check()
        chunk = unpack(row[0])
        start, end = np.searchsorted(chunk['x'], [lo, hi])
        chunk = chunk[start:end]
        if not len(chunk):
            continue
        count += len(chunk)
        if count > MAX_SAMPLES:
            raise ValueError(f'区间超过 {MAX_SAMPLES} 个样本，请缩小范围')
        x = chunk['time']
        if previous is None:
            gain, az = int(chunk['gain'][0]), int(chunk['az'][0])
            first = int(chunk['x'][0])
        if (np.any(np.abs(np.diff(x)-period) > 1) or
                previous is not None and abs(int(x[0])-previous-period) > 1 or
                np.any(chunk['gap'][1 if previous is None else 0:])):
            raise ValueError('区间内存在缺样或不等间隔，不能作为连续段分析')
        if np.any(chunk['gain'] != gain) or np.any(chunk['az'] != az):
            raise ValueError('区间内档位或 AZ 状态改变，请缩小范围')
        previous = int(x[-1])
        last = int(chunk['x'][-1])
        groups.append(chunk['value'].copy())
    if count < 2:
        raise ValueError('连续有效样本不足（至少 2 个）')
    return np.concatenate(groups), first, last, None if gain < 0 else gain, None if az < 0 else bool(az)


def analyze(store, record_id, request):
    """List usable segments, or analyze exactly one selected segment."""
    lo, hi, (channel,) = _range(request.get('start'), request.get('end'), [request.get('channel')])
    if channel not in (0, 1) or lo >= hi:
        raise ValueError('请选择 CH0/CH1 和有效时间范围')
    deadline = time.monotonic() + ANALYSIS_SECONDS

    def check():
        if time.monotonic() > deadline:
            raise ValueError('分析超过计算时限，请缩小范围')

    sid = request.get('series')
    method = request.get('method', 'trend')
    if method not in ('trend', 'allan', 'spectrum') or sid is not None and (type(sid) is not int or not 0 < sid < 2**63):
        raise ValueError('无效的分析项目或连续段')
    window = _number(request.get('window', 1), '平均时间', .001, 86400)
    band = (_number(request.get('low', .1), '频带下限'), _number(request.get('high', 10), '频带上限'))
    if band[1] <= band[0]:
        raise ValueError('频带上限必须大于下限')
    with store._snapshot(record_id) as (db, header):
        result = dict(revision=header['revision'], channel=channel)
        if sid is None:
            # A pending/active recording can append after this snapshot. Pin
            # future tab requests to the last committed sample at selection.
            if header['display_last'] is not None:
                hi = min(hi, header['display_last'] + 1)
            unknown = db.execute('SELECT unknown,invalid FROM channel_quality WHERE channel=?', (channel,)).fetchone()
            segments = []
            for segment in _catalogue(db, channel, lo, hi, check) if hi > lo else ():
                if len(segments) >= MAX_SEGMENTS:
                    raise ValueError(f'范围内超过 {MAX_SEGMENTS} 个连续段，请缩小范围')
                segments.append(segment)
            return dict(**result, end=hi/NS, segments=segments, unknown_time=unknown[0] if unknown else 0,
                        invalid_records=unknown[1] if unknown else 0)
        # Where a series is already selected, seek it directly without rescanning
        # all segments in the range or holding the WAL snapshot during the FFT.
        row = db.execute('''SELECT s.id,s.segment,s.raw,s.x0,s.x1,g.epoch,g.gap,c.config
            FROM series s JOIN segments g ON g.id=s.segment JOIN configs c ON g.config=c.id
            WHERE s.id=? AND s.channel=? AND s.x1>=? AND s.x0<?''', (sid, channel, lo, hi)).fetchone()
        if row is None:
            raise ValueError('所选连续段不在查询范围内')
        cfg = json.loads(row['config'])
        period = cfg.get('period_ns')
        if type(period) is not int or not 0 < period <= NS*86400:
            raise ValueError('所选连续段没有有效的设备采样周期')
        y, first, last, gain, az = _samples(db, sid, lo, hi, period, check)
    fs = NS / period
    if method == 'trend':
        data = stability_math.trend(y, fs, window)
    elif method == 'allan':
        data = stability_math.allan(y, fs, check)
    else:
        data = stability_math.spectrum(y, fs, band, check)
    check()
    return dict(**result, data=data, method=method, series=sid, segment=row['segment'], epoch=row['epoch'],
                raw=bool(row['raw']), count=len(y), sps=fs, span_s=(len(y)-1)/fs,
                start=first/NS, end=(last+1)/NS, gain=gain, az=az,
                pre_charge=cfg.get('pre_charge'), generation=cfg.get('generation'))
