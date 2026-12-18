#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Measure the SOF webrtc_aec echo cancellation with different configurations.

Each run sets the "AEC config" bytes control blob, plays a far-end clip on the
device speakers and records at the same time the AEC output PCM and the raw
microphone PCM. The ERLE is computed from the recordings: the raw microphone
energy against the AEC output energy, both with the noise floor measured before
the playback removed. A run with the AEC switch off calibrates the level
difference of the two capture paths, so that the ERLE is 0 dB without AEC.

The configuration takes effect at the next stream start, so every run starts
the streams again. The original blob and AEC switch are restored at the end.

Examples:
  sof_aec_tune.py --clip music.wav        # built-in sweep, 2 repeats
  sof_aec_tune.py --clip music.wav --variants baseline mic_delay_12 --repeat 3
  sof_aec_tune.py --clip music.wav --set aec3_adapt_rate_pct=70 --set mic_delay_ms=12
  sof_aec_tune.py --clip music.wav --variant d20:aec3_delay_ms=20 --variant m0:mic_delay_ms=0
  sof_aec_tune.py --list                  # show the built-in variants
"""

import argparse
import csv
import json
import os
import re
import subprocess
import sys
import time

import numpy as np
from scipy.io import wavfile
from scipy.signal import correlate, resample_poly

# struct webrtc_aec_config in src/audio/webrtc_aec/webrtc_aec.h
FIELDS = [
    'backend', 'suppression', 'mic_delay_ms', 'downmix_ref',
    'float_delay_ms', 'float_ref_gain', 'float_linear_output',
    'float_mu_permille', 'float_delay_agnostic', 'aec3_delay_ms',
    'aec3_external_delay_est', 'aec3_filter_blocks', 'aec3_coarse_filter',
    'aec3_coarse_filter_blocks', 'aec3_linear_output', 'aec3_adapt_rate_pct',
    'aec3_stereo_content_detect', 'aec3_arena_kb', 'aecm_delay_ms',
    'aecm_filter_len_ms',
]

SOF_ABI_MAGIC = 0x34464f53
SOF_CTRL_CMD_BINARY = 3

# Variants of the baseline (the blob in the control at start). These do not
# add complexity: the filter lengths are not increased and the delay search
# stays off. Reference variants that cost more are marked with "ref_".
VARIANTS = {
    'baseline': {},
    'mic_delay_4': {'mic_delay_ms': 4},
    'mic_delay_12': {'mic_delay_ms': 12},
    'aec3_delay_4': {'aec3_delay_ms': 4},
    'aec3_delay_12': {'aec3_delay_ms': 12},
    'aec3_delay_16': {'aec3_delay_ms': 16},
    'adapt_30': {'aec3_adapt_rate_pct': 30},
    'adapt_75': {'aec3_adapt_rate_pct': 75},
    'adapt_100': {'aec3_adapt_rate_pct': 100},
    'coarse_output_off': {'aec3_coarse_filter': 0},
    'coarse_blocks_2': {'aec3_coarse_filter_blocks': 2},
    'filter_blocks_6': {'aec3_filter_blocks': 6},
    'ref_filter_blocks_12': {'aec3_filter_blocks': 12},
}

DEFAULT_SWEEP = [k for k in VARIANTS if not k.startswith('ref_')]


def run(cmd, **kw):
    """Run a command and return its stdout, raise on failure."""
    return subprocess.run(cmd, check=True, capture_output=True, text=True,
                          **kw).stdout


def read_blob(card, ctl):
    """Read the AEC config blob, return the payload words and the ABI value."""
    # With -r the last line has only the payload words, no headers
    out = run(['sof-ctl', '-i', '4', '-D', card, '-c', f'name={ctl}', '-r'])
    abi = re.search(r'abi (\d+):(\d+):(\d+)', out)
    words = [int(v) for v in out.strip().splitlines()[-1].split(',')]
    if len(words) != len(FIELDS):
        raise RuntimeError(f'expected {len(FIELDS)} config words, got {len(words)}')
    abi_val = (int(abi.group(1)) << 24) | (int(abi.group(2)) << 12) | int(abi.group(3))
    return words, abi_val


def write_blob(card, ctl, cfg, abi, path):
    """Write the configuration dict to the AEC config control."""
    payload = [cfg[f] for f in FIELDS]
    size = 4 * len(payload)
    hdr = [SOF_ABI_MAGIC, 1, size, abi, 0, 0, 0, 0]
    words = [SOF_CTRL_CMD_BINARY, 4 * len(hdr) + size] + hdr + payload
    with open(path, 'w') as f:
        f.write(','.join(str(w) for w in words) + '\n')
    run(['sof-ctl', '-i', '4', '-D', card, '-c', f'name={ctl}', '-s', path])
    got, _ = read_blob(card, ctl)
    if got[:len(payload)] != payload:
        raise RuntimeError(f'blob readback mismatch: {got} != {payload}')


def set_switch(card, name, value):
    run(['amixer', '-q', '-c', card.split(':')[-1], 'cset', f'name={name}', value])


def get_switch(card, name):
    out = run(['amixer', '-c', card.split(':')[-1], 'cget', f'name={name}'])
    return re.findall(r': values=(\w+)', out)[-1]


def capture(args, clip, tag, tries=3):
    """Record while playing, retry if a PCM is busy, e.g. opened briefly by
    a PipeWire that starts with a new login session."""
    for i in range(tries):
        try:
            return capture_once(args, clip, tag)
        except (RuntimeError, subprocess.CalledProcessError) as e:
            if i == tries - 1:
                raise
            print(f'{tag}: {e}, retrying in 5 s')
            time.sleep(5)


def capture_once(args, clip, tag):
    """Record the AEC and raw microphone PCMs while playing the clip."""
    aec_wav = os.path.join(args.out, f'{tag}_aec.wav')
    raw_wav = os.path.join(args.out, f'{tag}_raw.wav')
    secs = str(int(np.ceil(args.lead + args.duration + 1)))
    rec_aec = subprocess.Popen(['arecord', '-q', '-D', args.aec_dev, '-f', 'S16_LE',
                                '-r', str(args.aec_rate), '-c', '1', '-d', secs, aec_wav])
    rec_raw = subprocess.Popen(['arecord', '-q', '-D', args.mic_dev, '-f', 'S16_LE',
                                '-r', '48000', '-c', '2', '-d', secs, raw_wav])
    time.sleep(args.lead)
    if rec_aec.poll() is not None or rec_raw.poll() is not None:
        for p in (rec_aec, rec_raw):
            if p.poll() is None:
                p.terminate()
                p.wait()
        raise RuntimeError('arecord failed to start')
    try:
        subprocess.run(['aplay', '-q', '-D', args.play_dev, clip], check=True)
    except subprocess.CalledProcessError:
        for p in (rec_aec, rec_raw):
            p.terminate()
            p.wait()
        raise
    for p in (rec_aec, rec_raw):
        if p.wait() != 0:
            raise RuntimeError('arecord failed')
    return aec_wav, raw_wav


def load(aec_wav, raw_wav, aec_rate):
    """Return the AEC output and the raw microphone mean at the AEC rate."""
    _, a = wavfile.read(aec_wav)
    _, r = wavfile.read(raw_wav)
    r = r.astype(np.float64).mean(axis=1)
    r = resample_poly(r, aec_rate, 48000)
    a = a.astype(np.float64)
    n = min(len(a), len(r))
    return a[:n], r[:n]


def align(a, r, fs, t0, t1):
    """Shift the raw microphone to the AEC output, return the shifted signal."""
    s, e = int(t0 * fs), int(t1 * fs)
    env_a = np.abs(a[s:e])
    env_r = np.abs(r[s:e])
    c = correlate(env_a - env_a.mean(), env_r - env_r.mean(), mode='full', method='fft')
    lag = int(np.argmax(c)) - (e - s - 1)
    return np.roll(r, lag), lag


def power(x):
    return float(np.mean(x * x)) + 1e-9


def noise_window(fs, args):
    """Sample range of the quiet lead-in, after the stream start transient."""
    return int(max(args.lead - 1.5, 0.3) * fs), int((args.lead - 0.1) * fs)


def analyze(a, r, fs, args, cal_db):
    """Compute the ERLE per second and the summary values of one run."""
    # Noise floor from the quiet lead-in, skip the stream start transient
    n0, n1 = noise_window(fs, args)
    noise_a, noise_r = power(a[n0:n1]), power(r[n0:n1])
    p0 = args.lead
    r, lag = align(a, r, fs, p0 + 1, p0 + args.duration)
    erle = []
    for i in range(int(args.duration)):
        s, e = int((p0 + i) * fs), int((p0 + i + 1) * fs)
        pr = max(power(r[s:e]) - noise_r, noise_r * 0.01)
        pa = max(power(a[s:e]) - noise_a, noise_a * 0.01)
        erle.append(10 * np.log10(pr / pa) - cal_db)
    erle = np.array(erle)
    steady = float(np.median(erle[len(erle) // 2:]))
    # Convergence: first second within 3 dB of the steady state
    conv = next((i + 1 for i, v in enumerate(erle) if v >= steady - 3.0), len(erle))
    s, e = int((p0 + 1) * fs), int((p0 + args.duration) * fs)
    pr = max(power(r[s:e]) - noise_r, noise_r * 0.01)
    pa = max(power(a[s:e]) - noise_a, noise_a * 0.01)
    total = 10 * np.log10(pr / pa) - cal_db
    floor_margin = 10 * np.log10(power(a[s:e]) / noise_a)
    echo_to_noise = 10 * np.log10(power(r[s:e]) / noise_r)
    return {
        'erle_total_db': round(float(total), 2),
        'erle_steady_db': round(steady, 2),
        'erle_first5_db': round(float(np.mean(erle[:5])), 2),
        'converge_s': conv,
        'out_above_noise_db': round(float(floor_margin), 1),
        'echo_to_noise_db': round(float(echo_to_noise), 1),
        'lag_ms': round(lag * 1000 / fs, 1),
        'erle_per_s': [round(float(v), 1) for v in erle],
    }


def calibrate(a, r, fs, args):
    """Level difference of the raw and AEC paths with the AEC switch off."""
    n0, n1 = noise_window(fs, args)
    noise_a, noise_r = power(a[n0:n1]), power(r[n0:n1])
    r, _ = align(a, r, fs, args.lead + 1, args.lead + args.duration)
    s, e = int((args.lead + 1) * fs), int((args.lead + args.duration) * fs)
    return 10 * np.log10((power(r[s:e]) - noise_r) / (power(a[s:e]) - noise_a))


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--clip',
                   help='far-end music clip, a 16-bit WAV file, e.g. with varying stereo content')
    p.add_argument('--start', type=float, default=0.0, help='clip start in s')
    p.add_argument('--duration', type=float, default=60.0, help='clip length in s')
    p.add_argument('--variants', nargs='*', default=None,
                   help='built-in variants to run, default all but ref_*')
    p.add_argument('--set', action='append', default=[], metavar='FIELD=VALUE',
                   help='run one custom variant on top of the baseline')
    p.add_argument('--variant', action='append', default=[],
                   metavar='NAME:FIELD=VALUE[,FIELD=VALUE]',
                   help='add a named custom variant, can be repeated')
    p.add_argument('--repeat', type=int, default=2, help='runs per variant')
    p.add_argument('--out', default='/tmp/aec_tune', help='output directory')
    p.add_argument('--card', default='hw:0')
    p.add_argument('--ctl', default='AEC config')
    p.add_argument('--switch', default='AEC switch')
    p.add_argument('--play-dev', default='plughw:0,2', help='far-end speaker PCM')
    p.add_argument('--aec-dev', default='hw:0,14', help='AEC output capture PCM')
    p.add_argument('--aec-rate', type=int, default=16000)
    p.add_argument('--mic-dev', default='hw:0,4', help='raw microphone capture PCM')
    p.add_argument('--lead', type=float, default=3.0,
                   help='seconds of capture before playback, for the noise floor')
    p.add_argument('--volume-ctl', default='Pre Mixer Speaker Playback Volume')
    p.add_argument('--volume', type=int, default=40,
                   help='far-end volume control value during the test, '
                   '-1 to keep the current value')
    p.add_argument('--list', action='store_true', help='list the variants and exit')
    args = p.parse_args()

    if args.list:
        for k, v in VARIANTS.items():
            print(f'{k:22s} {v}')
        return
    if not args.clip:
        p.error('--clip is required')

    os.makedirs(args.out, exist_ok=True)
    clip = os.path.join(args.out, 'clip.wav')
    run(['sox', args.clip, '-r', '48000', '-c', '2', '-b', '16', clip,
         'trim', str(args.start), str(args.duration)])

    words, abi = read_blob(args.card, args.ctl)
    base = dict(zip(FIELDS, words))
    orig_switch = get_switch(args.card, args.switch)
    orig_volume = get_switch(args.card, args.volume_ctl)
    if args.volume >= 0:
        set_switch(args.card, args.volume_ctl, str(args.volume))
    blob_path = os.path.join(args.out, 'blob.txt')

    def parse_settings(items):
        over = {}
        for kv in items:
            k, v = kv.split('=')
            if k not in FIELDS:
                sys.exit(f'unknown field {k}, fields: {", ".join(FIELDS)}')
            over[k] = int(v)
        return over

    if args.set or args.variant:
        variants = {'baseline': {}}
        if args.set:
            variants['custom'] = parse_settings(args.set)
        for v in args.variant:
            name, _, items = v.partition(':')
            variants[name] = parse_settings(items.split(','))
        for n in args.variants or []:
            variants[n] = VARIANTS[n]
    else:
        names = args.variants or DEFAULT_SWEEP
        unknown = [n for n in names if n not in VARIANTS]
        if unknown:
            sys.exit(f'unknown variants {unknown}, see --list')
        variants = {n: VARIANTS[n] for n in names}

    print(f'Baseline blob: {words}')
    print(f'Clip {args.clip} {args.start:g} - {args.start + args.duration:g} s, '
          f'{len(variants)} variants x {args.repeat} runs')
    results = []
    try:
        # Path level calibration with the AEC off
        write_blob(args.card, args.ctl, base, abi, blob_path)
        set_switch(args.card, args.switch, 'off')
        a, r = load(*capture(args, clip, 'aec_off'), args.aec_rate)
        cal_db = calibrate(a, r, args.aec_rate, args)
        off = analyze(a, r, args.aec_rate, args, cal_db)
        print(f'AEC off: path calibration {cal_db:+.2f} dB, '
              f'residual {off["erle_total_db"]:+.2f} dB, '
              f'echo {off["echo_to_noise_db"]:.1f} dB above noise')
        set_switch(args.card, args.switch, 'on')

        # Interleave the variants in each repeat round to spread drift
        for rep in range(args.repeat):
            for name, over in variants.items():
                cfg = dict(base, **over)
                write_blob(args.card, args.ctl, cfg, abi, blob_path)
                tag = f'{name}_{rep + 1}'
                a, r = load(*capture(args, clip, tag), args.aec_rate)
                res = analyze(a, r, args.aec_rate, args, cal_db)
                res.update({'variant': name, 'run': rep + 1, 'settings': over})
                results.append(res)
                print(f'{tag:24s} ERLE total {res["erle_total_db"]:5.1f} dB, steady '
                      f'{res["erle_steady_db"]:5.1f} dB, first 5 s '
                      f'{res["erle_first5_db"]:5.1f} dB, converge {res["converge_s"]:2d} s, '
                      f'output {res["out_above_noise_db"]:4.1f} dB above noise'
                      + ('  NOISE LIMITED' if res['out_above_noise_db'] < 6 else ''))
    finally:
        write_blob(args.card, args.ctl, base, abi, blob_path)
        set_switch(args.card, args.switch, orig_switch)
        set_switch(args.card, args.volume_ctl, orig_volume)

    with open(os.path.join(args.out, 'results.json'), 'w') as f:
        json.dump({'baseline': base, 'calibration_db': cal_db, 'aec_off': off,
                   'runs': results}, f, indent=1)

    # Summary, mean over the repeats and the change from the baseline
    keys = ['erle_total_db', 'erle_steady_db', 'erle_first5_db', 'converge_s']
    summary = {}
    for name in variants:
        rs = [x for x in results if x['variant'] == name]
        summary[name] = {k: float(np.mean([x[k] for x in rs])) for k in keys}
        summary[name]['spread_db'] = float(np.ptp([x['erle_total_db'] for x in rs]))
    b = summary.get('baseline')
    print()
    print(f'{"variant":22s} {"total":>6s} {"d":>5s} {"steady":>6s} {"d":>5s} '
          f'{"1st5s":>6s} {"d":>5s} {"conv":>5s} {"spread":>6s}')
    with open(os.path.join(args.out, 'summary.csv'), 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['variant', 'settings'] + keys + ['spread_db'])
        for name in sorted(summary, key=lambda n: -summary[n]['erle_total_db']):
            s = summary[name]
            d = {k: s[k] - b[k] if b else 0.0 for k in keys}
            print(f'{name:22s} {s["erle_total_db"]:6.1f} {d["erle_total_db"]:+5.1f} '
                  f'{s["erle_steady_db"]:6.1f} {d["erle_steady_db"]:+5.1f} '
                  f'{s["erle_first5_db"]:6.1f} {d["erle_first5_db"]:+5.1f} '
                  f'{s["converge_s"]:5.1f} {s["spread_db"]:6.1f}')
            w.writerow([name, json.dumps(variants[name])] + [round(s[k], 2) for k in keys]
                       + [round(s['spread_db'], 2)])
    print(f'\nResults in {args.out}: summary.csv, results.json, recordings')


if __name__ == '__main__':
    main()
