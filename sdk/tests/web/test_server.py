import csv
import io
from pathlib import Path
import sqlite3
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from uuid import uuid4

from fastapi.testclient import TestClient
from starlette.websockets import WebSocketDisconnect

from dvm_web.server import MAX_REQUEST, create_app
from dvm_web.storage import RecordingStore

from .web_fakes import CLIENT, REQUEST_CONFIG, eventually, measurement, operation


class ServerTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)
        self.data = self.directory / 'recordings'
        self.token = 'test-only-access'
        self.auth = {'Authorization': f'Bearer {self.token}'}
        self.owner = {**self.auth, 'X-DVM-Client': CLIENT}
        # Seed with a genuine on-disk capture, close it, then reopen without a device.
        store = RecordingStore(self.data)
        try:
            self.record = store.create('offline capture', {'requested_config': REQUEST_CONFIG})
            cfg = {'generation': 7, 'channels': 3, 'rate_mhz': 49_960}
            anchor = 1_700_000_000_000_000_000
            self.original = (-1.5, 7.5, 2.5)
            rows = tuple(measurement(v, relative=i * 10_000_000, received=anchor,
                                     channel=int(i == 1)) for i, v in enumerate(self.original))
            self.assertEqual(store.append(self.record, 0, rows, cfg), 3)
            store.finish(self.record)
        finally:
            store.close()
        app = create_app(self.data, token=self.token)
        self.store = app.state.instrument.store
        client = TestClient(app)
        self.client = client.__enter__()
        self.addCleanup(client.__exit__, None, None, None)
        self.url = f'/api/records/{self.record}'
        self.view = {'start': 0, 'end': .03, 'pixels': 16, 'channels': [0, 1]}

    def request(self, method, path, *, code=200, headers=None, **kwargs):
        res = self.client.request(method, path, headers=self.auth if headers is None else headers,
                                  **kwargs)
        self.assertEqual(res.status_code, code, res.text)
        return res

    def test_bearer_cookie_and_cross_origin_http_and_ws(self):
        self.request('GET', '/api/state', code=401, headers={})
        self.request('GET', '/api/state', code=401, headers={'Authorization': self.token})
        self.request('POST', '/api/login', code=401, headers={}, json={'token': 'wrong'})
        for origin in ('https://foreign.example', 'https://testserver', 'http://[invalid'):
            with self.subTest(origin=origin):
                self.request('GET', '/api/state', code=403, headers={**self.auth, 'Origin': origin})
        for headers in ({'Origin': 'http://testserver'}, {**self.auth, 'Origin': 'https://testserver'}):
            with self.assertRaises(WebSocketDisconnect) as exc:
                with self.client.websocket_connect('/api/live', headers=headers):
                    self.fail('unauthorized socket accepted')
            self.assertEqual(exc.exception.code, 1008)
        login = self.request('POST', '/api/login', headers={'Origin': 'http://testserver'},
                             json={'token': self.token})
        self.assertIn('HttpOnly', login.headers['set-cookie'])
        self.assertIn('samesite=strict', login.headers['set-cookie'].lower())
        state = self.request('GET', '/api/state', headers={}).json()
        self.assertEqual((state['state'], state['device']), ('offline', None))
        self.request('POST', '/api/control', code=403, headers={'Origin': 'http://foreign.example'},
                     json={'client_id': CLIENT})
        self.assertIsNone(self.request('GET', '/api/state', headers={}).json()['control_owner'])

    def test_offline_history_waveform_stats_csv_and_sqlite_backup(self):
        records = self.request('GET', '/api/records').json()
        self.assertEqual([r['id'] for r in records], [self.record])
        meta = self.request('GET', self.url).json()
        self.assertEqual((meta['status'], meta['records']), ('complete', 3))
        self.assertAlmostEqual(meta['display_end'], .02, places=7)
        self.assertTrue(meta['segments'])
        self.assertTrue(meta['epochs'])
        wave = self.request('POST', f'{self.url}/waveform', json=self.view).json()
        self.assertEqual(wave['revision'], meta['revision'])
        points = [[(x, y) for seg in chan['segments'] for x, y in zip(seg['x'], seg['y'])]
                  for chan in wave['channels']]
        self.assertEqual(points, [[(0, -1.5), (.02, 2.5)], [(.01, 7.5)]])
        stats = self.request('POST', f'{self.url}/statistics', json=self.view).json()['channels']
        self.assertEqual((stats[0]['count'], stats[0]['mean'], stats[0]['min'], stats[0]['max']),
                         (2, .5, -1.5, 2.5))
        self.assertEqual(stats[1]['count'], 1)
        self.assertIsNone(stats[1]['std'])
        csv_response = self.request('GET', f'{self.url}/csv')
        rows = list(csv.DictReader(io.StringIO(csv_response.text)))
        self.assertEqual([float(row['voltage_v']) for row in rows], list(self.original))
        backup = self.request('GET', f'{self.url}/download')
        path = self.directory / 'download.sqlite'
        path.write_bytes(backup.content)
        db = sqlite3.connect(path)
        try:
            self.assertEqual(db.execute('PRAGMA integrity_check').fetchone(), ('ok',))
            self.assertEqual(db.execute('SELECT id, records FROM recording').fetchone(),
                             (self.record, 3))
        finally:
            db.close()

    def test_query_bounds_and_record_path_are_enforced(self):
        for change in ({'end': 0}, {'end': '1'}, {'start': True}, {'end': 10**400},
                       {'pixels': 4097}, {'pixels': 0}, {'channels': []}, {'channels': [12]},
                       {'channels': [False]}, {'transform': {'id': 'does-not-exist'}}):
            with self.subTest(fields=list(change)):
                self.request('POST', f'{self.url}/waveform', code=400, json={**self.view, **change})
        self.request('POST', f'{self.url}/waveform', code=413, content=b'x' * (MAX_REQUEST + 1))
        self.request('GET', '/api/records/not-a-record', code=400)
        self.request('GET', f'/api/records/{uuid4().hex}', code=404)
        target_directory = self.directory / 'external'
        foreign = RecordingStore(target_directory)
        try:
            foreign_id = foreign.create('outside data directory', {})
            foreign.finish(foreign_id)
        finally:
            foreign.close()
        target = target_directory / f'{foreign_id}.sqlite'
        (self.data / f'{foreign_id}.sqlite').symlink_to(target)
        for suffix in ('', '/csv', '/download'):
            self.request('GET', f'/api/records/{foreign_id}{suffix}', code=404)
        self.assertEqual([r['id'] for r in self.request('GET', '/api/records').json()], [self.record])
        self.assertTrue(target.is_file())

    def test_control_takeover_and_delete_request_replay_offline(self):
        path = self.url
        mutation = {'request_id': str(uuid4())}
        self.request('DELETE', path, code=409, headers=self.owner, json=mutation)
        claim = self.request('POST', '/api/control', json={'client_id': CLIENT}).json()
        self.assertEqual(claim['control_owner'], CLIENT)
        self.request('POST', '/api/control', code=409, json={'client_id': 'other'})
        self.request('POST', '/api/control', json={'client_id': 'other', 'takeover': True})
        self.request('DELETE', path, code=409, headers=self.owner, json=mutation)
        owner = {**self.auth, 'X-DVM-Client': 'other'}
        self.request('POST', '/api/actions', code=409, headers=owner,
                     json=operation('start', config=REQUEST_CONFIG))
        job = self.request('DELETE', path, headers=owner, json=mutation).json()
        done = eventually(lambda: self.request('GET', f'/api/jobs/{job["id"]}').json(),
                          lambda j: j['status'] in {'succeeded', 'failed'})
        self.assertEqual(done['status'], 'succeeded', done)
        self.assertEqual(self.request('DELETE', path, headers=owner, json=mutation).json(), done)
        self.request('DELETE', f'/api/records/{uuid4().hex}', code=409, headers=owner, json=mutation)
        self.request('GET', path, code=404)
        active = self.store.create('active capture', {})
        active_url = f'/api/records/{active}'
        try:
            job = self.request('DELETE', active_url, headers=owner,
                               json={'request_id': str(uuid4())}).json()
            done = eventually(lambda: self.request('GET', f'/api/jobs/{job["id"]}').json(),
                              lambda j: j['status'] in {'succeeded', 'failed'})
            self.assertEqual(done['status'], 'failed', done)
            self.assertIn('active', done['error'])
            self.assertEqual(self.request('GET', active_url).json()['status'], 'recording')
        finally:
            self.store.finish(active, 'interrupted')

    def test_socket_serves_only_requested_snapshots_and_stays_open_on_bad_view(self):
        initial = self.request('POST', f'{self.url}/waveform', json=self.view).json()
        # Observe the real store, without replacing query logic or returning synthetic views.
        self.request('POST', '/api/login', headers={}, json={'token': self.token})
        with patch.object(self.store, 'waveform', wraps=self.store.waveform) as query:
            with self.client.websocket_connect('/api/live', headers={'Origin': 'http://testserver'}) as socket:
                socket.send_json([])
                self.assertIn('error', socket.receive_json())
                socket.send_json({'type': 'view', 'record_id': self.record,
                                  **self.view, 'follow': True, 'window_s': 10**400})
                self.assertIn('error', socket.receive_json())
                socket.send_json({'type': 'view', 'record_id': self.record, **self.view})
                self.assertEqual(socket.receive_json(), initial)
                socket.send_json({'type': 'view', 'record_id': self.record,
                                  **self.view, 'follow': True, 'window_s': .011})
                follow = socket.receive_json()
                self.assertEqual(follow['revision'], initial['revision'])
                self.assertAlmostEqual(follow['end'], .02, places=7)
                self.assertEqual([y for seg in follow['channels'][0]['segments'] for y in seg['y']], [2.5])
            self.assertEqual(query.call_count, 2)

    def test_live_view_bounds_dense_recording_without_streaming_originals(self):
        dense = self.store.create('dense recording', {})
        anchor = 1_700_000_000_000_000_000
        n = 10_000
        rows = tuple(measurement(8.0 if i == 41 else -4.0 if i == 2341 else .25,
                                 relative=i * 10_000, received=anchor)
                     for i in range(n))
        try:
            self.store.append(dense, 0, rows, {'generation': 13, 'channels': 1})
        finally:
            self.store.finish(dense)
        view = {'start': 0, 'end': .1, 'pixels': 32, 'channels': [0]}
        with self.client.websocket_connect('/api/live', headers=self.auth) as socket:
            socket.send_json({'type': 'view', 'record_id': dense, **view})
            result = socket.receive_json()
        segments = result['channels'][0]['segments']
        points = [y for seg in segments for y in seg['y']]
        self.assertLessEqual(len(points), 2 * view['pixels'] + 2 * len(segments))
        self.assertEqual((min(points), max(points)), (-4.0, 8.0))
        stats = self.request('POST', f'/api/records/{dense}/statistics', json=view).json()
        self.assertEqual(stats['channels'][0]['count'], n)

    def test_websocket_rejects_unsupported_or_oversized_frames(self):
        for opcode, body, code in (('binary', b'{}', 1003), ('text', 'x' * (MAX_REQUEST + 1), 1009)):
            with self.subTest(opcode=opcode):
                with self.assertRaises(WebSocketDisconnect) as exc:
                    with self.client.websocket_connect('/api/live', headers=self.auth) as socket:
                        if opcode == 'binary':
                            socket.send_bytes(body)
                        else:
                            socket.send_text(body)
                        socket.receive_json()
                self.assertEqual(exc.exception.code, code)
