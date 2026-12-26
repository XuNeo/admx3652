"""Voltage stability estimators. Input is one uninterrupted, uniformly timed series."""
import math

import numpy as np


def _envelope(x, y, bins=1000):
    """Bound chart data only; preserve local extrema in sample order."""
    if len(y) <= 2 * bins:
        return x.tolist(), y.tolist()
    indices = []
    start = 0
    for block in np.array_split(y, bins):
        indices.extend((start + int(block.argmin()), start + int(block.argmax())))
        start += len(block)
    chosen = np.unique(indices)
    return x[chosen].tolist(), y[chosen].tolist()


def trend(y, fs, window):
    n = len(y)
    mean = float(y.mean())
    x = np.arange(n, dtype=np.float64) / fs
    centered = y - mean
    dx = x - x[-1] / 2
    m = max(1, round(window * fs))
    blocks = y[:n // m * m].reshape(-1, m).mean(axis=1) if m <= n else np.empty(0)
    bx = (np.arange(len(blocks)) * m + (m - 1) / 2) / fs
    return dict(mean=mean, std=float(y.std(ddof=1)), peak_to_peak=float(np.ptp(y)),
                slope=float(np.sum(dx * centered) / np.sum(dx**2)) * 60,
                window_s=m / fs, windows=len(blocks),
                head_tail=float(y[-m:].mean() - y[:m].mean()) if n >= 2*m else None,
                block_peak_to_peak=float(np.ptp(blocks)) if len(blocks) >= 2 else None,
                deviation=_envelope(x, centered), averages=_envelope(bx, blocks - mean))


def allan(y, fs, check):
    # Use log-spaced averaging lengths and the three UI reference durations.
    # Require ten non-overlapping averaging windows even though the estimator overlaps.
    longest = len(y) // 10
    if not longest:
        return dict(points=[], error='记录太短：需要至少 10 个样本')
    sizes = set(np.rint(np.geomspace(1, longest, 36)).astype(int))
    sizes.update(m for seconds in (1, 10, 100) if 1 <= (m := round(seconds*fs)) <= longest)
    prefix = np.concatenate(([0.], np.cumsum(y - y.mean())))
    points = []
    for m in sorted(sizes):
        check()
        delta = (prefix[2*m:] - prefix[m:-m]) - (prefix[m:-m] - prefix[:-2*m])
        sigma = math.sqrt(float(np.mean(delta**2)) / 2) / m
        points.append(dict(seconds=m / fs, deviation=sigma, pairs=len(delta), windows=len(y)//int(m)))
    return dict(points=points, error=None)


def _band_rms(f, p, low, high):
    # Piecewise-constant one-sided bin power, with partial edge bins.
    step = f[1] - f[0]
    weights = np.maximum(0, np.minimum(f + step/2, high) - np.maximum(f - step/2, low))
    return math.sqrt(float(np.sum(p * weights)))


def _band_peak_to_peak(y, fs):
    # Digital, zero-phase band selection. Guard each edge and report only
    # complete 10 s windows; this is not an analog datasheet filter.
    width = round(10*fs)
    count = len(y)//width - 2
    if count < 2:
        return None
    nfft = 1 << (len(y) - 1).bit_length()
    padded = np.pad(y - y.mean(), (0, nfft-len(y)), mode='reflect')
    bins = np.fft.rfftfreq(nfft, 1/fs)
    fft = np.fft.rfft(padded)
    fft[(bins < .1) | (bins > 10)] = 0
    band = np.fft.irfft(fft, nfft)[width:width*(count+1)]
    p2p = np.ptp(band.reshape(count, width), axis=1)
    return dict(window_s=width/fs, windows=count, median=float(np.median(p2p)), maximum=float(p2p.max()))


def spectrum(y, fs, band, check):
    if len(y) < 32:
        return dict(error='记录太短：频谱需要至少 32 个样本')
    # Power-of-two Hann windows, 50% overlap, DC removed per window.
    # Choose a window long enough to resolve 0.1 Hz when the capture permits.
    length = 1 << min(19, (len(y)//2).bit_length()-1)
    window = np.hanning(length)
    normalization = fs * float(np.sum(window**2))
    power = np.zeros(length//2 + 1)
    segments = 0
    for start in range(0, len(y) - length + 1, length//2):
        check()
        samples = y[start:start+length]
        power += np.abs(np.fft.rfft((samples - samples.mean()) * window))**2
        segments += 1
    power /= segments * normalization
    power[1:-1] *= 2
    f = np.fft.rfftfreq(length, 1/fs)
    step = fs/length
    nyquist = fs/2
    def integrate(low, high):
        if high >= nyquist:
            return dict(rms=None, error='带宽不足：频带上限必须低于奈奎斯特频率')
        if (low and low < 2*step) or high-low < step:
            return dict(rms=None, error='记录太短：当前频率分辨率不足')
        return dict(rms=_band_rms(f, power, low, high), error=None)
    fixed = integrate(.1, 10)
    fixed['peak_to_peak'] = _band_peak_to_peak(y, fs) if fixed['rms'] is not None else None
    check()
    return dict(error=None, nyquist=nyquist, resolution=step, windows=segments,
                density=_envelope(f[1:], np.sqrt(power[1:])),
                band=dict(start=band[0], end=band[1], **integrate(*band)), low_frequency=fixed)
