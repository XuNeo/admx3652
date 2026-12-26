from dataclasses import asdict
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock

from fastapi.testclient import TestClient
from dvm_sdk import SAMPLING_RATES
from dvm_web.server import create_app
from dvm_web.calibration import run_calibration
from .test_calibration_workflow import FakeSession


class RateMetadataTests(unittest.TestCase):
    def test_authenticated_read_only_presets_need_no_device_or_control(self):
        owner = Mock()
        with TemporaryDirectory() as temp:
            app = create_app(Path(temp), token='rate-test-only', instrument=owner)
            with TestClient(app) as client:
                self.assertEqual(client.get('/api/rates').status_code, 401)
                response = client.get('/api/rates', headers={'Authorization': 'Bearer rate-test-only'})
                self.assertEqual(response.status_code, 200)
                self.assertEqual(response.json(), [asdict(rate) for rate in SAMPLING_RATES])
                self.assertEqual(response.headers['cache-control'], 'no-store')
            self.assertEqual([call[0] for call in owner.method_calls], ['start', 'close'])

    def test_control_header_and_invalid_credentials_cannot_bypass_authentication(self):
        owner = Mock()
        with TemporaryDirectory() as temp:
            with TestClient(create_app(Path(temp), token='rate-test-only', instrument=owner)) as client:
                for headers in ({'X-DVM-Client': 'claimed-client'},
                                {'Authorization': 'Bearer incorrect'},
                                {'Cookie': 'dvm_session=incorrect'}):
                    with self.subTest(headers=headers):
                        response = client.get('/api/rates', headers=headers)
                        self.assertEqual(response.status_code, 401)
                self.assertEqual(client.get('/api/rates?token=rate-test-only').status_code, 401)
            self.assertEqual([call[0] for call in owner.method_calls], ['start', 'close'])

    def test_cookie_session_reads_metadata_without_claiming_control(self):
        owner = Mock()
        with TemporaryDirectory() as temp:
            with TestClient(create_app(Path(temp), token='rate-test-only', instrument=owner)) as client:
                login = client.post('/api/login', json={'token': 'rate-test-only'},
                                    headers={'Origin': 'http://testserver'})
                self.assertEqual(login.status_code, 200)
                self.assertIn('HttpOnly', login.headers['set-cookie'])
                response = client.get('/api/rates', headers={'Origin': 'http://testserver'})
                self.assertEqual(response.status_code, 200)
                self.assertEqual(response.json(), [asdict(rate) for rate in SAMPLING_RATES])
            self.assertEqual([call[0] for call in owner.method_calls], ['start', 'close'])

    def test_authenticated_foreign_origin_cannot_read_metadata(self):
        owner = Mock()
        with TemporaryDirectory() as temp:
            with TestClient(create_app(Path(temp), token='rate-test-only', instrument=owner)) as client:
                response = client.get('/api/rates', headers={
                    'Authorization': 'Bearer rate-test-only', 'Origin': 'http://foreign.example'})
                self.assertEqual(response.status_code, 403)
            self.assertEqual([call[0] for call in owner.method_calls], ['start', 'close'])

    def test_local_metadata_shape_and_method_are_read_only_sdk_contract(self):
        owner = Mock()
        with TemporaryDirectory() as temp:
            with TestClient(create_app(Path(temp), instrument=owner)) as client:
                response = client.get('/api/rates')
                self.assertEqual(response.status_code, 200)
                rows = response.json()
                self.assertEqual(rows, [asdict(rate) for rate in SAMPLING_RATES])
                for row in rows:
                    self.assertEqual(set(row), {'request_mhz', 'actual_mhz'})
                    self.assertTrue(all(type(value) is int for value in row.values()))
                self.assertIn({'request_mhz': 50000, 'actual_mhz': 49960}, rows)
                self.assertIn({'request_mhz': 16667, 'actual_mhz': 16661}, rows)
                rows[0]['request_mhz'] = -1
                self.assertEqual(client.get('/api/rates').json(), [asdict(rate) for rate in SAMPLING_RATES])
                self.assertEqual(client.post('/api/rates', json={}).status_code, 405)
                self.assertEqual(client.delete('/api/rates').status_code, 405)
            self.assertEqual([call[0] for call in owner.method_calls], ['start', 'close'])

    def test_calibration_progress_displays_sps_without_changing_wire_rates(self):
        session, stages = FakeSession(), []
        result = run_calibration(session, {'action': 'self', 'channel': 0, 'rate_mhz': 60_000}, stages.append)
        self.assertIn(('self', 0, 60_000), session.calls)
        self.assertIn(('self_get', 0, 59_920), session.calls)
        self.assertEqual(result['entries'][0]['rate_mhz'], 59_920)
        self.assertTrue(any('60 SPS request' in stage for stage in stages))
        self.assertTrue(any('59.92 SPS' in stage for stage in stages))
        self.assertFalse(any('mHz' in stage for stage in stages))

    def test_progress_fractional_sps_preserves_discovered_requests_and_table_keys(self):
        session, stages = FakeSession(), []
        session.rates = ((59_921, 59_920), (12_499_999, 12_499_998))
        request = {'action': 'self', 'channel': 1, 'all_rates': True}
        before = dict(request)
        result = run_calibration(session, request, stages.append)
        self.assertEqual(request, before)
        self.assertEqual([(row['requested_rate_mhz'], row['rate_mhz'])
                          for row in result['entries']], list(session.rates))
        for requested, actual in session.rates:
            self.assertIn(('self', 1, requested), session.calls)
            self.assertIn(('self_get', 1, actual), session.calls)
        self.assertTrue(any('59.921 SPS request' in stage for stage in stages))
        self.assertTrue(any('12499.999 SPS request' in stage for stage in stages))
        self.assertTrue(any('12499.998 SPS' in stage for stage in stages))
        self.assertFalse(any('mHz' in stage for stage in stages))

    def test_self_result_mismatch_reports_sps_but_keeps_integer_report_fields(self):
        from dvm_sdk import CalibrationReason, SelfCalibrationResult
        from dvm_web.calibration import WorkflowError

        session = FakeSession()
        session.rates = ((12_499_999, 12_499_998),)
        session.report_override = SelfCalibrationResult(CalibrationReason.NONE, 12_499_997, 1)
        with self.assertRaises(WorkflowError) as failure:
            run_calibration(session, {'action': 'self', 'channel': 1, 'rate_mhz': 12_499_999}, lambda _: None)
        self.assertIn('expected 12499.998 SPS', str(failure.exception))
        self.assertIn('device reported ch1, 12499.997 SPS', str(failure.exception))
        self.assertNotIn('mHz', str(failure.exception))
        detail = failure.exception.detail
        self.assertEqual(detail['requested_rate_mhz'], 12_499_999)
        self.assertEqual(detail['actual_rate_mhz'], 12_499_998)
        self.assertEqual(detail['report']['rate_mhz'], 12_499_997)
