"""Recording indexes, exact ROI and window envelopes against original samples."""
import csv
import io
import json
import math
import os
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

import numpy as np

from dvm_sdk.measurement import Measurement
from dvm_web import storage_query
from dvm_web.storage import RecordingStore
from dvm_web.storage_arrays import CHUNK_SIZE, unpack


NS = 1_000_000_000
RECEIVED = 1_798_000_000 * NS


def sample(t=0, y=0., *, ch=0, segment=0, rx=RECEIVED, raw=False, gap=False):
    return Measurement(segment, t, rx, ch, int(y) if raw else None, None if raw else float(y),
                       None if t is None else 1, False, gap)


class StorageTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.store = RecordingStore(self.root / 'db')
        self.addCleanup(lambda: self.store.close())
        self.key = self.store.create('record / ../ not a path', {'calibration': {'id': 5}})
        self.path = self.store.directory / f'{self.key}.sqlite'

    def append(self, rows, epoch=0, config=None, **kwargs):
        return self.store.append(self.key, epoch, tuple(rows), config or {}, **kwargs)

    def wave(self, start=0, end=100, **kwargs):
        return self.store.waveform(self.key, start, end, channels=(0,), **kwargs)

    def stats(self, start=0, end=100, **kwargs):
        return self.store.statistics(self.key, start, end, channels=(0,), **kwargs)

    def csv(self):
        return list(csv.DictReader(io.StringIO(''.join(self.store.export_csv(self.key)))))

    def test_empty_one_half_open_and_endpoint(self):
        self.assertEqual(self.append([]), 0)
        self.assertEqual(self.stats()['channels'][0]['count'], 0)
        self.assertIsNone(self.stats()['channels'][0]['rms'])
        self.assertEqual(self.wave()['channels'][0]['segments'], [])
        self.assertEqual(self.csv(), [])
        self.assertEqual(self.append([sample(72000, -2.5), sample(72003, 1.)]), 2)
        one = self.stats(0., 3e-9)['channels'][0]
        self.assertEqual((one['count'], one['min'], one['max'], one['mean'], one['rms'], one['std']),
                         (1, -2.5, -2.5, -2.5, 2.5, None))
        self.assertEqual(self.stats(3e-9, 3.5e-9)['channels'][0]['count'], 1)
        self.assertEqual(self.stats(0., 1e-10)['channels'][0]['count'], 1)
        self.assertEqual(self.stats(3.000001e-9, 1)['channels'][0]['count'], 0)
        self.assertEqual(self.stats(3e-9, 3e-9)['channels'][0]['count'], 0)
        self.assertEqual(self.stats(0, self.store.metadata(self.key)['display_end'])['channels'][0]['count'], 2)
        self.assertEqual([r['time_ns'] for r in self.csv()], ['72000', '72003'])

    def test_random_exact_roi_and_envelopes(self):
        rng = np.random.default_rng(3456)
        n = 29_000
        y = rng.uniform(-.1, .1, size=n) + 2.1
        y[[3, 322, 4096, 24001, n-1]] = [9., -25., 7., 28., -19.]
        x = np.cumsum(rng.integers(0, 4000, size=n), dtype=np.int64)
        x -= x[0]
        with closing(sqlite3.connect(self.path)) as db:
            self.assertEqual(db.execute('PRAGMA journal_mode').fetchone()[0], 'wal')
        for i in range(0, n, 277):
            self.append([sample(int(t), v) for t, v in zip(x[i:i+277], y[i:i+277])])
        for start, stop in [(0, int(x[-1]) + 1), (1, int(x[-1]) - 1), (int(x[-2]), int(x[-1]))] + [
                tuple(sorted(map(int, a))) for a in rng.integers(0, x[-1], (90, 2))]:
            valid = (x >= start) & (x < stop)
            observed = self.stats(start / NS, stop / NS)['channels'][0]
            expected = y[valid]
            self.assertEqual(observed['count'], len(expected))
            if len(expected):
                self.assertEqual(observed['min'], expected.min())
                self.assertEqual(observed['max'], expected.max())
                self.assertAlmostEqual(observed['mean'], float(expected.mean()), places=13)
                self.assertAlmostEqual(observed['rms'], math.sqrt(float(np.square(expected).mean())), places=13)
                if len(expected) > 1:
                    self.assertAlmostEqual(observed['std'], float(expected.std(ddof=1)), places=13)
            pixels = int(rng.integers(1, 250))
            buckets = (x[valid] - start) * pixels // (stop - start)
            expected_points = []
            for b in np.unique(buckets):
                sub_x, sub_y = x[valid][buckets == b], expected[buckets == b]
                low, high = int(sub_y.argmin()), int(sub_y.argmax())
                expected_points.extend(sorted(set((int(sub_x[i]), float(sub_y[i])) for i in (low, high))))
            actual_points = [(round(t * NS), v) for segment in
                             self.wave(start / NS, stop / NS, pixels=pixels)['channels'][0]['segments']
                             for t, v in zip(segment['x'], segment['y'])]
            self.assertEqual(actual_points, expected_points)
        with patch.object(storage_query, 'unpack', wraps=unpack) as decoder:
            self.store.metadata(self.key)
            self.store.list_records()
            self.stats(0, (int(x[-1])+1)/NS)
            self.assertEqual(decoder.call_count, 0)
            self.stats(1/NS, (int(x[-1])-1)/NS)
            self.assertEqual(decoder.call_count, 2)
        with closing(sqlite3.connect(self.path)) as db:
            self.assertGreater(db.execute('SELECT MAX(level) FROM nodes').fetchone()[0], 1)
            self.assertEqual(db.execute('PRAGMA synchronous').fetchone()[0], 2)

    def test_chunk_bounds_csv_order_and_atomic_rollback(self):
        n = CHUNK_SIZE * 2 + 31
        self.append([sample(i * 10, i / 16, ch=i % 2) for i in range(n)])
        with closing(sqlite3.connect(self.path)) as db:
            self.assertTrue(all(0 < len(unpack(row[0])) <= CHUNK_SIZE for row in db.execute('SELECT samples FROM chunks')))
        rows = self.csv()
        self.assertEqual([int(r['sequence']) for r in rows], list(range(n)))
        self.assertTrue(all(float(r['voltage_v']) == i / 16 and int(r['channel']) == i % 2
                            for i, r in enumerate(rows)))
        revision = self.store.metadata(self.key)['revision']
        with self.assertRaises(ValueError):
            self.append([sample((n + i) * 10) for i in range(CHUNK_SIZE)] + [sample(-1)])
        self.assertEqual(self.store.metadata(self.key)['revision'], revision)
        self.assertEqual(self.store.metadata(self.key)['records'], n)
        self.append([sample(n * 10, 10.)])
        self.assertEqual(self.csv()[-1]['sequence'], str(n))

    def test_shared_segment_anchor_unknown_quality_epoch_and_raw(self):
        self.append([sample(0, -2), sample(10, 8, ch=1), sample(20, 2), sample(30, 10, ch=1)])
        self.append([sample(None, 400, segment=4, gap=True), sample(None, -400, ch=1, segment=4)])
        self.append([sample(0, 888, segment=5, rx=RECEIVED+9*NS)], quality='out_of_order')
        self.append([sample(0, 1000, segment=5, rx=RECEIVED+9*NS)], quality='bad_frame')
        self.append([sample(90, 4, segment=6, rx=RECEIVED+NS, gap=True),
                     sample(190, 6, segment=6, rx=RECEIVED+NS)], config={'rate': 5})
        self.append([sample(0, 0xffffff, raw=True), sample(100, 143_784, raw=True)], epoch=1, config={'raw': True})
        metadata = self.store.metadata(self.key)
        self.assertEqual(metadata['metadata'], {'calibration': {'id': 5}})
        self.assertEqual(metadata['quality'], {'out_of_order': 1, 'bad_frame': 1})
        self.assertEqual(metadata['unknown_time'], 2)
        self.assertEqual(len(metadata['epochs']), 2)
        self.assertEqual(len(metadata['configs']), 3)
        self.assertEqual(len(metadata['segments']), 6)
        spec = {'id': 'current', 'parameters': {'resistance_ohm': 2.}}
        wave = self.store.waveform(self.key, 0, 2, pixels=10, channels=(0, 1), transform=spec)
        channel0 = next(c for c in wave['channels'] if not c['raw'] and c['channel'] == 0)
        raw = next(c for c in wave['channels'] if c['raw'])
        channel1 = next(c for c in wave['channels'] if c['channel'] == 1)
        self.assertEqual(channel0['unit'], 'A')
        self.assertEqual(raw['unit'], 'code')
        self.assertEqual(channel0['segments'][0]['x'], [0., 20e-9])
        self.assertEqual(channel1['segments'][0]['x'], [10e-9, 30e-9])
        self.assertEqual(channel0['segments'][1]['x'], [1., 1.0000001])
        self.assertEqual(raw['segments'][0]['y'], [0xffffff, 143_784])
        self.assertGreater(raw['segments'][0]['x'][0], 1.0000001)
        self.assertFalse(wave['complete'])
        a = self.stats(0, 2, transform=spec)['channels']
        self.assertEqual([(r['unit'],r['count'],r['min'],r['max']) for r in a],
                         [('A',4,-1.,3.),('code',2,143_784,0xffffff)])
        self.assertEqual(a[0]['span_s'], 120e-9)
        self.assertFalse(a[0]['timing_complete'])
        self.assertEqual(a[0]['unknown_time'], 1)
        rows = self.csv()
        self.assertEqual(rows[4]['display_time_ns'], '')
        self.assertEqual(rows[4]['voltage_v'], '400.0')
        self.assertEqual(rows[6]['quality'], 'out_of_order')
        self.assertEqual(rows[7]['quality'], 'bad_frame')
        self.assertEqual(rows[-1]['adc_code'], '143784')
        self.assertEqual(rows[-1]['voltage_v'], '')

    def test_fragmented_history_and_only_visible_query_work(self):
        n = 430
        self.append([sample(0, i, segment=i, rx=RECEIVED+i*NS, gap=i > 0) for i in range(n)])
        wave = self.wave(0, n, pixels=5)
        self.assertFalse(wave['complete'])
        self.assertGreater(wave['omitted_segments'], 0)
        self.assertEqual(len(wave['channels'][0]['segments']), 128)
        with patch.object(storage_query._Nodes, 'walk', autospec=True, side_effect=storage_query._Nodes.walk) as visits:
            self.assertEqual(self.wave(n-2, n, pixels=1)['channels'][0]['segments'][0]['y'], [n-2.])
            self.assertEqual(visits.call_count, 2)
        self.assertEqual(self.stats(0, n)['channels'][0]['count'], n)
        self.assertEqual(self.stats(0, n)['channels'][0]['span_s'], 0.)
        self.assertFalse(self.stats(0, n)['complete'])

    def test_transform_negative_nonaffine_and_overflow(self):
        self.append([sample(i*NS, y) for i, y in enumerate([-.2, 1., 4., -1., 2., -8., 0.])])
        tr = {'0': {'id': 'current', 'parameters': {'resistance_ohm': .5, 'output_scale': -3}, 'unit': 'my A'}}
        stats = self.stats(transform=tr)['channels'][0]
        self.assertEqual((stats['min'], stats['max'], stats['unit']), (-24., 48., 'my A'))
        wave = self.wave(transform=tr, pixels=1)['channels'][0]['segments'][0]
        self.assertEqual((wave['x'], wave['y']), ([2.,5.], [-24.,48.]))
        tr['0']['parameters'] = {'resistance_ohm': 1e-308}
        wave = self.wave(transform=tr, pixels=1)
        self.assertFalse(wave['complete'])
        stats = self.stats(transform=tr)['channels'][0]
        self.assertEqual((stats['count'], stats['invalid_transformed']), (4, 3))
        json.dumps(stats, allow_nan=False)

        def plugin(y, spec):
            y = np.square(y)
            y[y == 16.] = np.nan
            return y, 'squared'

        with patch('dvm_sdk.transforms.affine_transform', return_value=None), \
                patch('dvm_sdk.transforms.apply_transform', side_effect=plugin):
            wave = self.wave(transform={'id': 'mock'}, pixels=1)['channels'][0]
            self.assertEqual(wave['unit'], 'squared')
            self.assertEqual(len(wave['segments']), 2)
            exact = self.stats(transform={'id': 'mock'})['channels'][0]
            self.assertEqual((exact['count'], exact['min'], exact['max']), (6, 0., 64.))
            with patch.object(storage_query, 'MAX_TRANSFORM_SCAN', 3):
                with self.assertRaisesRegex(ValueError, 'zoom in'):
                    self.stats(transform={'id': 'mock'})
        with self.assertRaises(ValueError):
            self.wave(transform={'id': 'missing_extension'})

    def test_unknown_only_raw_and_query_deadline(self):
        self.append([sample(None, 123, raw=True), sample(None, 456, raw=True)])
        raw = self.stats(transform={'id': 'irrelevant-on-raw'})['channels'][0]
        self.assertEqual((raw['unit'], raw['count'], raw['unknown_time']), ('code', 0, 2))
        self.assertEqual(self.wave()['channels'][0]['segments'], [])
        self.append([sample(0, 123, raw=True)])
        with patch.object(storage_query, 'QUERY_SECONDS', -1):
            with self.assertRaisesRegex(ValueError, 'budget exceeded'):
                self.wave()
        self.assertEqual(self.wave()['channels'][0]['segments'][0]['y'], [123.])

    def test_canonical_npy_numpy_readable_and_header_checked(self):
        self.append([sample(30, 34), sample(40, 56)])
        with closing(sqlite3.connect(self.path)) as db:
            blob = db.execute('SELECT samples FROM chunks').fetchone()[0]
        reference = np.load(io.BytesIO(blob), allow_pickle=False)
        np.testing.assert_array_equal(unpack(blob), reference)
        for altered in (blob[:-1], b'?' + blob[1:], blob + b'0' * reference.dtype.itemsize):
            with self.assertRaises(ValueError):
                unpack(altered)

    def test_reopen_delete_private_paths_and_backup(self):
        self.append([sample(0, 4)])
        with self.assertRaises(RuntimeError):
            RecordingStore(self.store.directory)
        with self.assertRaises(RuntimeError):
            self.store.delete(self.key)
        for identifier in ('../foo', str(self.path), self.key.upper(), self.key + '\n'):
            with self.assertRaises(ValueError):
                self.store.metadata(identifier)
        foreign = self.store.directory / ('f'*32 + '.sqlite')
        with closing(sqlite3.connect(foreign)) as db, db:
            db.execute('CREATE TABLE foo(x)')
        symlink = self.store.directory / ('d'*32 + '.sqlite')
        symlink.symlink_to(self.path)
        hardlink = self.store.directory / ('e'*32 + '.sqlite')
        os.link(foreign, hardlink)
        for identifier in (foreign.stem, symlink.stem, hardlink.stem):
            with self.assertRaises(FileNotFoundError):
                self.store.delete(identifier)
        dest = self.root / 'snapshot.sqlite'
        dest.touch()
        self.store.backup(self.key, dest)
        self.append([sample(20, 6)])
        with closing(sqlite3.connect(dest)) as db:
            self.assertEqual(db.execute('SELECT records FROM recording').fetchone(), (1,))
            self.assertEqual(db.execute('PRAGMA integrity_check').fetchone(), ('ok',))
        with self.assertRaises(ValueError):
            self.store.backup(self.key, dest)
        self.store.close()
        with RecordingReopen(self.store.directory) as fresh:
            self.assertEqual(len(fresh.list_records()), 1)
            self.assertEqual(fresh.metadata(self.key)['status'], 'interrupted')
            self.assertEqual(fresh.metadata(self.key)['records'], 2)
            with self.assertRaises(RuntimeError):
                fresh.append(self.key, 0, (sample(100),), {})
            fresh.delete(self.key)
            self.assertEqual(fresh.list_records(), [])
            self.assertTrue(foreign.exists())

    def test_recover_committed_wal_after_abrupt_exit(self):
        path = self.root / 'crash'
        script = """
import os, sys
from pathlib import Path
from dvm_sdk.measurement import Measurement
from dvm_web.storage import RecordingStore
store = RecordingStore(Path(sys.argv[1]))
key = store.create('terminated process', {})
store.append(key, 0, (Measurement(0, 0, 100, 0, None, 1.5, 0, False, False),), {})
os._exit(0)
"""
        subprocess.run([sys.executable, '-W', 'error', '-c', script, str(path)],
                       check=True, timeout=10)
        self.assertEqual(len(list(path.glob('*.sqlite-wal'))), 1)
        with RecordingReopen(path) as reopened:
            row, = reopened.list_records()
            self.assertEqual((row['status'], row['records']), ('interrupted', 1))
            stats = reopened.statistics(row['id'], 0, 1, channels=(0,))['channels'][0]
            self.assertEqual((stats['count'], stats['mean']), (1, 1.5))

    def test_concurrent_writer_reader_and_csv_watermark(self):
        n = 900
        self.append([sample(i, 1.) for i in range(n)])
        stream = self.store.export_csv(self.key)
        self.addCleanup(stream.close)
        header = next(stream)
        started = threading.Event()
        written = threading.Event()
        original = storage_query._Nodes.walk

        def stalled(nodes, *args, **kwargs):
            started.set()
            if not written.wait(5):
                raise TimeoutError('writer did not commit during held snapshot')
            return original(nodes, *args, **kwargs)

        with ThreadPoolExecutor(max_workers=1) as worker:
            with patch.object(storage_query._Nodes, 'walk', stalled):
                pending = worker.submit(self.stats)
                self.assertTrue(started.wait(5))
                try:
                    self.append([sample(n + i, 2.) for i in range(n)])
                finally:
                    written.set()
                result = pending.result(timeout=5)
        self.assertEqual(result['channels'][0]['count'], n)
        self.assertEqual(self.stats()['channels'][0]['count'], 2*n)
        self.assertEqual(len(list(csv.DictReader(io.StringIO(header + ''.join(stream))))), n)
        self.store.finish(self.key)
        self.assertEqual(self.store.metadata(self.key)['status'], 'complete')
        self.store.delete(self.key)


class RecordingReopen:
    def __init__(self, path):
        self.store = RecordingStore(path)

    def __enter__(self):
        return self.store

    def __exit__(self, *args):
        self.store.close()
