"""Local DVM recordings. Integer display time is not hardware absolute time.

Each append atomically publishes its originals, segment boundaries, and summaries.
Series (segment/channel/domain) use ordinal-indexed fanout rollups, so interior
ROI blocks do not require decoding samples. Queries use a separate WAL snapshot.
"""
from __future__ import annotations

import csv
import fcntl
import io
import json
import math
import os
import re
import sqlite3
import threading
import time
import uuid
from contextlib import closing, contextmanager
from pathlib import Path

import numpy as np

from dvm_sdk.measurement import Measurement

from .storage_arrays import CHUNK_SIZE, FANOUT, SAMPLES, NS as _NS, STATS as _STATS, Summary, pack, unpack
from .storage_query import Query


_ID = re.compile(r'[a-f0-9]{32}\Z')
_APP_ID = 0x44564D31  # DVM1
_VERSION = 1
_MAX_TIME = (1 << 63) - 2  # reserve a tick for exclusive display endpoint
_METADATA_ROWS = 1024
_QUALITY = ('valid', 'out_of_order', 'bad_frame')
_SCHEMA = f'''
PRAGMA application_id={_APP_ID};
PRAGMA user_version={_VERSION};
CREATE TABLE recording (
    id TEXT PRIMARY KEY, name TEXT NOT NULL, created_ns INTEGER NOT NULL,
    status TEXT NOT NULL, metadata TEXT NOT NULL, records INTEGER NOT NULL DEFAULT 0,
    revision INTEGER NOT NULL DEFAULT 0, unknown_time INTEGER NOT NULL DEFAULT 0,
    bad_frame INTEGER NOT NULL DEFAULT 0, out_of_order INTEGER NOT NULL DEFAULT 0,
    gaps INTEGER NOT NULL DEFAULT 0, display_last INTEGER, origin INTEGER);
CREATE TABLE configs (id INTEGER PRIMARY KEY, config TEXT UNIQUE NOT NULL);
CREATE TABLE channel_quality (channel INTEGER PRIMARY KEY, unknown INTEGER, invalid INTEGER);
CREATE TABLE epochs (
    epoch INTEGER PRIMARY KEY, first_seq INTEGER NOT NULL, records INTEGER NOT NULL);
CREATE TABLE segments (
    id INTEGER PRIMARY KEY, epoch INTEGER NOT NULL, sdk_segment INTEGER NOT NULL,
    config INTEGER NOT NULL, quality TEXT NOT NULL, timed INTEGER NOT NULL, raw INTEGER NOT NULL,
    gap INTEGER NOT NULL, first_seq INTEGER NOT NULL, records INTEGER NOT NULL DEFAULT 0,
    received_ns INTEGER NOT NULL, anchor INTEGER, rel_first INTEGER, rel_last INTEGER,
    x_last INTEGER);
CREATE TABLE series (
    id INTEGER PRIMARY KEY, segment INTEGER NOT NULL, channel INTEGER NOT NULL,
    raw INTEGER NOT NULL, x0 INTEGER, x1 INTEGER, chunks INTEGER NOT NULL,
    UNIQUE(segment,channel,raw));
CREATE INDEX series_time ON series(channel,x1);
CREATE INDEX series_start ON series(channel,x0);
CREATE INDEX series_domains ON series(channel,raw);
CREATE TABLE blocks (id INTEGER PRIMARY KEY, first_seq INTEGER UNIQUE NOT NULL);
CREATE TABLE chunks (
    series INTEGER NOT NULL, idx INTEGER NOT NULL, block INTEGER NOT NULL,
    samples BLOB NOT NULL, PRIMARY KEY(series,idx));
CREATE INDEX chunks_block ON chunks(block);
CREATE TABLE nodes (
    series INTEGER NOT NULL, level INTEGER NOT NULL, idx INTEGER NOT NULL,
    t0 INTEGER NOT NULL, t1 INTEGER NOT NULL,
    n INTEGER NOT NULL, lo REAL NOT NULL, hi REAL NOT NULL,
    lo_x INTEGER NOT NULL, hi_x INTEGER NOT NULL, mean REAL NOT NULL, m2 REAL NOT NULL,
    PRIMARY KEY(series,level,idx));
CREATE INDEX nodes_time ON nodes(series,level,t1,idx);
'''


def _json(value):
    if not isinstance(value, dict):
        raise ValueError('metadata and config must be dictionaries')
    return json.dumps(value, allow_nan=False, sort_keys=True, separators=(',', ':'))


def _integer(value, low, high, label):
    if isinstance(value, bool) or not isinstance(value, int) or not low <= value <= high:
        raise ValueError(f'invalid {label}')
    return value


def _ns(value):
    if isinstance(value, bool) or not isinstance(value, (float, int)):
        raise ValueError('query bounds must be finite seconds')
    try:
        if math.isfinite(value):
            # Round-trip via the same float seconds used for waveform output.
            # Ceil strict fractional nanoseconds, not a float's multiply noise.
            if value >= _MAX_TIME / _NS:
                return _MAX_TIME + 1
            if value <= -_MAX_TIME / _NS:
                return -_MAX_TIME
            ns = round(value * _NS)
            return ns + (ns / _NS < value)
    except OverflowError:
        pass
    raise ValueError('query bounds must be finite seconds')


def _range(start, end, channels):
    lo, hi = _ns(start), _ns(end)
    if end < start:
        raise ValueError('end precedes start')
    if not isinstance(channels, (tuple, list)) or not 1 <= len(channels) <= 12:
        raise ValueError('channels must be a nonempty list of at most 12 channels')
    return lo, hi, tuple(dict.fromkeys(_integer(ch, 0, 11, 'channel') for ch in channels))


def _connection(path, write=False, create=False, shared=False):
    mode = 'rwc' if create else 'rw' if write else 'ro'
    db = sqlite3.connect(f'{path.as_uri()}?mode={mode}', uri=True, timeout=5, check_same_thread=not shared)
    try:
        db.row_factory = sqlite3.Row
        db.execute('PRAGMA trusted_schema=OFF')
        db.execute('PRAGMA cache_size=-4096')
        if write:
            db.execute('PRAGMA synchronous=FULL')
            db.execute('PRAGMA wal_autocheckpoint=4096')
        else:
            db.execute('PRAGMA query_only=ON')
        return db
    except BaseException:
        db.close()
        raise


def _ours(db):
    return (db.execute('PRAGMA application_id').fetchone()[0] == _APP_ID and
            db.execute('PRAGMA user_version').fetchone()[0] == _VERSION)


class RecordingStore:
    """One process owns a data directory. Readers do not hold the writer mutex."""

    def __init__(self, directory: Path | None = None):
        self.directory = Path(directory if directory is not None else Path.cwd()).resolve()
        self.directory.mkdir(parents=True, exist_ok=True)
        self._lock = threading.RLock()
        self._readers: dict[str, int] = {}
        self._writer = None
        self._owner = os.open(self.directory, os.O_RDONLY | os.O_DIRECTORY)
        try:
            try:
                fcntl.flock(self._owner, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError as exc:
                raise RuntimeError('recording directory already in use') from exc
            self._recover()
        except BaseException:
            os.close(self._owner)
            self._owner = None
            raise

    def _check_open(self):
        if self._owner is None:
            raise RuntimeError('recording store is closed')

    def _path(self, record_id):
        if not isinstance(record_id, str) or not _ID.fullmatch(record_id):
            raise ValueError('invalid recording ID')
        path = self.directory / f'{record_id}.sqlite'
        if (path.is_symlink() or not path.is_file() or path.stat().st_nlink != 1 or
                any(self._unsafe_sidecar(path, suffix) for suffix in ('-wal', '-shm', '-journal'))):
            raise FileNotFoundError(record_id)
        return path

    @staticmethod
    def _unsafe_sidecar(path, suffix):
        side = path.with_name(path.name + suffix)
        try:
            return side.is_symlink() or (side.exists() and
                                         (not side.is_file() or side.stat().st_nlink != 1))
        except FileNotFoundError:  # SQLite may remove a sidecar on last close.
            return False

    def _ids(self):
        return (p.stem for p in self.directory.glob('*.sqlite') if _ID.fullmatch(p.stem))

    @staticmethod
    def _header(db, record_id):
        if not _ours(db):
            raise FileNotFoundError(record_id)
        row = db.execute('SELECT * FROM recording WHERE id=?', (record_id,)).fetchone()
        if row is None:
            raise FileNotFoundError(record_id)
        return row

    def _recover(self):
        for record_id in self._ids():
            try:
                path = self._path(record_id)
                with closing(_connection(path)) as db:
                    header = self._header(db, record_id)
            except (sqlite3.DatabaseError, FileNotFoundError):
                continue
            if header['status'] == 'recording':
                with closing(_connection(path, write=True)) as db, db:
                    db.execute("UPDATE recording SET status='interrupted', revision=revision+1")

    @contextmanager
    def _lease(self, record_id):
        with self._lock:
            self._check_open()
            path = self._path(record_id)
            self._readers[record_id] = self._readers.get(record_id, 0) + 1
        try:
            yield path
        finally:
            with self._lock:
                self._readers[record_id] -= 1
                if not self._readers[record_id]:
                    del self._readers[record_id]

    @contextmanager
    def _snapshot(self, record_id):
        with self._lease(record_id) as path, closing(_connection(path)) as db:
            db.execute('BEGIN')
            yield db, self._header(db, record_id)

    def create(self, name: str, metadata: dict) -> str:
        if not isinstance(name, str) or len(name) > 512:
            raise ValueError('invalid recording name')
        meta = _json(metadata)
        with self._lock:
            self._check_open()
            record_id = uuid.uuid4().hex
            path = self.directory / f'{record_id}.sqlite'
            os.close(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600))
            try:
                with closing(_connection(path, write=True, create=True)) as db:
                    if db.execute('PRAGMA journal_mode=WAL').fetchone()[0] != 'wal':
                        raise RuntimeError('recording database requires SQLite WAL')
                    with db:
                        db.executescript('BEGIN;\n' + _SCHEMA)
                        db.execute('INSERT INTO recording(id,name,created_ns,status,metadata) '
                                   "VALUES(?,?,?,'recording',?)", (record_id, name, time.time_ns(), meta))
                os.fsync(self._owner)  # Persist directory entry independently of WAL sync.
            except BaseException:
                path.unlink(missing_ok=True)
                raise
            return record_id

    def _write_connection(self, path):
        # Keep one WAL connection open across batches; opening/closing the last
        # connection per batch could force opportunistic checkpoints on the hot path.
        if self._writer is not None and self._writer[0] != path:
            self._writer[1].close()
            self._writer = None
        if self._writer is None:
            self._writer = path, _connection(path, write=True, shared=True)
        return self._writer[1]

    def append(self, record_id: str, epoch: int, measurements: tuple[Measurement, ...],
               config: dict, *, quality: str = 'valid') -> int:
        """Return the count durably committed by this call (not the cumulative count)."""
        _integer(epoch, 0, _MAX_TIME, 'epoch')
        if quality not in _QUALITY:
            raise ValueError('invalid recording quality')
        config_json = _json(config)
        with self._lock:
            self._check_open()
            path = self._path(record_id)
            db = self._write_connection(path)
            with db:
                header = self._header(db, record_id)
                if header['status'] != 'recording':
                    raise RuntimeError('recording is not active')
                if not measurements:
                    return 0
                db.execute('INSERT OR IGNORE INTO configs(config) VALUES(?)', (config_json,))
                config_id = db.execute('SELECT id FROM configs WHERE config=?', (config_json,)).fetchone()[0]
                writer = _Append(db, header, epoch, config_id, quality)
                for offset in range(0, len(measurements), CHUNK_SIZE):
                    writer.block(measurements[offset:offset + CHUNK_SIZE])
                writer.finish(len(measurements))
        return len(measurements)

    def finish(self, record_id: str, status: str = 'complete'):
        if status not in ('complete', 'interrupted', 'error', 'failed', 'incomplete'):
            raise ValueError('invalid final recording status')
        with self._lock:
            self._check_open()
            path = self._path(record_id)
            db = self._write_connection(path)
            with db:
                header = self._header(db, record_id)
                if header['status'] != status:
                    if header['status'] != 'recording':
                        raise RuntimeError('recording is not active')
                    db.execute('UPDATE recording SET status=?,revision=revision+1', (status,))
            db.close()
            self._writer = None

    @staticmethod
    def _info(row, path):
        result = {k: row[k] for k in ('id', 'name', 'created_ns', 'status', 'records',
                                     'revision', 'unknown_time', 'gaps')}
        result['quality'] = {k: row[k] for k in ('bad_frame', 'out_of_order')}
        result['display_end'] = _display_end(row['display_last'])
        result['bytes'] = path.stat().st_size
        try:
            result['bytes'] += path.with_name(path.name + '-wal').stat().st_size
        except FileNotFoundError:
            pass
        return result

    def list_records(self):
        self._check_open()
        records = []
        for record_id in self._ids():
            try:
                with self._snapshot(record_id) as (_, row):
                    records.append(self._info(row, self.directory / f'{record_id}.sqlite'))
            except (FileNotFoundError, sqlite3.DatabaseError):
                continue
        return sorted(records, key=lambda item: (item['created_ns'], item['id']), reverse=True)

    def metadata(self, record_id: str):
        with self._snapshot(record_id) as (db, row):
            result = self._info(row, self.directory / f'{record_id}.sqlite')
            result['metadata'] = json.loads(row['metadata'])
            result['metadata_complete'] = True
            for table, key in (('epochs', 'epoch'), ('segments', 'id'), ('configs', 'id')):
                rows = [dict(r) for r in db.execute(f'SELECT * FROM {table} ORDER BY {key} LIMIT ?',
                                                   (_METADATA_ROWS + 1,))]
                if len(rows) > _METADATA_ROWS:
                    result['metadata_complete'] = False
                result[table] = rows[:_METADATA_ROWS]
            for cfg in result['configs']:
                cfg['config'] = json.loads(cfg['config'])
            for seg in result['segments']:
                seg['segment'] = seg['id']
                seg['start'] = None if seg['anchor'] is None else seg['anchor'] / _NS
                seg['end'] = None if seg['x_last'] is None else _display_end(seg['x_last'])
            return result

    def waveform(self, record_id: str, start: float, end: float, pixels: int = 1200,
                 channels=(0, 1), transform=None):
        lo, hi, channels = _range(start, end, channels)
        _integer(pixels, 1, 4096, 'pixels')
        with self._snapshot(record_id) as (db, header):
            query = Query(db, header, lo, hi, channels, transform)
            result = query.waveform(pixels)
            result.update(start=start, end=end)
            return result

    def statistics(self, record_id: str, start: float, end: float, channels=(0, 1), transform=None):
        lo, hi, channels = _range(start, end, channels)
        with self._snapshot(record_id) as (db, header):
            return Query(db, header, lo, hi, channels, transform).statistics()

    def export_csv(self, record_id: str):
        """Immutable append watermark, with no read transaction held across yields."""
        with self._lease(record_id) as path:
            with closing(_connection(path)) as db:
                db.execute('BEGIN')
                self._header(db, record_id)
                last = db.execute('SELECT COALESCE(MAX(id),0) FROM blocks').fetchone()[0]
            out = io.StringIO(newline='')
            csv_writer = csv.writer(out, lineterminator='\r\n')
            csv_writer.writerow(('sequence', 'epoch', 'segment', 'sdk_segment', 'config_id',
                                 'channel', 'time_ns', 'display_time_ns', 'host_received_ns',
                                 'adc_code', 'voltage_v', 'gain', 'auto_zero', 'gap_before', 'quality'))
            yield _drain(out)
            block = 0
            while block < last:
                with closing(_connection(path)) as db:
                    rows = db.execute('SELECT id FROM blocks WHERE id>? AND id<=? ORDER BY id LIMIT 1',
                                      (block, last)).fetchone()
                    if rows is None:
                        break
                    block = rows[0]
                    records = _csv_block(db, block)
                csv_writer.writerows(records)
                yield _drain(out)

    def backup(self, record_id: str, destination: Path):
        """Write a transactionally consistent SQLite snapshot to a trusted output path."""
        destination = Path(destination).absolute()
        with self._lease(record_id) as source_path:
            # The HTTP layer creates a private empty temporary file. Also allow
            # a new path, but never clobber an existing database or follow a link.
            if (destination.is_symlink() or
                    destination.resolve().parent == self.directory and _ID.fullmatch(destination.stem) or
                    any(destination.with_name(destination.name + suffix).exists() or
                        self._unsafe_sidecar(destination, suffix) for suffix in ('-wal', '-shm', '-journal'))):
                raise ValueError('backup cannot replace a recording or database sidecar')
            fd = os.open(destination, os.O_RDONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
            try:
                if not destination.is_file() or os.fstat(fd).st_size or os.fstat(fd).st_nlink != 1:
                    raise ValueError('backup requires a new or empty regular file')
                with closing(_connection(source_path)) as source:
                    source.execute('BEGIN')
                    self._header(source, record_id)
                    with closing(_connection(destination, write=True)) as target:
                        source.backup(target)
                        target.execute('PRAGMA journal_mode=DELETE')
            finally:
                os.close(fd)

    def delete(self, record_id: str):
        with self._lock:
            self._check_open()
            path = self._path(record_id)
            if self._readers.get(record_id):
                raise RuntimeError('recording is in use')
            with closing(_connection(path)) as db:
                if self._header(db, record_id)['status'] == 'recording':
                    raise RuntimeError('cannot delete an active recording')
            if self._writer is not None and self._writer[0] == path:
                self._writer[1].close()
                self._writer = None
            # Do not leave a visible main file without its committed WAL if
            # the process dies partway through deletion.
            path.unlink()
            os.fsync(self._owner)
            for suffix in ('-wal', '-shm', '-journal'):
                path.with_name(path.name + suffix).unlink(missing_ok=True)
            os.fsync(self._owner)

    def close(self):
        with self._lock:
            if self._owner is not None:
                if self._readers:
                    raise RuntimeError('recording queries still active')
                if self._writer is not None:
                    self._writer[1].close()
                    self._writer = None
                os.close(self._owner)
                self._owner = None


def _display_end(last):
    if last is None:
        return 0.
    return max((last + 1) / _NS, math.nextafter(last / _NS, math.inf))


def _drain(out):
    result = out.getvalue()
    out.seek(0)
    out.truncate()
    return result


def _csv_block(db, block):
    result = []
    for row in db.execute('''SELECT c.samples,s.channel,s.raw,g.epoch,g.id,g.sdk_segment,
                                   g.config,g.quality FROM chunks c
        JOIN series s ON s.id=c.series JOIN segments g ON g.id=s.segment WHERE c.block=?''', (block,)):
        raw = row['raw']
        for seq, rel, x, received, value, gain, az, gap in unpack(row['samples']).tolist():
            result.append((seq, row['epoch'], row['id'], row['sdk_segment'], row['config'], row['channel'],
                           None if rel < 0 else rel, None if x < 0 else x, received,
                           int(value) if raw else None, None if raw else value,
                           None if gain < 0 else gain, None if az < 0 else az, int(gap), row['quality']))
    result.sort(key=lambda record: record[0])
    return result


class _Append:
    def __init__(self, db, header, epoch, config, quality):
        self.db, self.epoch, self.config, self.quality = db, epoch, config, quality
        self.seq = header['records']
        self.origin, self.display_last = header['origin'], header['display_last']
        self.unknown = self.gaps = 0
        self.counts = {}
        current = db.execute('SELECT * FROM segments ORDER BY id DESC LIMIT 1').fetchone()
        self.segment = dict(current) if current is not None else None
        if self.segment is not None and epoch < self.segment['epoch']:
            raise ValueError('recording epochs must be nondecreasing')
        self.sources = {}

    def _flush_source(self, source):
        if source['rows']:
            arr = np.array(source['rows'], dtype=SAMPLES)
            source['rows'].clear()
            idx = source['chunks']
            sid = source['id']
            source['chunks'] += 1
            self.db.execute('INSERT INTO chunks VALUES(?,?,?,?)', (sid, idx, self.block_id, pack(arr)))
            if self.quality == 'valid' and arr['x'][0] >= 0:
                left, right = int(arr['x'][0]), int(arr['x'][-1])
                if source['x0'] is None:
                    source['x0'] = left
                source['x1'] = right
                self._summarize(sid, idx, left, right, Summary.samples(arr['x'], arr['value']))

    def _summarize(self, sid, idx, left, right, stats):
        level = 0
        while True:
            self.db.execute('INSERT INTO nodes VALUES(?,?,?,?,?,?,?,?,?,?,?,?)',
                            (sid, level, idx, left, right, *stats.fields()))
            if idx % FANOUT != FANOUT - 1:
                break
            stats = Summary()
            for index, row in enumerate(self.db.execute(
                    f'SELECT t0,t1,{_STATS} FROM nodes WHERE series=? AND level=? AND idx BETWEEN ? AND ? ORDER BY idx',
                    (sid, level, idx - FANOUT + 1, idx))):
                if not index:
                    left = row[0]
                right = row[1]
                stats.add(Summary(*tuple(row)[2:]))
            idx //= FANOUT
            level += 1

    def _flush(self):
        if not self.sources:
            return
        for source in self.sources.values():
            self._flush_source(source)
            self.db.execute('UPDATE series SET x0=?,x1=?,chunks=? WHERE id=?',
                            (source['x0'], source['x1'], source['chunks'], source['id']))
        seg = self.segment
        self.db.execute('UPDATE segments SET records=?,rel_last=?,x_last=? WHERE id=?',
                        (seg['records'], seg['rel_last'], seg['x_last'], seg['id']))
        self.sources.clear()

    def _begin(self, rel, received, m, raw):
        self._flush()
        # Known relative timing survives pauses/gaps, but only within each
        # segment. Reception anchors are approximate and clamped against
        # overlap; no precise acquisition delay is inferred across boundaries.
        if rel is None:
            anchor = None
        else:
            if self.origin is None and self.quality == 'valid':
                self.origin = received
            anchor = max(0 if self.origin is None else received - self.origin,
                         0 if self.display_last is None else self.display_last + 1)
            _integer(anchor, 0, _MAX_TIME, 'display time')
        fields = dict(epoch=self.epoch, sdk_segment=m.segment, config=self.config, quality=self.quality,
                      timed=int(rel is not None), raw=int(raw), gap=int(m.gap_before), first_seq=self.seq,
                      received_ns=received, anchor=anchor, rel_first=rel, rel_last=rel, x_last=None)
        names = ','.join(fields)
        seg_id = self.db.execute(f'INSERT INTO segments({names}) VALUES({",".join("?" for _ in fields)})',
                                 tuple(fields.values())).lastrowid
        self.segment = dict(fields, id=seg_id, records=0)

    def _source(self, channel, raw):
        key = channel, raw
        if key not in self.sources:
            seg = self.segment['id']
            row = self.db.execute('SELECT * FROM series WHERE segment=? AND channel=? AND raw=?',
                                  (seg, channel, raw)).fetchone()
            if row is None:
                ref = self.db.execute('INSERT INTO series(segment,channel,raw,chunks) VALUES(?,?,?,0)',
                                      (seg, channel, raw)).lastrowid
                row = dict(id=ref, chunks=0, x0=None, x1=None)
            self.sources[key] = dict(row, rows=[])
        return self.sources[key]['rows']

    def block(self, measurements):
        self.block_id = self.db.execute('INSERT INTO blocks(first_seq) VALUES(?)', (self.seq,)).lastrowid
        for m in measurements:
            rel = m.time_ns
            if rel is not None:
                _integer(rel, 0, _MAX_TIME, 'sample time')
            received = _integer(m.host_received_ns, 0, _MAX_TIME, 'reception time')
            channel = _integer(m.channel, 0, 11, 'channel')
            _integer(m.segment, 0, _MAX_TIME, 'SDK segment')
            raw = m.adc_code is not None
            if raw:
                value = _integer(m.adc_code, 0, 0xffffff, 'ADC code')
                if m.voltage_v is not None:
                    raise ValueError('RAW sample cannot include voltage')
            else:
                value = m.voltage_v
                if not isinstance(value, (int, float)) or not math.isfinite(value):
                    raise ValueError('voltage sample requires a finite value')
            gain = -1 if m.gain is None else _integer(m.gain, 0, 2, 'gain')
            if (m.auto_zero is not None and not isinstance(m.auto_zero, bool) or
                    not isinstance(m.gap_before, bool)):
                raise ValueError('invalid sample flags')
            az = -1 if m.auto_zero is None else int(m.auto_zero)
            seg = self.segment
            if (seg is None or seg['epoch'] != self.epoch or seg['sdk_segment'] != m.segment or
                    seg['config'] != self.config or seg['raw'] != raw or seg['quality'] != self.quality or
                    seg['timed'] != (rel is not None) or m.gap_before or
                    (rel is not None and rel < seg['rel_last'])):
                self._begin(rel, received, m, raw)
                seg = self.segment
            if rel is None or self.quality != 'valid':
                counts = self.counts.setdefault(channel, [0, 0])
                counts[0] += rel is None
                counts[1] += self.quality != 'valid'
            if rel is None:
                x = -1
                self.unknown += 1
            else:
                x = _integer(seg['anchor'] + (rel - seg['rel_first']), 0, _MAX_TIME, 'display time')
                seg['x_last'] = x
                if self.quality == 'valid':
                    self.display_last = x
            seg['rel_last'] = rel
            seg['records'] += 1
            self.gaps += bool(m.gap_before)
            self._source(channel, raw).append((self.seq, -1 if rel is None else rel, x,
                                               received, value, gain, az, m.gap_before))
            self.seq += 1
        self._flush()

    def finish(self, count):
        self.db.executemany('INSERT INTO channel_quality VALUES(?,?,?) ON CONFLICT(channel) '
                            'DO UPDATE SET unknown=unknown+excluded.unknown, invalid=invalid+excluded.invalid',
                            ((ch, *counts) for ch, counts in self.counts.items()))
        self.db.execute('INSERT INTO epochs VALUES(?,?,?) ON CONFLICT(epoch) DO UPDATE SET records=records+excluded.records',
                        (self.epoch, self.seq - count, count))
        self.db.execute('''UPDATE recording SET records=?, revision=revision+1, unknown_time=unknown_time+?,
                           bad_frame=bad_frame+?, out_of_order=out_of_order+?, gaps=gaps+?, display_last=?, origin=?''',
                        (self.seq, self.unknown, count if self.quality == 'bad_frame' else 0,
                         count if self.quality == 'out_of_order' else 0, self.gaps, self.display_last, self.origin))
