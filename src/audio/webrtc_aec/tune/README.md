# SOF WebRTC AEC Tuning Tools

This directory contains tools to create and evaluate the configuration of the
SOF `webrtc_aec` component.

| Tool | Runs on | Purpose |
|------|---------|---------|
| `sof_webrtc_aec_blobs.m` | Matlab or Octave | Create the configuration blobs |
| `sof_aec_tune.py` | Device with speakers and microphones | Measure the ERLE of configuration variants with real echo |
| `sof_aec_measure_path.py` | Device with speakers and microphones | Measure an echo path model for the simulation |
| `sof_aec_tune_nocodec.py` | Nocodec device with SSP loopbacks | Measure the ERLE of configuration variants with simulated echo |

The Python tools need `numpy`, `scipy`, `alsa-utils` and `sof-ctl` on the
device, and `sox` for `sof_aec_tune.py`. They run as a user with access to
the ALSA devices, with no other audio client holding them. The far-end
signal is given with `--clip`, a 16-bit WAV file. Music with varying stereo
content is a good test signal. The configuration blob is applied at the next
stream start, so every run starts the streams again. The original blob, AEC
switch and speaker volume are restored at the end.

The variants are changes to the configuration blob that is in the control
at the start, by field names of `struct webrtc_aec_config`. There are
built-in variant sets (see `--list`) and custom variants are given with
`--set FIELD=VALUE` or `--variant NAME:FIELD=VALUE,FIELD=VALUE`. Each variant
is run `--repeat` times. The results are printed as a table sorted by the
total ERLE, the differences against the baseline, i.e. the original blob, are
shown too. They are also written to `summary.csv` and `results.json` in the
`--out` directory, together with the recordings.

## Real echo, sof_aec_tune.py

The tool plays the clip on the speakers and records at the same time the AEC
output and the raw microphone PCM. The ERLE is the raw microphone energy
against the AEC output energy, with the noise floor measured before the
playback removed from both. A run with the AEC switch off calibrates the
level difference of the two capture paths. The defaults match the SoundWire
topologies with a stereo echo reference AEC, e.g.
`sof-ptl-rt713-l3-rt1320-l12-aec-stereo.tplg`.

```
./sof_aec_tune.py --clip music.wav --duration 60
./sof_aec_tune.py --clip music.wav --variant d12:aec3_delay_ms=12 --repeat 3
```

The result depends on the room and on any sound in it during the runs, so
near-end sound such as speech lowers the ERLE.

## Simulated echo, sof_aec_measure_path.py and sof_aec_tune_nocodec.py

For repeatable results the microphone signal can be simulated. First the
echo path model is measured on a device with speakers and microphones. The
SOF DRC and TDFB processing is switched off during the measurement:

```
./sof_aec_measure_path.py --clip music.wav --out ~/aec_path_model.npz
```

The model contains the impulse responses from each speaker channel to each
microphone channel, a polynomial speaker nonlinearity and the ambient and
microphone self noise spectra. The model is validated with the clip, the
part of the echo not explained by the model is printed.

Then the model is copied to a nocodec device with the
`sof-ptl-nocodec-webrtc-aec-2r1c.tplg` or similar topology. The far end is
played to the echo reference SSP loopback PCM and the simulated microphone
signal to the microphone SSP loopback PCM, synchronously with an ALSA multi
PCM. The AEC output is recorded and the ERLE is computed against the known
echo. A near-end talker can be added with `--double-talk`, then the
attenuation of the near-end speech and the ERLE in double talk are reported
too. The speaker nonlinearity, echo delay and noise level can be overridden.

```
./sof_aec_tune_nocodec.py --clip music.wav --backend float
./sof_aec_tune_nocodec.py --clip music.wav --double-talk --set float_mu_permille=700
./sof_aec_tune_nocodec.py --clip music.wav --nl-a3 0.3 --variants baseline
```

The SSP loopbacks of the nocodec topologies pass only the first channel, so
by default the far end is downmixed to mono before the echo path model and
both microphone channels carry the microphone average. Option `--stereo`
keeps the channels separate for a setup where the loopbacks pass both
channels.
