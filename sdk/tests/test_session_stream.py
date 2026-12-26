import unittest

from dvm_sdk.session import CaptureStats
from dvm_sdk.wire import DataFrame


class SequenceTests(unittest.TestCase):
    def test_wrap_and_missing(self):
        stats = CaptureStats()
        stats.add(DataFrame(1, 65535, False, ((0, 0),)))
        stats.add(DataFrame(1, 0, False, ((1, 0),)))
        stats.add(DataFrame(1, 3, True, ((0, 0),)))
        self.assertEqual((stats.records, stats.known_missing, stats.gaps), (3, 2, 1))
        self.assertEqual(stats.next_sequence, 4)
