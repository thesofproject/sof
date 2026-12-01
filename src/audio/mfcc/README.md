# MFCC & PCAN Feature Extraction Architecture

This directory contains the **Mel-Frequency Cepstral Coefficients (MFCC)** feature extractor and integrated **PCAN (Per-Channel AGC Normalization)** audio pre-processing component for Sound Open Firmware (SOF).

---

## 1. Overview

The MFCC module converts raw streaming time-domain PCM audio into compact acoustic feature representations (e.g. 13-bin cepstral coefficients, 40-bin or 80-bin Mel spectrograms) suitable for on-device machine learning models such as wake-word classifiers (TFLM, microWakeWord) and speech recognition engines (Whisper).

When enabled, **PCAN** applies per-channel adaptive dynamic gain control and piecewise root dynamic range compression across time to suppress stationary background noise and normalize channel energy before feature quantization.

### Output modes

One build supports all output modes, selected at runtime by the configuration blob:

| Mode | Blob settings | Output per hop |
|---|---|---|
| Cepstral coefficients | `num_ceps > 0` | int16 Q9.7 widened to int32 |
| Mel log spectra | `num_ceps == 0` | int32 Q9.23 |
| PCAN Mel | `num_ceps == 0`, `enable_pcan` (needs `CONFIG_COMP_MFCC_PCAN`) | int8 |
| Soft AGC Mel (AGC8) | `num_ceps == 0`, `enable_agc8` | int8 Q1.7 |

AGC8 is a light alternative to PCAN without the per-channel noise estimate and the `tflite-micro` dependency. A single gain is added to all Q9.23 Mel log values of a hop. The gain attacks instantly to keep the hop peak at or below +1.0, and releases towards a target with a slower step when the VAD reports speech. The values are clamped to -1.0 .. +1.0 and converted to int8 Q1.7. The blob fields `agc_target`, `agc_floor` (Q8.7) and `agc_release`, `agc_release_speech` (Q9.23 per hop) set the parameters, zero selects the default.

The optional VAD (`enable_vad`) tracks a per-bin noise floor of the Q9.23 Mel log values, which follows the signal down instantly and rises slowly, and reports speech when the A-weighted mean of the values is more than a threshold above the A-weighted floor. In the Mel log and AGC8 modes the VAD sees the values after the `top_db` clamp, `mel_offset` and `mel_scale`. The Mel log and cepstral modes use `MFCC_VAD_ENERGY_THRESHOLD` (0.30, i.e. 12 dB above the floor with the Whisper scaling) and the noise floor rise `MFCC_VAD_NOISE_RISE_ALPHA` (0.003 per hop). AGC8 uses `MFCC_VAD_ENERGY_THRESHOLD_AGC8` (0.20) and the slower rise `MFCC_VAD_NOISE_RISE_ALPHA_SLOW` (0.001 per hop). In the PCAN mode the output comes from the linear Mel energies, so the clamp, offset and scale are skipped and the VAD sees the unclamped natural log Mel power. It then uses `MFCC_VAD_ENERGY_THRESHOLD_PCAN` (2.2, i.e. 9.6 dB above the floor) and the slower rise, which makes the decision independent of the input level. MicroWakeWord gates its detections with the VAD flag.

---

## 2. Architecture & Data Flow

```mermaid
graph LR
  In[Audio PCM Frame] --> Win[Windowing: Hamming/Hann]
  Win --> FFT[FFT: 512-pt]
  FFT --> Mel[Mel Filterbank: 40/80 Bins]
  Mel --> PCAN[PCAN Gain Normalization]
  PCAN --> Log[Log Scaling / dB]
  Log --> VAD[VAD / DTX Silence Gating]
  Log --> AGC8[Soft AGC int8]
  VAD --> AGC8
  Log --> DCT[DCT: Cepstral Matrix]
  DCT --> Lifter[Cepstral Lifter]
  Lifter --> Out[MFCC Output Features]
```

---

## 3. Dependencies

| Dependency | Purpose |
|---|---|
| **West Manifest (`west.yml`)** | Manages workspace dependencies including `tflite-micro` |
| **`tflite-micro`** | Provides Google's upstream Apache-2.0 `microfrontend` PCAN library (`pcan_gain_control.c`, `noise_reduction.c`) |
| **GNU Octave ($\ge 5.0$)** | Required for topology configuration generation (`tune/setup_mfcc.m`) and reference vector export |
| **CMake ($\ge 3.13$)** | SOF build system |
| **Zephyr SDK / Xtensa XCC** | DSP cross-compilation toolchains for Cadence HiFi3 / HiFi4 SIMD kernels |
| **CMocka** | Host unit testing framework |

---

## 4. Build & Tuning Instructions

### 4.1 Synchronize Dependencies via West
```bash
west update
```

### 4.2 Build Host Unit Tests
```bash
# Configure unit tests
cmake -S sof -B build_ut -DBUILD_UNIT_TESTS=ON -DBUILD_UNIT_TESTS_HOST=ON -DINIT_CONFIG=unit_test_defconfig

# Build all math and MFCC tests
cmake --build build_ut --target pcan
ctest --test-dir build_ut -R "pcan|auditory|dct|matrix|window|fft" --output-on-failure
```

### 4.3 Build Target DSP Firmware
```bash
west build -b intel_adsp_ace15_mtpm app
```

### 4.4 Generate Topology Configurations (Octave)
The tuning script generates binary configuration blobs and ALSA topology configurations:
```bash
cd src/audio/mfcc/tune
octave-cli --eval "setup_mfcc"
```
Available presets generated:
- `ceps13_compress_dtx.conf`: 13-bin cepstral features with VAD and DTX silence suppression.
- `mel80_compress.conf`: 80-bin linear Mel spectrogram features.
- `mel80_compress_dtx.conf`: 80-bin Whisper Mel spectrogram with VAD, VAD control updates and DTX silence suppression, for the host speech-to-text scripts.
- `mel80_pcan_compress.conf`: 80-bin Mel spectrogram with Google PCAN dynamic AGC normalization.

---

## 5. Configuration Options

- **`CONFIG_COMP_MFCC`**: Enables the MFCC component and automatically selects required math libraries (`CONFIG_MATH_FFT`, `CONFIG_MATH_AUDITORY`, `CONFIG_MATH_DCT`, `CONFIG_MATH_PCAN`, `CONFIG_MATH_WINDOW`).
- **`CONFIG_COMP_MODULE_ADAPTER`**: Module adapter infrastructure for SOF processing components.
