from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Event
import unittest
from unittest.mock import patch

from fastapi.testclient import TestClient
import numpy as np

from dvm_sdk.measurement import Measurement
from dvm_web.server import create_app
from dvm_web.stability import analyze
from dvm_web import stability_math as calc
from dvm_web.storage import RecordingStore


def check():
    pass


class EstimatorTests(unittest.TestCase):
    def test_drift_and_allan_match_known_ramp(self):
        y = 10 + np.arange(6000)*2e-8
        data = calc.trend(y, 100, 10)
        self.assertAlmostEqual(data['slope'], 120e-6, places=12)
        self.assertAlmostEqual(data['head_tail'], 100e-6, places=12)
        self.assertAlmostEqual(data['block_peak_to_peak'], 100e-6, places=12)
        self.assertEqual(data['windows'], 6)
        x, values = data['deviation']
        self.assertEqual(len(x), len(values))
        self.assertEqual(x, sorted(set(x)))
        self.assertLessEqual(len(x), 2000)
        points = calc.allan(y, 100, check)['points']
        p = next(p for p in points if p['seconds'] == 1)
        self.assertAlmostEqual(p['deviation'], 2e-6 / np.sqrt(2), places=12)
        self.assertEqual(p['pairs'], 5801)
        self.assertEqual(points[-1]['windows'], 10)
        self.assertIsNone(calc.trend(y[:100], 100, 10)['head_tail'])

    def test_white_noise_averages_and_constant_is_zero(self):
        y = np.random.default_rng(3141).normal(0, 2e-6, 65536)
        points = calc.allan(y, 100, check)['points']
        self.assertAlmostEqual(points[0]['deviation']/2e-6, 1, delta=.04)
        p = next(p for p in points if p['seconds'] == 1)
        self.assertAlmostEqual(p['deviation']/2e-7, 1, delta=.12)
        self.assertTrue(all(p['deviation'] == 0 for p in calc.allan(np.ones(100), 10, check)['points']))

    def test_spectrum_and_bandlimited_peak_to_peak(self):
        fs = 512
        t = np.arange(fs*84)/fs
        y = 2 + 4e-6*np.sin(2*np.pi*50*t) + 3e-6*np.sin(2*np.pi*2*t)
        data = calc.spectrum(y, fs, (49,51), check)
        f, density = data['density']
        self.assertEqual(f[np.argmax(density)], 50)
        self.assertAlmostEqual(data['band']['rms'], 4e-6/np.sqrt(2), delta=2e-8)
        low = data['low_frequency']
        self.assertAlmostEqual(low['rms'], 3e-6/np.sqrt(2), delta=2e-8)
        self.assertAlmostEqual(low['peak_to_peak']['median'], 6e-6, delta=.2e-6)
        self.assertEqual(low['peak_to_peak']['windows'], 6)
        self.assertIn('带宽不足', calc.spectrum(np.ones(500), 5, (.1,10), check)['low_frequency']['error'])
        self.assertIn('记录太短', calc.spectrum(np.ones(1024), 500, (.1,10), check)['low_frequency']['error'])


class RecordingAnalysisTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)
        self.store = RecordingStore(self.dir)
        self.addCleanup(self.store.close)
        self.id = self.store.create('DUT', {})
        self.request = dict(start=0, end=99, channel=0)
        self.cfg = dict(channels=0x13, period_ns=12_000_000, rate_mhz=250_000,
                        generation=7, ch0_gain=1, auto_zero=False, pre_charge=False)

    def append(self, rels, *, epoch=0, cfg=None, gap=False, raw=False, gain=1, quality='valid'):
        rows = [Measurement(0, t, 1_000_000_000 + (t or 0), 0,
                            i if raw else None, None if raw else 2 + i*1e-6,
                            gain, False, gap and i==0) for i,t in enumerate(rels)]
        return self.store.append(self.id, epoch, tuple(rows), cfg or self.cfg, quality=quality)

    def test_catalogue_and_result_use_device_period_and_pin_committed_range(self):
        self.append([i*12_000_000 for i in range(100)])
        cat = analyze(self.store,self.id,self.request)
        self.assertEqual(len(cat['segments']),1)
        self.assertEqual(cat['end'], 1.188000001)
        self.append([i*12_000_000 for i in range(100,120)])
        result = analyze(self.store,self.id,{**self.request,'end':cat['end'],'series':cat['segments'][0]['series'],'start':.131})
        self.assertEqual(result['start'], .132)
        self.assertEqual(result['count'],89)
        self.assertAlmostEqual(result['sps'],1/.012)
        self.assertEqual((result['gain'],result['az'],result['pre_charge']), (1,False,False))
        self.assertAlmostEqual(result['data']['slope'], .005, places=11)

    def test_split_quality_epochs_and_raw_without_stitching(self):
        self.append([0,12_000_000])
        self.append([24_000_000,36_000_000],gap=True)
        self.append([48_000_000,60_000_000],quality='out_of_order')
        self.append([None])
        self.append([0,12_000_000,24_000_000],epoch=1,raw=True, cfg={**self.cfg,'raw':True})
        cat = analyze(self.store,self.id,self.request)
        self.assertEqual([s['raw'] for s in cat['segments']], [False,False,True])
        self.assertEqual((cat['unknown_time'],cat['invalid_records']), (1,2))
        for segment, n in zip(cat['segments'],(2,2,3)):
            r = analyze(self.store,self.id,{**self.request,'series':segment['series']})
            self.assertEqual(r['count'],n)
        with self.assertRaisesRegex(ValueError,'所选连续段'):
            analyze(self.store,self.id,{**self.request,'channel':1,'series':cat['segments'][0]['series']})

    def test_reject_hidden_hole_gain_change_unknown_timing_and_oversize(self):
        self.append([0,12_000_000,36_000_000])
        sid = analyze(self.store,self.id,self.request)['segments'][0]['series']
        with self.assertRaisesRegex(ValueError,'不等间隔'):
            analyze(self.store,self.id,{**self.request,'series':sid})
        self.append([48_000_000],gain=2)
        with self.assertRaisesRegex(ValueError,'档位'):
            analyze(self.store,self.id,{**self.request,'series':sid,'start':.035})
        with patch('dvm_web.stability.MAX_SAMPLES',2), self.assertRaisesRegex(ValueError,'超过 2'):
            analyze(self.store,self.id,{**self.request,'series':sid})
        self.append([60_000_000,72_000_000],cfg={'generation':8})
        last = analyze(self.store,self.id,self.request)['segments'][-1]
        self.assertIsNone(last['sps'])
        with self.assertRaisesRegex(ValueError,'采样周期'):
            analyze(self.store,self.id,{**self.request,'series':last['series']})

    def test_http_is_read_only_and_one_analysis_leaves_a_read_worker_available(self):
        self.append([0,12_000_000,24_000_000])
        self.store.finish(self.id)
        self.store.close()
        with TestClient(create_app(self.dir)) as client:
            url = f'/api/records/{self.id}/stability'
            cat = client.post(url,json=self.request).json()
            sid = cat['segments'][0]['series']
            self.assertEqual(client.post(url,json={**self.request,'series':sid}).json()['count'],3)
            self.assertEqual(client.post(url,json={**self.request,'series':True}).status_code,400)
            entered,release = Event(),Event()
            def slow(*args):
                entered.set()
                if not release.wait(3):
                    raise AssertionError('analysis was not released')
                return analyze(*args)
            with patch('dvm_web.stability.analyze',side_effect=slow), ThreadPoolExecutor(max_workers=1) as executor:
                run = executor.submit(client.post,url,json=self.request)
                try:
                    self.assertTrue(entered.wait(2))
                    self.assertEqual(client.post(url,json=self.request).status_code,409)
                    self.assertEqual(client.get(f'/api/records/{self.id}').json()['records'],3)
                finally:
                    release.set()
                self.assertEqual(run.result(timeout=3).status_code,200)

    def test_active_record_can_commit_while_analysis_keeps_its_selection(self):
        self.append([i*12_000_000 for i in range(100)])
        cat = analyze(self.store, self.id, self.request)
        req = {**self.request, 'end': cat['end'], 'series': cat['segments'][0]['series']}
        entered, release = Event(), Event()
        trend = calc.trend

        def compute(*args):
            entered.set()
            if not release.wait(3):
                raise AssertionError('analysis was not released')
            return trend(*args)

        with patch.object(calc, 'trend', side_effect=compute), ThreadPoolExecutor(max_workers=1) as executor:
            run = executor.submit(analyze, self.store, self.id, req)
            try:
                self.assertTrue(entered.wait(2))
                self.assertEqual(self.append([i*12_000_000 for i in range(100,120)]), 20)
                self.assertEqual(self.store.metadata(self.id)['records'], 120)
            finally:
                release.set()
            self.assertEqual(run.result(timeout=3)['count'], 100)
