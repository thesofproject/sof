#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Repeatable AEC tests on a nocodec (SSP loopback) AEC topology.

The microphone signal is simulated from an echo path model measured on a
real device with sof_aec_measure_path.py:

  mic = FIR(speaker nonlinearity(far end)) delayed + ambient and mic noise
        + optional near-end speech

The far end goes to the echo reference playback PCM and the simulated
microphone signal to the microphone loopback playback PCM, both from one
4 channel file through an ALSA multi PCM, so that they start together. The
AEC output is recorded from the capture PCM. Since all signal components are
known, the ERLE is computed against the known echo, and with near-end speech
the near-end attenuation in double talk is computed against the known
near-end signal.

The nocodec SSP0 and SSP2 loopbacks of the 2r1c topology pass only channel 0
(duplicated to channel 1), so by default the far end is mono and both
microphone channels carry the microphone average, see --stereo.

A short chirp in the microphone channels before the far end, without a
reference, passes the AEC unchanged and aligns the output to the generated
signals in every run.

Each run sets the AEC config blob, the configuration takes effect at the next
stream start. The original blob and AEC switch are restored at the end.

Examples:
  sof_aec_tune_nocodec.py --clip music.wav --backend float  # Float AEC sweep
  sof_aec_tune_nocodec.py --clip music.wav --variant d12:aec3_delay_ms=12 --repeat 3
  sof_aec_tune_nocodec.py --clip music.wav --double-talk --set float_mu_permille=300
  sof_aec_tune_nocodec.py --clip music.wav --nl-a3 0.3 --variants baseline
  sof_aec_tune_nocodec.py --clip music.wav --generate-only
"""

import argparse
import csv
import json
import os
import subprocess
import sys
import time

import numpy as np
from scipy.io import wavfile
from scipy.signal import chirp, fftconvolve, firwin2, resample_poly

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sof_aec_tune as at  # noqa: E402  blob and control helpers, AEC3 variants

FS = 16000

FLOAT_VARIANTS = {
    'baseline': {},
    'float_delay_4': {'float_delay_ms': 4},
    'float_delay_8': {'float_delay_ms': 8},
    'mic_delay_4': {'mic_delay_ms': 4},
    'mic_delay_12': {'mic_delay_ms': 12},
    'ref_gain_8': {'float_ref_gain': 8},
    'ref_gain_32': {'float_ref_gain': 32},
    'mu_300': {'float_mu_permille': 300},
    'mu_700': {'float_mu_permille': 700},
    'nlp_on': {'float_linear_output': 0},
}

MULTI_CONF = """pcm.aec_nocodec_sim {
	type multi
	slaves.a.pcm "%s"
	slaves.a.channels 2
	slaves.b.pcm "%s"
	slaves.b.channels 2
	bindings.0 { slave a; channel 0; }
	bindings.1 { slave a; channel 1; }
	bindings.2 { slave b; channel 0; }
	bindings.3 { slave b; channel 1; }
}
"""


def load_clip(path, start, duration):
    """Far-end clip as float stereo at FS."""
    fs, x = wavfile.read(os.path.expanduser(path))
    x = x[int(start * fs):int((start + duration) * fs)].astype(np.float64) / 32768
    if x.ndim == 1:
        x = np.stack([x, x], axis=1)
    if fs != FS:
        x = resample_poly(x, FS, fs, axis=0)
    return x[:, :2]


def shaped_noise(n, freq, psd, rng):
    """Noise with the given one-sided PSD."""
    gain = np.sqrt(psd / np.max(psd))
    taps = firwin2(1025, freq / (FS / 2), gain)
    w = rng.standard_normal(n + len(taps))
    y = fftconvolve(w, taps)[len(taps):len(taps) + n]
    power = np.sum(psd) * (freq[1] - freq[0])
    return y * np.sqrt(power / np.mean(y ** 2))


def near_end_speech(n, level_db):
    """Near-end speech from the ALSA test words, repeated to n samples."""
    words = []
    for name in ('Front_Left', 'Front_Right', 'Rear_Center', 'Side_Left',
                 'Front_Center', 'Rear_Right', 'Side_Right', 'Rear_Left'):
        fs, w = wavfile.read(f'/usr/share/sounds/alsa/{name}.wav')
        w = w.astype(np.float64) / 32768
        if w.ndim > 1:
            w = w.mean(axis=1)
        words.append(resample_poly(w, FS, fs))
        words.append(np.zeros(int(0.3 * FS)))
    s = np.concatenate(words)
    s = np.tile(s, int(np.ceil(n / len(s))))[:n]
    active = np.abs(s) > 1e-4
    rms = np.sqrt(np.mean(s[active] ** 2))
    return s * 10 ** (level_db / 20) / rms


def speaker(x, a2, a3, clip_db):
    """Memoryless speaker nonlinearity and optional soft limiting."""
    y = x + a2 * x ** 2 + a3 * x ** 3
    if clip_db is not None:
        lim = 10 ** (clip_db / 20)
        y = lim * np.tanh(y / lim)
    return y


def generate(args, model):
    """Generate the far end, the microphone signal and its components."""
    rng = np.random.default_rng(args.seed)
    far = load_clip(args.clip, args.start, args.duration) * 10 ** (args.far_gain_db / 20)
    if not args.stereo:
        far[:] = far.mean(axis=1, keepdims=True)
    n = len(far)
    a2 = model['nl_a2'] if args.nl_a2 is None else args.nl_a2
    a3 = model['nl_a3'] if args.nl_a3 is None else args.nl_a3
    xs = speaker(far, a2, a3, args.clip_db)
    irs = model['irs']  # [mic][spk][taps]
    d = int(round(args.echo_delay_ms * FS / 1000))
    echo = np.zeros((n, 2))
    for m in range(2):
        for s in range(2):
            echo[:, m] += fftconvolve(xs[:, s], irs[m, s])[:n]
    echo = np.concatenate([np.zeros((d, 2)), echo])[:n]

    # Lead-in: noise only, the alignment chirp in the microphone channels only
    lead = int(args.lead * FS)
    marker_pos = int(0.5 * FS)
    t = np.arange(int(0.2 * FS)) / FS
    marker = 0.1 * chirp(t, 300, t[-1], 3000) * np.hanning(len(t))
    total = lead + n
    mic = np.zeros((total, 2))
    echo_full = np.zeros((total, 2))
    echo_full[lead:] = echo
    near = np.zeros(total)
    if args.near_start is not None:
        ns = lead + int(args.near_start * FS)
        near[ns:] = near_end_speech(total - ns, args.near_level_db)

    noise = np.zeros((total, 2))
    if not args.no_noise:
        g = 10 ** (args.noise_gain_db / 20)
        c = float(np.clip(model['noise_corr'], 0, 1))
        common = shaped_noise(total, model['noise_freq'], model['noise_psd_mean'], rng)
        for m in range(2):
            own = shaped_noise(total, model['noise_freq'], model['noise_psd'][m], rng)
            noise[:, m] = g * (np.sqrt(c) * common + np.sqrt(1 - c) * own)

    mic = echo_full + noise + near[:, None]
    if not args.stereo:
        mic[:] = mic.mean(axis=1, keepdims=True)
    mic[marker_pos:marker_pos + len(marker)] += marker[:, None]
    ref = np.zeros((total, 2))
    ref[lead:] = far
    info = {'a2': float(a2), 'a3': float(a3), 'echo_delay_samples': d,
            'lead': lead, 'marker_pos': marker_pos, 'marker_len': len(marker)}
    return {'mic': mic, 'ref': ref, 'echo': echo_full.mean(axis=1),
            'noise': noise.mean(axis=1), 'near': near, 'marker': marker, 'info': info}


def write_signals(args, sig):
    """Write the 4 channel playback file: microphone L/R, reference L/R."""
    out = np.concatenate([sig['mic'], sig['ref']], axis=1)
    peak = np.max(np.abs(out))
    if peak >= 1.0:
        print(f'WARNING: generated signal clips, peak {peak:.2f}')
    path = os.path.join(args.out, 'play4.wav')
    wavfile.write(path, FS, np.clip(out * 32767, -32768, 32767).astype(np.int16))
    return path


def capture(args, play4, tag, tries=3):
    """Play the 4 channel file and record the AEC output, retry if busy."""
    conf = os.path.join(args.out, 'multi.conf')
    with open(conf, 'w') as f:
        f.write(MULTI_CONF % (args.mic_play_dev, args.ref_play_dev))
    env = dict(os.environ, ALSA_CONFIG_PATH=f'/usr/share/alsa/alsa.conf:{conf}')
    out_wav = os.path.join(args.out, f'{tag}_out.wav')
    secs = str(int(np.ceil(args.lead + args.duration + 1.5)))
    for i in range(tries):
        rec = subprocess.Popen(['arecord', '-q', '-D', args.aec_dev, '-f', 'S16_LE',
                                '-r', str(FS), '-c', '1', '-d', secs, out_wav])
        time.sleep(0.3)
        if rec.poll() is not None:
            print(f'{tag}: arecord failed, retrying in 5 s')
            time.sleep(5)
            continue
        p = subprocess.run(['aplay', '-q', '-D', 'aec_nocodec_sim', play4], env=env)
        if rec.wait() == 0 and p.returncode == 0:
            _, y = wavfile.read(out_wav)
            return y.astype(np.float64) / 32768
        print(f'{tag}: playback or capture failed, retrying in 5 s')
        time.sleep(5)
    raise RuntimeError(f'{tag}: capture failed')


def align(y, sig):
    """Locate the chirp in the output, return the output aligned to the signals."""
    info = sig['info']
    m = sig['marker']
    search = y[:int((info['marker_pos'] + 2 * FS))]
    c = fftconvolve(search, m[::-1])
    pos = int(np.argmax(np.abs(c))) - (len(m) - 1)
    off = pos - info['marker_pos']
    n = len(sig['echo'])
    out = np.zeros(n)
    src = y[max(off, 0):max(off, 0) + n - max(-off, 0)]
    out[max(-off, 0):max(-off, 0) + len(src)] = src
    return out, off


def power(x):
    return float(np.mean(x * x)) + 1e-15


def analyze(y, sig, args, cal_db):
    """ERLE per second against the known echo, and double talk values."""
    out, off = align(y, sig)
    info = sig['info']
    lead = info['lead']
    # Output noise floor from the lead-in after the chirp
    n0 = info['marker_pos'] + info['marker_len'] + int(0.2 * FS)
    noise_out = power(out[n0:lead - int(0.05 * FS)])
    g_cal = 10 ** (-cal_db / 10)
    far_end_s = int(args.duration if args.near_start is None else args.near_start)
    erle = []
    for i in range(far_end_s):
        s, e = lead + i * FS, lead + (i + 1) * FS
        pe = power(sig['echo'][s:e])
        po = max(power(out[s:e]) * g_cal - noise_out, 0.01 * noise_out)
        erle.append(10 * np.log10(pe / po))
    erle = np.array(erle)
    s, e = lead + FS, lead + far_end_s * FS
    pe = power(sig['echo'][s:e])
    po_raw = power(out[s:e]) * g_cal
    total = 10 * np.log10(pe / max(po_raw - noise_out, 0.01 * noise_out))
    steady = float(np.median(erle[len(erle) // 2:])) if len(erle) > 1 else float(total)
    conv = next((i + 1 for i, v in enumerate(erle) if v >= steady - 3.0), len(erle))
    res = {
        'erle_total_db': round(float(total), 2),
        'erle_steady_db': round(steady, 2),
        'erle_first5_db': round(float(np.mean(erle[:5])), 2),
        'converge_s': conv,
        'out_above_noise_db': round(float(10 * np.log10(po_raw / noise_out)), 1),
        'echo_to_noise_db': round(float(10 * np.log10(pe / power(sig['noise'][s:e]))), 1),
        'offset_samples': off,
        'erle_per_s': [round(float(v), 1) for v in erle],
    }
    if args.near_start is not None:
        s = lead + int((args.near_start + 1) * FS)
        e = lead + int(args.duration * FS)
        near = sig['near'][s:e]
        o = out[s:e] * np.sqrt(g_cal)
        g = np.dot(o, near) / np.dot(near, near)
        resid = o - g * near
        pr = max(power(resid) - noise_out, 0.01 * noise_out)
        res['near_gain_db'] = round(float(20 * np.log10(max(abs(g), 1e-6))), 2)
        res['erle_dt_db'] = round(float(10 * np.log10(power(sig['echo'][s:e]) / pr)), 2)
    return res


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--model', default=os.path.expanduser('~/aec_path_model.npz'))
    p.add_argument('--clip',
                   help='far-end music clip, a 16-bit WAV file, e.g. with varying stereo content')
    p.add_argument('--start', type=float, default=0.0)
    p.add_argument('--duration', type=float, default=60.0)
    p.add_argument('--far-gain-db', type=float, default=0.0,
                   help='far-end level change, 0 for the measured speaker volume')
    p.add_argument('--echo-delay-ms', type=float, default=8.0,
                   help='echo delay against the reference, the model impulse '
                   'responses start a few ms before the direct sound')
    p.add_argument('--nl-a2', type=float, default=None, help='override the model a2')
    p.add_argument('--nl-a3', type=float, default=None, help='override the model a3')
    p.add_argument('--clip-db', type=float, default=None,
                   help='soft limit the speaker at this level in dBFS')
    p.add_argument('--noise-gain-db', type=float, default=0.0)
    p.add_argument('--no-noise', action='store_true')
    p.add_argument('--near-start', type=float, default=None,
                   help='start of the near-end speech in s, none by default')
    p.add_argument('--double-talk', action='store_true',
                   help='near-end speech in the last third of the clip')
    p.add_argument('--near-level-db', type=float, default=-30.0,
                   help='near-end speech RMS level at the microphone in dBFS')
    p.add_argument('--stereo', action='store_true',
                   help='stereo far end and separate microphone channels. By '
                   'default the far end is downmixed before the speaker model '
                   'and both microphone channels carry the microphone average, '
                   'since the nocodec SSP loopbacks pass only channel 0')
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('--backend', choices=['aec3', 'float'], default='aec3',
                   help='built-in variant set')
    p.add_argument('--variants', nargs='*', default=None)
    p.add_argument('--variant', action='append', default=[],
                   metavar='NAME:FIELD=VALUE[,FIELD=VALUE]')
    p.add_argument('--set', action='append', default=[], metavar='FIELD=VALUE')
    p.add_argument('--repeat', type=int, default=2)
    p.add_argument('--out', default='/tmp/aec_tune_nocodec')
    p.add_argument('--card', default='hw:0')
    p.add_argument('--ctl', default='SSP0 Capture AEC config')
    p.add_argument('--switch', default='SSP0 Capture AEC Switch')
    p.add_argument('--mic-play-dev', default='hw:0,0', help='microphone loopback PCM')
    p.add_argument('--ref-play-dev', default='hw:0,2', help='echo reference PCM')
    p.add_argument('--aec-dev', default='hw:0,0', help='AEC output capture PCM')
    p.add_argument('--lead', type=float, default=2.0)
    p.add_argument('--generate-only', action='store_true')
    p.add_argument('--list', action='store_true')
    args = p.parse_args()

    builtin = at.VARIANTS if args.backend == 'aec3' else FLOAT_VARIANTS
    if args.list:
        for k, v in builtin.items():
            print(f'{k:22s} {v}')
        return
    if not args.clip:
        p.error('--clip is required')
    if args.double_talk and args.near_start is None:
        args.near_start = args.duration * 2 / 3

    os.makedirs(args.out, exist_ok=True)
    model = dict(np.load(os.path.expanduser(args.model)))
    meta = json.loads(str(model['meta']))
    sig = generate(args, model)
    play4 = write_signals(args, sig)
    print(f'Model {args.model}: measured {meta.get("date")}, volume {meta.get("volume")}, '
          f'validation {meta["validation"]["linear"]["residual_db"]:.1f} dB')
    print(f'Signals: echo delay {sig["info"]["echo_delay_samples"]} samples, a2 '
          f'{sig["info"]["a2"]:.3f}, a3 {sig["info"]["a3"]:.3f}, echo '
          f'{10 * np.log10(power(sig["echo"][sig["info"]["lead"]:])):.1f} dBFS, noise '
          f'{10 * np.log10(power(sig["noise"])):.1f} dBFS'
          + (f', near end from {args.near_start:g} s at {args.near_level_db:g} dBFS'
             if args.near_start is not None else ''))
    if args.generate_only:
        print(f'Wrote {play4}')
        return

    words, abi = at.read_blob(args.card, args.ctl)
    base = dict(zip(at.FIELDS, words))
    orig_switch = at.get_switch(args.card, args.switch)
    blob_path = os.path.join(args.out, 'blob.txt')

    def parse_settings(items):
        over = {}
        for kv in items:
            k, v = kv.split('=')
            if k not in at.FIELDS:
                sys.exit(f'unknown field {k}, fields: {", ".join(at.FIELDS)}')
            over[k] = int(v)
        return over

    if args.set or args.variant:
        variants = {'baseline': {}}
        if args.set:
            variants['custom'] = parse_settings(args.set)
        for v in args.variant:
            name, _, items = v.partition(':')
            variants[name] = parse_settings(items.split(','))
        for nm in args.variants or []:
            variants[nm] = builtin[nm]
    else:
        names = args.variants or [k for k in builtin if not k.startswith('ref_')]
        unknown = [nm for nm in names if nm not in builtin]
        if unknown:
            sys.exit(f'unknown variants {unknown}, see --list')
        variants = {nm: builtin[nm] for nm in names}

    print(f'Baseline blob: {words}')
    results = []
    try:
        at.write_blob(args.card, args.ctl, base, abi, blob_path)
        at.set_switch(args.card, args.switch, 'off')
        y = capture(args, play4, 'aec_off')
        out, _ = align(y, sig)
        lead = sig['info']['lead']
        mic_mean = sig['mic'].mean(axis=1)
        cal_db = 10 * np.log10(power(out[lead:]) / power(mic_mean[lead:]))
        print(f'AEC off: path gain {cal_db:+.2f} dB, echo '
              f'{10 * np.log10(power(sig["echo"][lead:]) / power(sig["noise"][lead:])):.1f} '
              f'dB above noise')
        at.set_switch(args.card, args.switch, 'on')

        for rep in range(args.repeat):
            for name, over in variants.items():
                at.write_blob(args.card, args.ctl, dict(base, **over), abi, blob_path)
                tag = f'{name}_{rep + 1}'
                res = analyze(capture(args, play4, tag), sig, args, cal_db)
                res.update({'variant': name, 'run': rep + 1, 'settings': over})
                results.append(res)
                dt = (f', near end {res["near_gain_db"]:+.1f} dB, ERLE in double talk '
                      f'{res["erle_dt_db"]:.1f} dB' if 'near_gain_db' in res else '')
                print(f'{tag:24s} ERLE total {res["erle_total_db"]:5.1f} dB, steady '
                      f'{res["erle_steady_db"]:5.1f} dB, first 5 s {res["erle_first5_db"]:5.1f} dB, '
                      f'converge {res["converge_s"]:2d} s' + dt
                      + ('  NOISE LIMITED' if res['out_above_noise_db'] < 6 else ''))
    finally:
        at.write_blob(args.card, args.ctl, base, abi, blob_path)
        at.set_switch(args.card, args.switch, orig_switch)

    with open(os.path.join(args.out, 'results.json'), 'w') as f:
        json.dump({'baseline': base, 'calibration_db': cal_db, 'signals': sig['info'],
                   'args': vars(args), 'runs': results}, f, indent=1)

    keys = ['erle_total_db', 'erle_steady_db', 'erle_first5_db', 'converge_s']
    if args.near_start is not None:
        keys += ['near_gain_db', 'erle_dt_db']
    summary = {}
    for name in variants:
        rs = [x for x in results if x['variant'] == name]
        summary[name] = {k: float(np.mean([x[k] for x in rs])) for k in keys}
        summary[name]['spread_db'] = float(np.ptp([x['erle_total_db'] for x in rs]))
    b = summary.get('baseline')
    hdr = f'{"variant":22s} {"total":>6s} {"d":>5s} {"steady":>6s} {"d":>5s} {"1st5s":>6s} {"d":>5s} {"conv":>5s}'
    if args.near_start is not None:
        hdr += f' {"near":>6s} {"ERLEdt":>6s}'
    print('\n' + hdr + f' {"spread":>6s}')
    with open(os.path.join(args.out, 'summary.csv'), 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['variant', 'settings'] + keys + ['spread_db'])
        for name in sorted(summary, key=lambda nm: -summary[nm]['erle_total_db']):
            s = summary[name]
            d = {k: s[k] - b[k] if b else 0.0 for k in keys}
            line = (f'{name:22s} {s["erle_total_db"]:6.1f} {d["erle_total_db"]:+5.1f} '
                    f'{s["erle_steady_db"]:6.1f} {d["erle_steady_db"]:+5.1f} '
                    f'{s["erle_first5_db"]:6.1f} {d["erle_first5_db"]:+5.1f} {s["converge_s"]:5.1f}')
            if args.near_start is not None:
                line += f' {s["near_gain_db"]:+6.1f} {s["erle_dt_db"]:6.1f}'
            print(line + f' {s["spread_db"]:6.1f}')
            w.writerow([name, json.dumps(variants[name])] + [round(s[k], 2) for k in keys]
                       + [round(s['spread_db'], 2)])
    print(f'\nResults in {args.out}: summary.csv, results.json, recordings')


if __name__ == '__main__':
    main()
