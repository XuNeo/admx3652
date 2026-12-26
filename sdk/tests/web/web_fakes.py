"""Deterministic transport and writer boundaries for web integration tests."""
from dataclasses import replace
from queue import Empty, Queue
from threading import Event, get_ident
from time import monotonic, sleep, time_ns
from types import SimpleNamespace
from uuid import uuid4

from dvm_sdk.control import Config, Parameter
from dvm_sdk.measurement import Measurement


REQUEST_CONFIG = {
    'channels': 3, 'rate_mhz': 50_000, 'ch0_gain': 'auto', 'ch1_gain': 'x10',
    'auto_zero': True, 'pre_charge': True, 'dac_code': 151, 'raw': False,
}
CLIENT = 'test-browser'


def measurement(value=1.0, *, relative=0, received=None, channel=0):
    return Measurement(0, relative, time_ns() if received is None else received,
                       channel, None, value, 0, False, False)


def operation(action, **fields):
    return dict(action=action, request_id=str(uuid4()), **fields)


def eventually(probe, predicate=bool, *, timeout=4):
    deadline = monotonic() + timeout
    while True:
        result = probe()
        if predicate(result):
            return result
        if monotonic() >= deadline:
            raise AssertionError(f'timed out; last observation: {result!r}')
        sleep(.005)


class FakeSession:
    """Acts like the SDK at the callback and effective configuration boundary."""

    def __init__(self):
        self.config = Config(generation=1, channels=1, running=False, ch0_auto_gain=False,
                             ch1_auto_gain=False, auto_zero=False, pre_charge=False,
                             ch0_gain=0, ch1_gain=0, dac_code=128, rate_mhz=5_000,
                             period_ns=200_000_000)
        self.calls = []
        self.owner = None
        self.decoder = SimpleNamespace(errors=0)
        self.stats = SimpleNamespace(gaps=0, known_missing=0, out_of_order=0)
        self.unknown_generation_frames = 0
        self.on_data = self.on_measurements = None
        self.frames = Queue()
        self.tail = ()
        self.fail_start = self.fail_stop = False
        self.stop_called = Event()

    def _call(self, name, arg=None):
        if get_ident() != self.owner:
            raise AssertionError(f'{name} called outside SDK owner thread')
        self.calls.append((name, arg))

    def open(self, device, baud):
        self.owner = get_ident()
        self._call('open', (device, baud))
        return self

    def get_config(self):
        self._call('get_config')
        return self.config

    def set_config(self, values):
        self._call('set_config', values.copy())
        if self.config.running:
            raise AssertionError('SET attempted while running')
        rate = values[Parameter.RATE_MHZ]
        actual = 49_960 if rate == 50_000 else rate
        self.config = Config(self.config.generation + 1, values[Parameter.CHANNELS], False,
                             bool(values[Parameter.CH0_AUTO_GAIN]),
                             bool(values[Parameter.CH1_AUTO_GAIN]),
                             bool(values[Parameter.AUTO_ZERO]), bool(values[Parameter.PRE_CHARGE]),
                             values[Parameter.CH0_GAIN], values[Parameter.CH1_GAIN],
                             values[Parameter.DAC_CODE], actual, round(1e12 / actual),
                             bool(values[Parameter.RAW]))
        return self.config

    def get_self_rates(self):
        self._call("get_self_rates")
        return ((59_920, 59_920),)

    def get_calibration(self, channel, gain):
        self._call('get_calibration', (channel, gain))
        raise OSError('fake calibration readback unavailable')

    def reset_statistics(self):
        self._call('reset_statistics')
        self.stats = SimpleNamespace(gaps=0, known_missing=0, out_of_order=0)

    def start(self):
        self._call('start')
        if self.fail_start:
            self.fail_start = False
            raise TimeoutError('START reply missing')
        self.config = replace(self.config, running=True)

    def stop(self):
        self._call('stop')
        self.stop_called.set()
        if self.fail_stop:
            self.fail_stop = False
            raise TimeoutError('STOP reply missing')
        if self.tail:
            rows, self.tail = self.tail, ()
            self._emit(rows, False)
        self.config = replace(self.config, running=False)

    def _emit(self, rows, out_of_order):
        self.stats.out_of_order += int(out_of_order)
        self.on_data(None)
        self.on_measurements(rows)

    def poll(self, timeout):
        if get_ident() != self.owner:
            raise AssertionError('poll called outside SDK owner thread')
        try:
            rows, out_of_order = self.frames.get(timeout=timeout)
        except Empty:
            return
        if not self.config.running:
            raise AssertionError('unexpected frame while stopped')
        self._emit(rows, out_of_order)

    def __exit__(self, *_):
        self._call('close')


class FakeStore:
    def __init__(self, directory):
        self.directory = directory
        self.id = uuid4().hex
        self.created = None
        self.batches = []
        self.finished = []
        self.writer_threads = set()
        self.append_entered = Event()
        self.append_release = Event()
        self.append_release.set()
        self.append_error = None

    def create(self, name, metadata):
        self.created = (name, metadata)
        return self.id

    def append(self, record_id, epoch, measurements, config, *, quality='valid'):
        self.writer_threads.add(get_ident())
        self.append_entered.set()
        if not self.append_release.wait(5):
            raise RuntimeError('test writer gate never released')
        if self.append_error:
            raise self.append_error
        self.batches.append((record_id, epoch, measurements, config, quality))
        return len(measurements)

    def finish(self, record_id, status='complete'):
        self.finished.append((record_id, status))

    def close(self):
        pass
