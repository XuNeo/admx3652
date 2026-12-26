import subprocess
import sys
import unittest
from types import SimpleNamespace
from unittest.mock import patch

import numpy as np

from dvm_sdk import transforms
from dvm_sdk.transforms import affine_transform, apply_transform, describe_transforms


def current(resistance, **spec):
    return {'id': 'current', 'parameters': {'resistance_ohm': resistance}, **spec}


def plugin_point(apply, name='square'):
    return SimpleNamespace(name=name, load=lambda: {
        'id': name,
        'version': '2',
        'name': 'Squared voltage',
        'unit': 'V^2',
        'parameters': {'factor': {'type': 'number', 'default': 2}},
        'apply': apply,
    })


class TransformTests(unittest.TestCase):
    def test_lazy_numpy_even_when_describing_builtins(self):
        subprocess.run([sys.executable, '-c', '''
import sys
from dvm_sdk import transforms
assert 'numpy' not in sys.modules
transforms._entry_points = lambda: []
assert len(transforms.describe_transforms()) == 2
assert transforms.affine_transform(None) == (1., 0., 'V')
assert 'numpy' not in sys.modules
'''], check=True)

    def test_identity_preserves_signed_volts_and_marks_nonfinite(self):
        volts = np.array([-3., -0., 1., np.nan, np.inf, -np.inf])
        for spec in (None, {'id': 'voltage'}):
            with self.subTest(spec=spec):
                result, unit = apply_transform(volts, spec)
                self.assertEqual(unit, 'V')
                self.assertEqual(result.dtype, np.float64)
                self.assertTrue(np.signbit(result[1]))
                np.testing.assert_array_equal(result, [-3., -0., 1., np.nan, np.nan, np.nan])
                self.assertFalse(np.shares_memory(result, volts))
                self.assertTrue(np.isposinf(volts[4]))
                self.assertTrue(np.isneginf(volts[5]))
                self.assertEqual(affine_transform(spec), (1., 0., 'V'))

    def test_resistance_and_unit_label_vs_explicit_scale(self):
        volts = np.array([-4., 0., 2.])
        result, unit = apply_transform(volts, current(2))
        self.assertEqual(unit, 'A')
        np.testing.assert_array_equal(result, [-2., 0., 1.])
        spec = current(2, unit='mA')
        result, unit = apply_transform(volts, spec)
        self.assertEqual(unit, 'mA')
        np.testing.assert_array_equal(result, [-2., 0., 1.])
        self.assertEqual(affine_transform(spec), (0.5, 0., 'mA'))
        spec['parameters']['output_scale'] = 1000
        result, unit = apply_transform(volts, spec)
        self.assertEqual(unit, 'mA')
        np.testing.assert_array_equal(result, [-2000., 0., 1000.])
        self.assertEqual(affine_transform(spec), (500., 0., 'mA'))

    def test_current_rejects_invalid_spec(self):
        bad_specs = [current(value) for value in (
            0, -1, float('inf'), float('nan'), True, '3', 1j, None, 10**1000,
        )] + [
            {'id': 'current'},
            {'id': 'current', 'parameters': []},
            {'id': 'current', 'parameters': {'resistance_ohm': 1, 'scale': 1000}},
            {'id': 'current', 'parameters': {'resistance_ohm': 1, 'output_scale': float('inf')}},
            current(1, unit=' '), current(1, unit=2), current(1, version='2'),
        ]
        for spec in bad_specs:
            with self.subTest(spec=spec):
                with self.assertRaises(ValueError):
                    apply_transform(np.ones(1), spec)
                with self.assertRaises(ValueError):
                    affine_transform(spec)

    def test_extreme_scales_and_nonfinite_results(self):
        spec = current(1e-310)
        self.assertIsNone(affine_transform(spec))
        result, _ = apply_transform(np.array([0., 1e-310, 1.]), spec)
        np.testing.assert_allclose(result, [0., 1., np.nan])
        spec = current(1e300)
        spec['parameters']['output_scale'] = 1e-300
        self.assertIsNone(affine_transform(spec))
        result, _ = apply_transform(np.array([1e300]), spec)
        np.testing.assert_allclose(result, [1e-300], atol=0.)
        spec = current(1e-308)
        result, _ = apply_transform(np.array([2., np.inf]), spec)
        np.testing.assert_array_equal(result, [np.nan, np.nan])

    def test_bad_input_batch(self):
        for values in (1, [[1]], [True], ['2'], [1j], np.array([1], dtype=object)):
            with self.subTest(values=values), self.assertRaises(ValueError):
                apply_transform(values, None)
        result, _ = apply_transform(np.array([], dtype=np.uint32), None)
        self.assertEqual(result.shape, (0,))

    def test_plugin_listing_and_nonlinear_pointwise_batches(self):
        point = plugin_point(lambda volts, params: volts**2 * params['factor'])
        with patch.object(transforms, 'entry_points', return_value=[point]) as discover:
            info = describe_transforms()
            self.assertEqual([item['id'] for item in info], ['voltage', 'current', 'square'])
            self.assertEqual(info[-1], {
                'id': 'square', 'version': '2', 'name': 'Squared voltage', 'unit': 'V^2',
                'parameters': {'factor': {'type': 'number', 'default': 2}},
            })
            info[1]['parameters'].clear()
            self.assertIn('resistance_ohm', describe_transforms()[1]['parameters'])
            spec = {'id': 'square', 'version': '2'}
            self.assertIsNone(affine_transform(spec))
            volts = np.array([-3., -1., 0., 4.])
            result, unit = apply_transform(volts, spec)
            self.assertEqual(unit, 'V^2')
            np.testing.assert_array_equal(result, [18., 2., 0., 32.])
            np.testing.assert_array_equal(result, np.concatenate([
                apply_transform(volts[:1], spec)[0], apply_transform(volts[1:], spec)[0],
            ]))
            spec['parameters'] = {'factor': 3}
            np.testing.assert_array_equal(apply_transform(volts, spec)[0], [27., 3., 0., 48.])
            discover.assert_called_with(group='dvm.transforms')
            # RAW is not a transform. The caller preserves raw ADC codes by bypassing it.
            with self.assertRaisesRegex(ValueError, 'unknown transform'):
                apply_transform(np.array([0xFFFFFF], dtype=np.uint32), {'id': 'raw'})
            spec['version'] = '1'
            with self.assertRaisesRegex(ValueError, 'unsupported version'):
                apply_transform(volts, spec)

    def test_mutating_plugin_cannot_change_input_or_revalidate_invalid(self):
        def apply(volts, params):
            self.assertTrue(np.isnan(volts[1]))
            volts[:] = [9., 3., np.inf]
            params['factor'] = -1
            return volts

        volts = np.array([1., -np.inf, 2.])
        volts.flags.writeable = False
        spec = {'id': 'square', 'parameters': {'factor': 3}}
        with patch.object(transforms, '_entry_points', return_value=[plugin_point(apply)]):
            result, _ = apply_transform(volts, spec)
        np.testing.assert_array_equal(result, [9., np.nan, np.nan])
        np.testing.assert_array_equal(volts, [1., -np.inf, 2.])
        self.assertEqual(spec['parameters'], {'factor': 3})

    def test_plugin_output_copy_and_validation(self):
        output = np.array([5., np.inf])
        output.flags.writeable = False
        for value in (output, [[1., 2.]], [1], [1j, 2j], ['1', '2'], [True, False], 1):
            point = plugin_point(lambda _volts, _params: value)
            with self.subTest(value=value), patch.object(transforms, '_entry_points', return_value=[point]):
                if value is output:
                    result, _ = apply_transform(np.ones(2), {'id': 'square'})
                    np.testing.assert_array_equal(result, [5., np.nan])
                    self.assertFalse(np.shares_memory(result, output))
                    self.assertTrue(np.isposinf(output[1]))
                else:
                    with self.assertRaises(ValueError):
                        apply_transform(np.ones(2), {'id': 'square'})

    def test_plugin_domain_errors_produce_invalid_values(self):
        point = plugin_point(lambda volts, _params: np.log(volts))
        with patch.object(transforms, '_entry_points', return_value=[point]):
            result, _ = apply_transform(np.array([-1., 0., 1.]), {'id': 'square'})
        np.testing.assert_array_equal(result, [np.nan, np.nan, 0.])

    def test_plugin_failure_not_voltage_fallback(self):
        def fail(_volts, _params):
            raise RuntimeError('plugin failure')

        point = plugin_point(fail)
        with patch.object(transforms, '_entry_points', return_value=[point]):
            with self.assertRaisesRegex(RuntimeError, 'plugin failure'):
                apply_transform(np.ones(2), {'id': 'square'})
        with patch.object(transforms, '_entry_points', return_value=[point, point]):
            with self.assertRaisesRegex(ValueError, 'duplicate transform'):
                describe_transforms()
            with self.assertRaisesRegex(ValueError, 'duplicate transform'):
                apply_transform(np.ones(2), {'id': 'square'})


if __name__ == '__main__':
    unittest.main()
