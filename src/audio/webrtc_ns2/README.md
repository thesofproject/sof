# WebRTC Noise Suppression 2 Module (`webrtc_ns2` / RNNoise)

Wraps Xiph's [RNNoise](https://github.com/xiph/rnnoise) — a recurrent neural network (RNN/GRU) based noise suppression algorithm — behind the SOF `module_interface`.

---

## Features

- **Deep Learning Suppression**: Uses a hybrid DSP + deep recurrent neural network structure (GRU) for suppressing non-stationary noise (such as keyboard clicks, speech babble, or music).
- **VAD Output**: Calculates speech probability per frame and turns it into a binary voice activity decision. Delivering it to other components is not implemented yet: the module only logs changes at debug level.
- **Locked Rate (48 kHz)**: Runs exclusively at **48000 Hz** (requires an ASRC upstream if the DAI runs at another rate).
- **10 ms Process Window**: Accumulates pipeline periods to process complete 480-sample mono frames.
- **Float Scaled**: normalizes standard SOF float pipelines to the internal full-scale float representation ($\pm 32768.0$) used during training.
- **Low Memory / Fast Math**: Employs a 201-entry lookup table for sigmoid and tanh functions; eliminates hot-path `expf` calls.

---

## Architecture & Data Flow

The following Mermaid diagram outlines the data normalization, period accumulator, and deep-learning inference flow inside the module:

```mermaid
graph TD
    %% Input Path
    InBuf[Input Audio Buffer] -->|S16 or S32 PCM| Core[webrtc_ns2.c Core]
    
    %% Accumulation & Scaling
    Core -->|Accumulate 480 Samples| Acc{Frame Ready?}
    Acc -->|No| Core
    Acc -->|Yes: Normalize| FloatScale[Scale to ±32768.0]
    
    %% RNNoise Processing
    FloatScale -->|Full-Scale Float Frame| Backend[webrtc_ns2-rnn.c Backend]
    Backend -->|rnnoise_process_frame| RNNEngine[RNNoise GRU inference]
    
    %% Outputs
    RNNEngine -->|Denoised Frame| Backend
    RNNEngine -->|Speech Probability 0.0 - 1.0| VAD{Prob >= Threshold?}
    
    %% Scale down and copy out
    Backend -->|Scale back to ±1.0| Core
    Core -->|Interleaved output| OutBuf[Output Audio Buffer]
    
    VAD -->|Yes: 1 / No: 0| Log[Debug log of state changes]
```

### Components
- `webrtc_ns2.c`: Handles format conversions, period packing, and the VAD decision.
- `webrtc_ns2-rnn.c`: Real RNNoise library integration backend.
- `webrtc_ns2-stub.c`: Pass-through stub that always outputs `1.0` VAD probability.
- `webrtc_ns2.cmake`: Controls downloading the `rnnoise` Git repository and building its files.

---

## Build Instructions

### 1. Stub Mode (CI / Staging)
```ini
CONFIG_COMP_WEBRTC_NS2=y      # or =m for LLEXT
CONFIG_COMP_WEBRTC_NS2_STUB=y
```

### 2. Real RNNoise Integration
Cross-compiles the neural networks:
```ini
CONFIG_COMP_WEBRTC_NS2=m
CONFIG_COMP_WEBRTC_NS2_STUB=n
```
Requires `west update` to retrieve `modules/audio/rnnoise` (SHA `70f1d256`).

*Important: The target DSP board must support floating-point compilation. Although a hardware FPU is not strictly mandatory, software-float emulation will impose a severe CPU bottleneck.*

---

## Kconfig Parameters

| Option | Default | Range / Value | Description |
|---|---|---|---|
| `CONFIG_COMP_WEBRTC_NS2` | n | y / m / n | Enable RNNoise module |
| `CONFIG_COMP_WEBRTC_NS2_STUB` | y | y / n | Use pass-through stub |
| `CONFIG_WEBRTC_NS2_CHANNELS_MAX` | 2 | 1 - 8 | Maximum channels supported |
| `CONFIG_WEBRTC_NS2_VAD_NOTIFY` | y | y / n | Make a VAD decision (logged only for now) |
| `CONFIG_WEBRTC_NS2_VAD_THRESHOLD_PCT` | 50 | 0 - 100 | VAD speech threshold percentage |

---

## Usage & Topology

### Pipeline Integration
The module is integrated as a normal 1-in / 1-out effect widget. **The sample rate must be exactly 48000 Hz**.

#### Example Topology Route
```
DAI Copier (SSP RX @ 48kHz) ---> [ webrtc-ns2 ] ---> Host Copier (PCM @ 48kHz)
```

If the capture microphone or stream runs at 16 kHz, you must insert an ASRC widget upstream of `webrtc-ns2` to upsample the stream to 48 kHz before processing.

---

## Performance & MCPS Profile (Aphid / Panther Lake ACE 3.0)

Tested on Panther Lake (`ptl`) Aphid hardware at **400 MHz** nominal core clock:

| Codec / Module | Implementation | Stream Profile | Current MCPS (Aphid) | Phase 11 Projected (VFPU) |
|---|---|---|:---:|:---:|
| **RNNoise NS2** (`webrtc_ns2`) | Bark scale filter + 3 GRU layers (~10k wts) | 48 kHz Mono (10 ms) | **~22.0 – 28.5 MCPS** *(per ch)* | **~3.5 – 5.5 MCPS** *(HiFi5 VFPU)* |

### Characteristics & Hot Path

- **DSP Utilization**: ~6.2% of a single 400 MHz core per mono channel.
- **Processing Window**: 10 ms frame (480 samples at locked 48 kHz rate).
- **Hot Path**:
  1. 22-band Bark scale psychoacoustic filterbank and pitch correlation analysis.
  2. 3-layer Gated Recurrent Unit (GRU) forward neural network inference (~10,000 matrix-vector weights across model layers).
  3. Fast activation lookup tables (201-entry LUT for sigmoid and tanh, avoiding hot-path `expf`).
- **Phase 11 Vectorization**: In Phase 11, utilizing the HiFi5 vector floating-point unit (VFPU) with 4-way SIMD multiply-accumulate (`MADD.S`) and quad-float load/store instructions will reduce neural inference latency by **~5x** down to **~3.5 – 5.5 MCPS**.

