"""Explicit unauthenticated serving must not bypass ownership or same-origin checks."""
import io
from contextlib import redirect_stderr
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

from fastapi.testclient import TestClient
from starlette.websockets import WebSocketDisconnect

from dvm_web.server import create_app, run


class NoAuthTests(unittest.TestCase):
    def test_startup_policy_preserves_defaults_and_warns_only_when_opted_out(self):
        for host, no_auth, authenticated in (
            ('0.0.0.0', False, True), ('::', False, True),
            ('0.0.0.0', True, False), ('::', True, False),
            ('127.0.0.1', False, False), ('::1', False, False),
            ('localhost', False, False),
        ):
            with self.subTest(host=host, no_auth=no_auth):
                log, application = io.StringIO(), object()
                with patch('dvm_web.server.secrets.token_urlsafe', return_value='test-only-key') as key, \
                     patch('dvm_web.server.create_app', return_value=application) as create, \
                     patch('uvicorn.run') as listen, redirect_stderr(log):
                    kwargs = {'no_auth': True} if no_auth else {}
                    self.assertEqual(run(None, 921600, host, 8080, Path('/unused'), **kwargs), 0)
                self.assertEqual(create.call_args.args[-1], 'test-only-key' if authenticated else None)
                self.assertEqual(key.call_count, int(authenticated))
                self.assertEqual(listen.call_args.args, (application,))
                self.assertEqual(listen.call_args.kwargs['host'], host)
                self.assertIs(listen.call_args.kwargs['access_log'], False)
                self.assertNotIn('log_level', listen.call_args.kwargs)
                self.assertNotIn('log_config', listen.call_args.kwargs)
                self.assertEqual('access token (enter in browser)' in log.getvalue(), authenticated)
                self.assertEqual('WARNING: authentication disabled' in log.getvalue(), no_auth)
                if no_auth:
                    self.assertNotIn('test-only-key', log.getvalue())
                    self.assertIn('claim device control', log.getvalue())

    def test_http_and_websocket_without_key_keep_origin_protection(self):
        owner = Mock()
        owner.state.return_value = {'state': 'idle'}
        with TemporaryDirectory() as tmp:
            with TestClient(create_app(Path(tmp), token=None, instrument=owner)) as client:
                self.assertEqual(client.get('/api/state').json(), {'state': 'idle'})
                self.assertEqual(client.get('/api/rates').status_code, 200)
                with client.websocket_connect('/api/live', headers={'Origin': 'http://testserver'}) as socket:
                    socket.send_json({'type': 'invalid'})
                    self.assertEqual(socket.receive_json(), {'error': 'expected view request'})
                for origin in ('http://foreign.example', 'https://testserver'):
                    headers = {'Origin': origin}
                    self.assertEqual(client.get('/api/state', headers=headers).status_code, 403)
                    with self.assertRaises(WebSocketDisconnect) as exc:
                        with client.websocket_connect('/api/live', headers=headers):
                            self.fail('cross-origin socket accepted')
                    self.assertEqual(exc.exception.code, 1008)
                owner.claim.assert_not_called()
                owner.submit.assert_not_called()

    def test_no_key_does_not_automatically_claim_device_control(self):
        with TemporaryDirectory() as tmp:
            with TestClient(create_app(Path(tmp), token=None)) as client:
                self.assertIsNone(client.get('/api/state').json()['control_owner'])
                response = client.post('/api/actions', json={'action': 'pause', 'request_id': 'a'*32})
                self.assertEqual(response.status_code, 409)
                client_id = 'b'*32
                response = client.post('/api/control', json={'client_id': client_id})
                self.assertEqual(response.status_code, 200)
                self.assertEqual(client.get('/api/state').json()['control_owner'], client_id)
                self.assertEqual(client.post('/api/control', json={'client_id': 'c'*32}).status_code, 409)
