"""Run the protocol SDK suite without optional Web dependencies."""
from pathlib import Path
import sys
import unittest

root = Path(__file__).resolve().parents[1] / 'sdk'
sys.path.insert(0, str(root / 'sdk'))
sys.path.insert(0, str(root / 'tests'))
suite = unittest.TestSuite()
for path in sorted((root / 'tests').glob('test_*.py')):
    suite.addTests(unittest.defaultTestLoader.loadTestsFromName(path.stem))
result = unittest.TextTestRunner(verbosity=1).run(suite)
sys.exit(not result.wasSuccessful())
