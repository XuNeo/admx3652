import io
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest.mock import patch

from dvm_sdk.cli import _rate_mhz, main


class DeviceSyntaxTests(unittest.TestCase):
    def test_help_names_device_without_opening_serial(self):
        with (patch('dvm_sdk.cli.Session.open') as opened,
              redirect_stdout(io.StringIO()) as out, redirect_stderr(io.StringIO()) as err,
              self.assertRaises(SystemExit) as result):
            main(['--help'])
        self.assertEqual(result.exception.code, 0)
        self.assertIn('--device DEVICE', out.getvalue())
        self.assertNotIn('--port', out.getvalue())
        self.assertEqual(err.getvalue(), '')
        opened.assert_not_called()

    def test_old_port_option_is_rejected_before_serial_io(self):
        for arguments in (['--port', '/dev/fake', 'get'],
                          ['--port=/dev/fake', 'get'],
                          ['--device', '/dev/fake', '--port', '/dev/old', 'get'],
                          ['--device', '/dev/fake', '--port=/dev/old', 'get']):
            with (self.subTest(arguments=arguments), patch('dvm_sdk.cli.Session.open') as opened,
                  redirect_stdout(io.StringIO()) as out, redirect_stderr(io.StringIO()) as err):
                with self.assertRaises(SystemExit) as result:
                    main(arguments)
                self.assertEqual(result.exception.code, 2)
                self.assertEqual(out.getvalue(), '')
                self.assertIn('error:', err.getvalue())
                opened.assert_not_called()

    def test_device_path_and_baud_are_passed_to_session_open(self):
        with (patch('dvm_sdk.cli.Session.open', side_effect=OSError('unavailable')) as opened,
              redirect_stdout(io.StringIO()) as out, redirect_stderr(io.StringIO()) as err):
            result = main(['--device', '/dev/fake', '--baud', '115200', 'capture'])
        self.assertEqual(result, 1)
        opened.assert_called_once_with('/dev/fake', 115200)
        self.assertEqual(out.getvalue(), '')
        self.assertIn('opening /dev/fake at 115200 baud', err.getvalue())
        self.assertIn('cannot open /dev/fake at 115200 baud: unavailable', err.getvalue())


class CaptureSyntaxTests(unittest.TestCase):
    def test_invalid_options_do_not_open_port_or_create_file(self):
        common = ['--device', '/dev/fake']
        for arguments, message in (
            (['capture', '--seconds', 'nan'], '--seconds'),
            (['capture', '--min-sps', '-1'], '--min-sps'),
            (['set', '--dac-code', '256'], '--dac-code'),
            (['--baud', '0', 'get'], '--baud'),
            (['set', '--rate', '1e999999'], 'rate must be positive'),
            (['set', '--rate', '1.0000000000000000000000000000001'], 'rate must be positive'),
            (['set', '--rate', '4294967.29500000000000000000001'], 'rate must be positive'),
        ):
            with (self.subTest(arguments=arguments), patch('dvm_sdk.cli.Session.open') as opened,
                  patch('dvm_sdk.cli.Path.open') as file_opened, redirect_stderr(io.StringIO()) as err):
                with self.assertRaises(SystemExit) as failure:
                    main([*common, *arguments])
                self.assertEqual(failure.exception.code, 2)
                self.assertIn(message, err.getvalue())
                opened.assert_not_called()
                file_opened.assert_not_called()

    def test_rate_parser_preserves_exact_decimal_and_scientific_forms(self):
        for sps, mhz in (('59.9200', 59_920), ('3.975e2', 397_500), ('1e-3', 1),
                         ('4294967.295', 0xffffffff)):
            with self.subTest(sps=sps):
                self.assertEqual(_rate_mhz(sps), mhz)


class CalibrationSyntaxTests(unittest.TestCase):
    def assert_rejected(self, *arguments, message=None):
        stdout, stderr = io.StringIO(), io.StringIO()
        with (patch('dvm_sdk.cli.Session.open') as opened,
              redirect_stdout(stdout), redirect_stderr(stderr),
              self.assertRaises(SystemExit) as error):
            main(['--device', '/dev/fake', *arguments])
        self.assertEqual(error.exception.code, 2)
        self.assertEqual(stdout.getvalue(), '')
        if message is not None:
            self.assertIn(message, stderr.getvalue())
        opened.assert_not_called()

    def test_removed_entry_points_do_not_open_port(self):
        for args in (('calibrate', '0', '0'), ('calibrate', 'ch1', '2', '--gain', 'x1'),
                     ('calibration', '0', 'list'), ('calibration', 'ch0', 'clear'),
                     ('calibration', '1', 'delete', '0', '--gain', 'x1'),
                     ('selfcal', '0', '--rate', '1000'), ('selfcal', '0', 'list'),
                     ('selfcal', '0', 'clear'), ('selfcal', '0', 'run', '--rate', '1000')):
            with self.subTest(args=args):
                self.assert_rejected(*args)

    def test_channel_method_order_is_required(self):
        for args in ((), ('0',), ('0', 'ext'), ('0', 'self'), ('ext', '0', '0'),
                     ('self', '0', '1000'), ('0', 'list'), ('0', 'run', '1000'),
                     ('0', 'external', '0'), ('0', 'selfcal', '1000')):
            with self.subTest(args=args):
                self.assert_rejected('calibrate', *args)

    def test_external_operations_and_options_are_exclusive(self):
        for args in (('list', '0'), ('clear', '0'), ('0', '1'), ('list', 'clear'),
                     ('list', '--inl-only'), ('0', '--inl-only'),
                     ('delete', '0', '--gain', 'x1', '--inl-only'),
                     ('delete', '0'), ('delete', '--gain', 'x1'),
                     ('delete', '-1', '--gain', 'x1'), ('delete', '8', '--gain', 'x1'),
                     ('0', '--gain', 'auto'), ('list', '--gain', 'auto'),
                     ('clear', '--gain', 'auto'), ('0', '--rate', '1000'),
                     ('0', '--all-rates'), ('self', '1000'), ('run', '0')):
            with self.subTest(args=args):
                self.assert_rejected('calibrate', '0', 'ext', *args)

    def test_self_operations_and_options_are_exclusive(self):
        for args in (('run', '1000'), ('--rate', '1000'),
                      ('1000', 'list'), ('list', 'clear'),
                     ('delete', '0'), ('1000', '--gain', 'x1'),
                     ('list', '--gain', 'x1'), ('clear', '--gain', 'x1'),
                     ('clear', '--inl-only'), ('ext', '0'), ('rates', '1000'),
                     ('rates', '--gain', 'x1'), ('rates', '--inl-only'), ('list', 'rates')):
            with self.subTest(args=args):
                self.assert_rejected('calibrate', '0', 'self', *args)

    def test_all_rates_conflicts_are_rejected_before_serial_io(self):
        for operation in ('1000', 'list', 'clear', 'rates'):
            for args in ((operation, '--all-rates'), ('--all-rates', operation)):
                with self.subTest(args=args):
                    self.assert_rejected('calibrate', '0', 'self', *args,
                                         message='--all-rates cannot be combined')

    def test_help_only_advertises_new_entry_points(self):
        stdout = io.StringIO()
        with (patch('dvm_sdk.cli.Session.open') as opened, redirect_stdout(stdout),
              self.assertRaises(SystemExit) as error):
            main(['--help'])
        self.assertEqual(error.exception.code, 0)
        self.assertIn('calibrate', stdout.getvalue())
        self.assertNotIn('selfcal', stdout.getvalue())
        self.assertNotIn(',calibration', stdout.getvalue())
        opened.assert_not_called()


if __name__ == '__main__':
    unittest.main()
