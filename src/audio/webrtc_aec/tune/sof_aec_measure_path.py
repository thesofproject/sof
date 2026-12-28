#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Measure a speaker to microphone echo path model for AEC simulation.

The model is used by sof_aec_tune_nocodec.py to generate a repeatable microphone
signal for an AEC on a nocodec (SSP loopback) setup. It contains:

- the linear echo path impulse responses from each speaker channel to each
  microphone channel, estimated from independent noise played on the
  speaker channels (2 x 2 cross-spectral estimate per microphone),
- a memoryless polynomial speaker nonlinearity y = x + a2 x^2 + a3 x^3,
  fitted to the part of the echo that the linear model does not explain at
  several noise levels,
- the ambient and microphone self noise spectrum of each microphone.

The impulse responses include the playback and capture path gains at the
speaker volume used, so the model reproduces the absolute echo level. The
bulk delay between the playback and capture streams is not deterministic,
the impulse responses start shortly before the direct sound and the echo
delay is a parameter of the simulation.

Run on the device with speakers and microphones, e.g.:
  sof_aec_measure_path.py --clip music.wav --out ~/aec_path_model.npz
"""

import argparse
import json
import os
import re
import subprocess
import time

import numpy as np
from scipy.io import wavfile
from scipy.signal import fftconvolve, resample_poly, welch

FS = 48000
MODEL_FS = 16000


def run(cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


# SOF processing that must not be part of the echo path model: the speaker
# DRC is nonlinear and level dependent, the TDFB beamformer and the
# microphone DRC change the microphone signals.
BYPASS_CTLS = [
    'Post Mixer Speaker Playback DRC switch',
    'Microphone Capture DRC switch',
    'Microphone Capture TDFB beam switch',
]


def amixer_get(card, name):
    out = run(['amixer', '-c', card, 'cget', f'name={name}'])
    return re.findall(r': values=(\S+)', out)[-1]


def amixer_set(card, name, value):
    run(['amixer', '-q', '-c', card, 'cset', f'name={name}', value])


def play_record(args, play, name, rec_extra=1.0):
    """Play a stereo signal and record the microphones, return the recording."""
    os.makedirs(args.work, exist_ok=True)
    pwav = os.path.join(args.work, f'{name}_play.wav')
    rwav = os.path.join(args.work, f'{name}_rec.wav')
    wavfile.write(pwav, FS, np.clip(play * 32767, -32768, 32767).astype(np.int16))
    secs = int(np.ceil(len(play) / FS + args.lead + rec_extra))
    for attempt in range(3):
        rec = subprocess.Popen(['arecord', '-q', '-D', args.mic_dev, '-f', 'S16_LE',
                                '-r', str(FS), '-c', '2', '-d', str(secs), rwav])
        time.sleep(args.lead)
        if rec.poll() is not None:
            print(f'{name}: arecord failed to start, retrying')
            time.sleep(5)
            continue
        subprocess.run(['aplay', '-q', '-D', args.play_dev, pwav], check=True)
        if rec.wait() == 0:
            break
        time.sleep(5)
    else:
        raise RuntimeError(f'{name}: recording failed')
    _, r = wavfile.read(rwav)
    return r.astype(np.float64) / 32768


def measure_noise(args):
    """Record silence, return the noise PSD of each microphone at MODEL_FS."""
    print('Noise: recording silence')
    r = play_record(args, np.zeros((int(args.noise_s * FS), 2)), 'silence', rec_extra=0)
    r = r[int(args.lead * FS) + int(0.5 * FS):]
    r16 = resample_poly(r, MODEL_FS, FS, axis=0)
    f, p0 = welch(r16[:, 0], MODEL_FS, nperseg=1024)
    _, p1 = welch(r16[:, 1], MODEL_FS, nperseg=1024)
    _, pm = welch(r16.mean(axis=1), MODEL_FS, nperseg=1024)
    lev = 10 * np.log10(np.mean(r16 ** 2, axis=0))
    corr = float(np.corrcoef(r16[:, 0], r16[:, 1])[0, 1])
    print(f'Noise: {lev[0]:.1f} / {lev[1]:.1f} dBFS, mic correlation {corr:.2f}')
    return {'noise_freq': f, 'noise_psd': np.stack([p0, p1]), 'noise_psd_mean': pm,
            'noise_dbfs': lev, 'noise_corr': corr}


def pink_noise(n, rng):
    """Approximately pink noise, unit RMS."""
    w = rng.standard_normal(n)
    spec = np.fft.rfft(w)
    f = np.fft.rfftfreq(n, 1 / FS)
    f[0] = f[1]
    spec /= np.sqrt(f / 1000.0)
    x = np.fft.irfft(spec, n)
    return x / np.sqrt(np.mean(x ** 2))


def bulk_lag(mic, x):
    """Delay of the microphone signal against the played signal in samples."""
    n = min(len(mic), len(x))
    c = fftconvolve(mic[:n], x[:n][::-1])
    return int(np.argmax(np.abs(c))) - (n - 1)


def estimate_irs(x, mic, nfft, taps):
    """2 x 2 cross-spectral estimate of the impulse responses.

    x is [n][2] speaker signals, mic is [n][2] microphone signals, both
    aligned. Returns irs[mic][spk][taps].
    """
    hop = nfft // 2
    win = np.hanning(nfft)
    nseg = (len(x) - nfft) // hop
    sxx = np.zeros((nfft // 2 + 1, 2, 2), dtype=complex)
    syx = np.zeros((nfft // 2 + 1, 2, 2), dtype=complex)
    for i in range(nseg):
        s = i * hop
        X = np.fft.rfft(x[s:s + nfft] * win[:, None], axis=0)    # [f][spk]
        Y = np.fft.rfft(mic[s:s + nfft] * win[:, None], axis=0)  # [f][mic]
        sxx += X[:, :, None] * X[:, None, :].conj()
        syx += Y[:, :, None] * X[:, None, :].conj()
    H = np.einsum('fms,fst->fmt', syx, np.linalg.pinv(sxx))  # [f][mic][spk]
    h = np.fft.irfft(H, nfft, axis=0)                        # [t][mic][spk]
    h = np.transpose(h, (1, 2, 0))[:, :, :taps]
    # Fade out the last 10 %
    nf = taps // 10
    h[:, :, -nf:] *= np.hanning(2 * nf)[nf:]
    return h


def predict(irs, x):
    """Microphone signals [n][2] from speaker signals [n][2] with irs."""
    n = len(x)
    out = np.zeros((n, 2))
    for m in range(2):
        for s in range(2):
            out[:, m] += fftconvolve(x[:, s], irs[m, s])[:n]
    return out


def measure_paths(args, noise_psd_mean):
    """Play independent noise on both speakers at several levels.

    Returns the impulse responses at MODEL_FS from the reference level and the
    unexplained echo fraction at each level.
    """
    rng = np.random.default_rng(1)
    levels = [float(v) for v in args.noise_levels.split(',')]
    n = int(args.excite_s * FS)
    taps = int(args.ir_ms * MODEL_FS / 1000)
    pre = int(args.pre_ms * MODEL_FS / 1000)
    nfft = 1 << int(np.ceil(np.log2(4 * taps)))
    results = []
    irs_ref = None
    for lev in levels:
        a = 10 ** (lev / 20)
        x = np.stack([pink_noise(n, rng), pink_noise(n, rng)], axis=1) * a
        x = np.clip(x, -0.99, 0.99)
        r = play_record(args, x, f'noise_{-lev:.0f}', rec_extra=1.0)
        x16 = resample_poly(x, MODEL_FS, FS, axis=0)
        m16 = resample_poly(r, MODEL_FS, FS, axis=0)
        lag = bulk_lag(m16.mean(axis=1), x16.sum(axis=1))
        start = lag - pre
        m_al = m16[start:start + len(x16)]
        x_al = x16[:len(m_al)]
        irs = estimate_irs(x_al, m_al, nfft, taps)
        # Unexplained fraction, skip the first and last second
        p = predict(irs, x_al)
        s0, s1 = MODEL_FS, len(m_al) - MODEL_FS
        err = m_al[s0:s1] - p[s0:s1]
        sig = np.mean(m_al[s0:s1] ** 2)
        unexpl = np.mean(err ** 2) / sig
        noise = np.sum(noise_psd_mean) * (MODEL_FS / 2) / len(noise_psd_mean) / sig
        dist = max(unexpl - noise, 1e-9)
        sigma2 = float(np.mean(x16 ** 2))
        results.append({'level_db': lev, 'sigma2': sigma2,
                        'mic_dbfs': float(10 * np.log10(sig)),
                        'unexplained_db': float(10 * np.log10(unexpl)),
                        'noise_db': float(10 * np.log10(noise)),
                        'distortion_db': float(10 * np.log10(dist))})
        print(f'Noise {lev:6.1f} dBFS: mic {results[-1]["mic_dbfs"]:6.1f} dBFS, '
              f'unexplained {results[-1]["unexplained_db"]:6.1f} dB, noise '
              f'{results[-1]["noise_db"]:6.1f} dB, distortion {results[-1]["distortion_db"]:6.1f} dB')
        if lev == args.ref_level:
            irs_ref = irs
    if irs_ref is None:
        irs_ref = irs
    return irs_ref, results


def fit_nonlinearity(results):
    """Fit a2, a3 >= 0 to the distortion fractions.

    For y = x + a2 x^2 + a3 x^3 with Gaussian x of variance s2 the part that is
    uncorrelated with x is a fraction 2 a2^2 s2 + 6 a3^2 s2^2 of the signal
    power. A constant fraction c0 takes the level independent model error,
    e.g. small echo path changes during the recording. Fit with non-negative
    least squares to the levels where the noise does not dominate.

    Returns a2, a3 and the model error fraction c0 in dB.
    """
    from scipy.optimize import nnls
    use = [r for r in results if r['noise_db'] < r['unexplained_db'] - 3] or results[-2:]
    s2 = np.array([r['sigma2'] for r in use])
    d = np.array([10 ** (r['distortion_db'] / 10) for r in use])
    A = np.stack([np.ones_like(s2), 2 * s2, 6 * s2 ** 2], axis=1)
    # Weight by 1 / d to fit the fractions in relative terms
    coef, _ = nnls(A / d[:, None], np.ones_like(d))
    c0 = float(coef[0])
    a2, a3 = float(np.sqrt(coef[1])), float(np.sqrt(coef[2]))
    for r in results:
        model = c0 + 2 * a2 ** 2 * r['sigma2'] + 6 * a3 ** 2 * r['sigma2'] ** 2
        mark = '' if r in use else '  (noise limited, not used)'
        print(f'Distortion at {r["level_db"]:6.1f} dBFS: measured {r["distortion_db"]:6.1f} dB, '
              f'model {10 * np.log10(model + 1e-12):6.1f} dB{mark}')
    c0_db = float(10 * np.log10(c0 + 1e-12))
    print(f'Nonlinearity: a2 {a2:.4f}, a3 {a3:.4f}, level independent model error {c0_db:.1f} dB')
    return a2, a3, c0_db


def validate(args, model):
    """Compare the model prediction with a real recording of music."""
    fs_c, clip = wavfile.read(os.path.expanduser(args.clip))
    clip = clip[int(args.val_start * fs_c):int((args.val_start + args.val_s) * fs_c)]
    clip = clip.astype(np.float64) / 32768
    if fs_c != FS:
        clip = resample_poly(clip, FS, fs_c, axis=0)
    print('Validation: playing music')
    r = play_record(args, clip, 'validate', rec_extra=1.0)
    x = resample_poly(clip, MODEL_FS, FS, axis=0)
    irs = model['irs']
    a2, a3 = model['nl_a2'], model['nl_a3']
    # Coarse alignment at 48 kHz, then search the 48 kHz shift that the model
    # predicts best, the 16 kHz model cannot represent fractional offsets
    pre48 = int(args.pre_ms * FS / 1000)
    lag48 = bulk_lag(r.mean(axis=1), clip.sum(axis=1))
    p_lin = predict(irs, x)
    best = None
    for k in range(-9, 10):
        st = lag48 - pre48 + k
        m16 = resample_poly(r[st:st + len(clip)], MODEL_FS, FS, axis=0)
        n = min(len(m16), len(p_lin))
        s0, s1 = 2 * MODEL_FS, n - MODEL_FS
        e = np.mean((m16[s0:s1] - p_lin[s0:s1]) ** 2)
        if best is None or e < best[0]:
            best = (e, k, m16[:n])
    m_al = best[2]
    x = x[:len(m_al)]
    print(f'Validation: best 48 kHz shift {best[1]:+d} samples')
    res = {}
    s0, s1 = 2 * MODEL_FS, len(m_al) - MODEL_FS
    sig = np.mean(m_al[s0:s1] ** 2)
    for name, xx in (('linear', x), ('nonlinear', x + a2 * x ** 2 + a3 * x ** 3)):
        p = predict(irs, xx)
        g = np.sum(m_al[s0:s1] * p[s0:s1]) / np.sum(p[s0:s1] ** 2)
        e_raw = np.mean((m_al[s0:s1] - p[s0:s1]) ** 2) / sig
        e_fit = np.mean((m_al[s0:s1] - g * p[s0:s1]) ** 2) / sig
        res[name] = {'gain_db': float(20 * np.log10(abs(g))),
                     'residual_db': float(10 * np.log10(e_raw)),
                     'residual_gain_fit_db': float(10 * np.log10(e_fit))}
        print(f'Validation {name:9s}: unexplained {res[name]["residual_db"]:6.1f} dB, '
              f'with best gain ({res[name]["gain_db"]:+.1f} dB) '
              f'{res[name]["residual_gain_fit_db"]:6.1f} dB of the microphone signal')
    noise = np.sum(model['noise_psd_mean']) * (MODEL_FS / 2) / len(model['noise_psd_mean']) / sig
    res['noise_rel_db'] = float(10 * np.log10(noise))
    res['mic_dbfs'] = float(10 * np.log10(sig))
    print(f'Validation: microphone {res["mic_dbfs"]:.1f} dBFS, noise {res["noise_rel_db"]:.1f} dB of it')
    return res


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--out', default=os.path.expanduser('~/aec_path_model.npz'))
    p.add_argument('--work', default='/tmp/aec_measure')
    p.add_argument('--card', default='0')
    p.add_argument('--play-dev', default='plughw:0,2')
    p.add_argument('--mic-dev', default='hw:0,4')
    p.add_argument('--volume-ctl', default='Pre Mixer Speaker Playback Volume')
    p.add_argument('--volume', type=int, default=40, help='speaker volume during the measurement')
    p.add_argument('--lead', type=float, default=1.5)
    p.add_argument('--noise-s', type=float, default=10.0)
    p.add_argument('--excite-s', type=float, default=12.0, help='noise excitation length')
    p.add_argument('--noise-levels', default='-30,-24,-18,-12',
                   help='RMS levels of the noise excitation in dBFS')
    p.add_argument('--ref-level', type=float, default=-18.0,
                   help='excitation level of the stored impulse responses')
    p.add_argument('--ir-ms', type=float, default=200.0, help='impulse response length')
    p.add_argument('--pre-ms', type=float, default=4.0,
                   help='impulse response start before the cross-correlation peak')
    p.add_argument('--clip', required=True,
                   help='far-end music clip, a 16-bit WAV file, e.g. with varying stereo content')
    p.add_argument('--val-start', type=float, default=0.0)
    p.add_argument('--val-s', type=float, default=20.0)
    p.add_argument('--bypass-ctl', action='append', default=None,
                   help='switch set off during the measurement, repeatable, '
                   'default the DRC and TDFB switches')
    args = p.parse_args()
    if args.bypass_ctl is None:
        args.bypass_ctl = BYPASS_CTLS

    orig_vol = amixer_get(args.card, args.volume_ctl).split(',')[0]
    controls = run(['amixer', '-c', args.card, 'controls'])
    bypass = [c for c in args.bypass_ctl if f"name='{c}'" in controls]
    orig_bypass = {c: amixer_get(args.card, c) for c in bypass}
    for c in bypass:
        amixer_set(args.card, c, 'off')
    print('Processing off: ' + ', '.join(f'{c} (was {v})' for c, v in orig_bypass.items()))
    amixer_set(args.card, args.volume_ctl, str(args.volume))
    try:
        noise = measure_noise(args)
        irs, levels = measure_paths(args, noise['noise_psd_mean'])
        a2, a3, c0_db = fit_nonlinearity(levels)
        model = dict(irs=irs, nl_a2=a2, nl_a3=a3, **noise)
        val = validate(args, model)
    finally:
        amixer_set(args.card, args.volume_ctl, orig_vol)
        for c, v in orig_bypass.items():
            amixer_set(args.card, c, v)

    meta = {'fs': MODEL_FS, 'volume': args.volume, 'volume_ctl': args.volume_ctl,
            'play_dev': args.play_dev, 'mic_dev': args.mic_dev, 'ir_ms': args.ir_ms,
            'pre_ms': args.pre_ms, 'bypassed': orig_bypass, 'excitation': levels, 'model_error_db': c0_db,
            'validation': val, 'date': time.strftime('%Y-%m-%d %H:%M')}
    np.savez(args.out, irs=irs, nl_a2=a2, nl_a3=a3, noise_freq=noise['noise_freq'],
             noise_psd=noise['noise_psd'], noise_psd_mean=noise['noise_psd_mean'],
             noise_corr=noise['noise_corr'],
             meta=json.dumps(meta))
    print(f'Model saved to {args.out}')


if __name__ == '__main__':
    main()
