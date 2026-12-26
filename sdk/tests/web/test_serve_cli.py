import io
from contextlib import redirect_stderr
from pathlib import Path
import unittest
from unittest.mock import patch

from dvm_sdk.cli import _parse_args, main


class ServeSyntaxTests(unittest.TestCase):
    def test_serve_has_independent_http_port_and_optional_device(self):
        args = _parse_args(['serve', '--device', '/dev/ttyUSB2', '--baud', '921600',
                            '--host', '0.0.0.0', '--port', '8080'])
        self.assertEqual((args.device, args.port, args.baud), ('/dev/ttyUSB2', 8080, 921600))
        self.assertEqual(args.data_dir, Path.cwd())
        self.assertIsNone(_parse_args(['serve']).device)

    def test_global_device_not_overwritten_by_serve_defaults(self):
        args = _parse_args(['--device', '/dev/ttyUSB2', '--baud', '115200', 'serve'])
        self.assertEqual((args.device, args.baud), ('/dev/ttyUSB2', 115200))

    def test_serve_branches_before_opening_sdk(self):
        with patch('dvm_web.server.run', return_value=0) as run, patch('dvm_sdk.cli.Session.open') as serial:
            self.assertEqual(main(['serve', '--data-dir', '.']), 0)
        serial.assert_not_called()
        self.assertEqual(run.call_args.args[-1], Path.cwd().resolve())

    def test_invalid_port_and_missing_device_fail_before_io(self):
        with patch('dvm_sdk.cli.Session.open') as serial:
            for argv in (['serve', '--port', '0'], ['serve', '--port', '65536'], ['get']):
                with self.subTest(argv=argv), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as exc:
                    main(argv)
                self.assertEqual(exc.exception.code, 2)
        serial.assert_not_called()

    def test_no_auth_is_explicit_and_forwarded_without_opening_serial(self):
        self.assertFalse(_parse_args(['serve']).no_auth)
        self.assertTrue(_parse_args(['serve', '--no-auth']).no_auth)
        with patch('dvm_web.server.run', return_value=0) as run, patch('dvm_sdk.cli.Session.open') as serial:
            self.assertEqual(main(['serve', '--host', '0.0.0.0', '--no-auth']), 0)
        self.assertEqual(run.call_args.kwargs, {'no_auth': True})
        serial.assert_not_called()
