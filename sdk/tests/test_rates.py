import ctypes
from dataclasses import FrozenInstanceError
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory
import unittest

from dvm_sdk import SAMPLING_RATES, SamplingRate
from dvm_sdk.cli import _rate_mhz


class SamplingPresetTests(unittest.TestCase):
    def test_public_presets_are_immutable_sorted_and_in_range(self):
        self.assertIsInstance(SAMPLING_RATES, tuple)
        self.assertEqual(len(SAMPLING_RATES), 15)
        self.assertEqual(SAMPLING_RATES[0], SamplingRate(5000, 5000))
        self.assertEqual(SAMPLING_RATES[-1], SamplingRate(12500000, 12500000))
        for field in ('request_mhz', 'actual_mhz'):
            values = [getattr(rate, field) for rate in SAMPLING_RATES]
            self.assertEqual(values, sorted(set(values)))
            self.assertTrue(all(type(value) is int and 5000 <= value <= 12500000 for value in values))
        with self.assertRaises(FrozenInstanceError):
            SAMPLING_RATES[0].actual_mhz = 0

    def test_presets_do_not_restrict_cli_arbitrary_requests(self):
        for text, expected in [('50', 50000), ('49.96', 49960), ('123.456', 123456), ('12500', 12500000)]:
            self.assertEqual(_rate_mhz(text), expected)
        self.assertNotIn(123456, [rate.request_mhz for rate in SAMPLING_RATES])


class NativeResolverTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[2] / 'src'
        compiler = '/usr/bin/gcc' if Path('/usr/bin/gcc').exists() else shutil.which('cc')
        if not compiler or not (root / 'device/rate.c').exists():
            raise unittest.SkipTest('native rate.c source and a C compiler are required')
        temp = TemporaryDirectory(prefix='dvm-native-rates-')
        cls.addClassCleanup(temp.cleanup)
        wrapper = Path(temp.name) / 'wrapper.c'
        wrapper.write_text('#include "rate.h"\n'
                           'uint8_t resolve_mhz(uint32_t request, uint32_t *actual) {\n'
                           '  float value;\n'
                           '  uint8_t odr = dvm_rate_resolve(request / 1000.f, &value);\n'
                           '  *actual = (uint32_t)(value * 1000.f + .5f);\n'
                           '  return odr;\n}\n')
        library = Path(temp.name) / 'rate.so'
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                        '-fPIC', '-shared', '-B/usr/bin/', '-I', str(root / 'device'),
                        str(wrapper), str(root / 'device/rate.c'), '-o', str(library)],
                       check=True, capture_output=True)
        cls.native = ctypes.CDLL(str(library))
        cls.native.resolve_mhz.argtypes = [ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32)]
        cls.native.resolve_mhz.restype = ctypes.c_uint8
        cls.native.dvm_rate_count.restype = ctypes.c_uint8
        cls.native.dvm_rate_get.argtypes = [ctypes.c_uint8, ctypes.POINTER(ctypes.c_uint32),
                                          ctypes.POINTER(ctypes.c_uint32)]

    def resolve(self, request):
        value = ctypes.c_uint32()
        odr = self.native.resolve_mhz(request, ctypes.byref(value))
        return odr, value.value

    def test_all_presets_cover_every_supported_odr_and_match_real_float_resolver(self):
        odrs = []
        for preset in SAMPLING_RATES:
            with self.subTest(request=preset.request_mhz):
                odr, actual = self.resolve(preset.request_mhz)
                self.assertEqual(actual, preset.actual_mhz)
                odrs.append(odr)
        self.assertEqual(odrs, list(range(20, 5, -1)))

    def test_rounded_actual_must_not_replace_request(self):
        self.assertEqual(self.resolve(50000), (16, 49960))
        self.assertEqual(self.resolve(49960), (17, 20000))
        self.assertEqual(self.resolve(16667), (18, 16661))
        self.assertEqual(self.resolve(16661), (19, 10000))

    def test_higher_presets_match_device_discovery_without_replacing_discovery(self):
        discovered = []
        for index in range(self.native.dvm_rate_count()):
            request, actual = ctypes.c_uint32(), ctypes.c_uint32()
            self.assertEqual(self.native.dvm_rate_get(index, ctypes.byref(request), ctypes.byref(actual)), 0)
            discovered.append(SamplingRate(request.value, actual.value))
        self.assertEqual(tuple(discovered), SAMPLING_RATES[5:])
