import tempfile
import unittest
from pathlib import Path
from dvm_sdk import Measurement
from dvm_web.storage import RecordingStore


class LatestSampleTests(unittest.TestCase):
    def test_readout_is_final_raw_sample_not_envelope_extremum(self):
        with tempfile.TemporaryDirectory() as root:
            store = RecordingStore(Path(root))
            try:
                record = store.create('tail', {})
                rows = tuple(Measurement(0,i*1_000_000,1_000_000_000+i*1_000_000,0,None,v,0,False,False)
                             for i,v in enumerate((2., 9., -3., 4.)))
                store.append(record,0,rows,{})
                wave = store.waveform(record,0,1,pixels=1,channels=(0,))['channels'][0]
                self.assertEqual(wave['segments'][0]['y'],[9.,-3.])
                self.assertEqual(wave['latest'],{'time':.003,'value':4.})
                cut = store.waveform(record,0,.003,pixels=1,channels=(0,),
                                     transform={'id':'current','parameters':{'resistance_ohm':2}})['channels'][0]
                self.assertEqual(cut['latest'],{'time':.002,'value':-1.5})
                self.assertIsNone(store.waveform(record,1,2,channels=(0,))['channels'][0]['latest'])
            finally:
                store.close()
