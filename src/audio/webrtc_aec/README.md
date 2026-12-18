# WebRTC Acoustic Echo Cancellation Module (`webrtc_aec`)

Wraps WebRTC's Acoustic Echo Cancellation algorithms behind the SOF `module_interface`. Supports classic fixed-point AECm, classic floating-point MDF AEC, and modern state-of-the-art WebRTC AEC3 (C++17) with stereo 2x2 MIMO processing.

---

## Features

- **Tri-Backend Architecture**:
  - **Modern AEC3 (C++17)**: State-of-the-art WebRTC AEC3 engine featuring matched filter delay estimation, multi-partition frequency-domain adaptive filtering, non-linear echo suppression, comfort noise generation, and ERLE tracking. Optimized for Intel ACE 3.0 (Panther Lake).
  - **Classic Float AEC (MDF)**: Single-precision floating-point Multidelay Block Frequency Domain adaptive filter (`echo_cancellation.c`) for FPU-enabled DSPs.
  - **Classic Fixed-Point AECm**: Q15 integer echo canceller (`echo_control_mobile.c`) for low-power DSPs without hardware FPU.
  - **Pass-Through Stub**: Zero-dependency pass-through for CI and staging pipeline validation.
- **Multi-Channel & Asymmetric Echo Cancellation ($R\text{R} \times C\text{C}$, up to $4 \times 4$)**:
  - Decoupled reference (`ref_channels`) and microphone (`mic_channels`) counts (`WEBRTC_AEC_CHANNELS_MAX = 4`), eliminating ch0 output cloning.
  - Supports $1\text{R} \times N\text{C}$, $2\text{R} \times 2\text{C}$, asymmetric $2\text{R} \times 1\text{C}$ / $2\text{R} \times 4\text{C}$, and optional multi-channel reference downmixing (`CONFIG_WEBRTC_AEC_STEREO_DOWNMIX_REF`).
  - **Microphone Downmix for Mono Output**: The output channel count follows the sink format. With a mono output and a multi-channel microphone the microphone channels are averaged before the AEC, e.g. 2R x 2-mic input to a mono WoV KPB. Both input pins can then use the same format, and AEC3 runs as 2R x 1C.
  - **Multi-Rate Pipeline Support**: Native 8 kHz / 16 kHz plus WebRTC SPL resampling for 32 kHz (`WebRtcSpl_DownsampleBy2` / `UpsampleBy2`) and 48 kHz (`WebRtcSpl_Resample48khzTo16khz` / `16khzTo48khz`).
  - **AEC3 Stereo Power Tracking & Suppression**: Full $R \times C$ `EchoCanceller3::CreateDefaultMultichannelConfig()` support with configurable filter length, coarse filter fallback, stereo content detector, and external/internal delay estimation.
- **DSP Mathematical Accelerations**:
  - **Fast Ooura RDFT**: 128-point split-radix real discrete Fourier transform replacing generic recursive FFTs.
  - **Branchless Soft-Float**: Fast mantissa seed lookup + Newton-Raphson iterations (`FastFloatSqrt`, `FastFloatDiv`).
- **Memory Sized at Prepare**: `init()` allocates only a small module struct. `prepare()` allocates the FIFOs and resampler states for the negotiated channel counts and rate as one block, then creates the backend instance. `reset()` frees all of it, so a stopped stream holds no AEC memory and e.g. a mono Float AEC instance never pays for AEC3 sized buffers.
- **Per-Instance Memory Context**: The WebRTC C libraries call `malloc()` and `free()` without a context. The module enters the memory context of the instance (`webrtc_aec_mem_enter()`) around backend calls, so these allocations go to the module allocator of that instance and are counted per instance. Each AEC3 instance has its own arena (`CONFIG_WEBRTC_AEC_AEC3_ARENA_SIZE`), up to `WEBRTC_AEC_ARENAS_MAX` instances at the same time.
- **Cycle Telemetry**: Built-in microsecond cycle telemetry (`CONFIG_WEBRTC_AEC_PERF_TELEMETRY`) outputting real-time phase breakdowns (`[AEC3_P1]`, `[AEC3_P2]`), and a 1 s AEC3 trace of the delay estimate, ERL, ERLE and maximum frame load.

---

## Architecture & Data Flow

### Modern AEC3 Stereo 2x2 MIMO Pipeline

```mermaid
graph TD
    %% Input Streams
    RefStereo["Speaker Playback Reference (Pin 1)<br/>Stereo S16/S32 PCM"] --> Core[webrtc_aec.c Core]
    MicStereo["Microphone Capture (Pin 0)<br/>Stereo S16/S32 PCM"] --> Core

    %% Framing & Normalization
    Core -->|Accumulate 4ms Blocks| FrameBuf[10ms / 4ms FIFO Buffer]
    FrameBuf -->|Normalize ±1.0f| AEC3Wrapper[webrtc_aec3_wrapper.cpp]

    %% Render Path
    AEC3Wrapper -->|AnalyzeRender| RenderEngine[AEC3 Render Processor]
    RenderEngine -->|Downmix 2ch -> 1ch| RenderMono[Virtual Mono Reference]
    RenderMono -->|128-pt RDFT| RenderFreq[Render Frequency Spectra X]

    %% Capture Path
    AEC3Wrapper -->|ProcessCapture| CaptureEngine[AEC3 Capture Processor]
    CaptureEngine -->|Linear Subtraction| AdaptiveFilter[MDF Linear Adaptive Filter]
    RenderFreq --> AdaptiveFilter
    AdaptiveFilter -->|Error Signals e1, e2| Suppressor[Nonlinear Echo Suppressor]

    %% Residual Echo Suppression & Output
    Suppressor -->|Stereo Power Tracking| SpectralMask[Joint Suppression Mask]
    SpectralMask -->|Synthesize Time Domain| CleanOut[Clean Stereo Output]
    CleanOut -->|Denormalize PCM| Core
    Core --> CleanStereo["Echo Cancelled Output (Pin 0)<br/>Stereo S16/S32 PCM"]

    %% Diagnostics
    AEC3Wrapper -.->|Cycle Count| Telemetry["Telemetry ([AEC3_P1] / [AEC3_P2])"]
```

### Components

- `webrtc_aec.c`: Core SOF module interface wrapper handling dual input pin binding, period accumulation, rate validation, and format translation.
- `webrtc_aec-aec3.c`: C translation unit interfacing SOF with the modern C++17 AEC3 engine.
- `webrtc_aec3_wrapper.cpp`: C++17 wrapper managing `webrtc::EchoCanceller3` and `webrtc::AudioBuffer` lifecycles.
- `webrtc_aec-math.c`: Fast 128-point Ooura RDFT and branchless soft-float kernel implementations.
- `webrtc_aec-aec.c`: Classic floating-point MDF AEC backend.
- `webrtc_aec-aecm.c`: Classic fixed-point Q15 AECm backend.
- `webrtc_aec-stub.c`: Pass-through stub backend.

---

## Build Configuration

Several backends can be built into the module, each `CONFIG_WEBRTC_AEC_BACKEND_*`
option adds one. The backend of an instance is selected in prepare by
`CONFIG_WEBRTC_AEC_BACKEND_SELECT`. With the default automatic selection a
multi-channel echo reference uses AEC3 and a mono reference uses the Float AEC,
so e.g. a stereo reference WoV capture and a mono reference VoIP capture can run
side by side. The bytes control of an instance can also select the backend, see
[Bytes Control](#bytes-control).

With `CONFIG_SOF_USERSPACE_APPLICATION`, e.g. in the default PTL build, the
module runs in a userspace DP thread whose memory domain has only the module
heap and, for an LLEXT, the LLEXT sections. The firmware data of a built-in
module is not accessible, so the module can only be built as LLEXT
(`CONFIG_COMP_WEBRTC_AEC=m`), with the Float AEC or AECm backend, see
`app/webrtc_aec_float_llext_overlay.conf`. AEC3 is not yet available as LLEXT,
`app/webrtc_aec3_static_overlay.conf` builds it in and disables userspace.

### 1. Modern WebRTC AEC3 (Panther Lake / ACE 3.0)

```ini
CONFIG_COMP_WEBRTC_AEC=y
CONFIG_COMP_WEBRTC_AEC_STUB=n
CONFIG_WEBRTC_AEC_BACKEND_AEC3=y
CONFIG_WEBRTC_AEC_PERF_TELEMETRY=y
```

The Float AEC is enabled by default too, and is used for the instances with a
mono echo reference.

### 2. Classic Float AEC (MDF)

```ini
CONFIG_COMP_WEBRTC_AEC=y
CONFIG_COMP_WEBRTC_AEC_STUB=n
CONFIG_WEBRTC_AEC_BACKEND_FLOAT=y
```

The float backend outputs the linear filter error without residual echo
suppression, which keeps the near-end talker intact for wake on voice
and barge-in. The far-end buffers and delay search are sized for a
reference to echo delay of at most 15 ms.

### 3. Classic Fixed-Point AECm (Mobile / Low-Power Integer)

```ini
CONFIG_COMP_WEBRTC_AEC=y
CONFIG_COMP_WEBRTC_AEC_STUB=n
CONFIG_WEBRTC_AEC_BACKEND_AECM=y
CONFIG_WEBRTC_AEC_FILTER_LEN_MS=64
CONFIG_WEBRTC_AEC_SUPPRESSION_LEVEL=1
```

---

## Kconfig Parameters

| Option | Default | Type / Range | Description |
|---|---|---|---|
| `CONFIG_COMP_WEBRTC_AEC` | n | tristate (`y`/`m`/`n`) | Enable WebRTC AEC module |
| `CONFIG_COMP_WEBRTC_AEC_STUB` | n | bool | Build only the pass-through stub |
| `CONFIG_WEBRTC_AEC_BACKEND_AEC3` | n | bool (`y` module only) | Build the modern WebRTC AEC3 (C++17) backend |
| `CONFIG_WEBRTC_AEC_BACKEND_FLOAT` | y (built-in module) | bool | Build the classic floating-point MDF AEC backend |
| `CONFIG_WEBRTC_AEC_BACKEND_AECM` | y (`m` module without Float) | bool | Build the classic fixed-point integer AECm backend |
| `CONFIG_WEBRTC_AEC_BACKEND_SELECT` | `WEBRTC_AEC_SELECT_AUTO` | choice | Select the backend by the echo reference channel count, or always one backend |
| `CONFIG_WEBRTC_AEC_PERF_TELEMETRY` | y | bool | Enable real-time cycle profiling via printk |
| `CONFIG_WEBRTC_AEC_FILTER_LEN_MS` | 64 | int (`32`, `64`, `128`) | AECm adaptive filter length in ms |
| `CONFIG_WEBRTC_AEC_SUPPRESSION_LEVEL` | 1 | int (`0` - `2`) | AECm comfort-noise suppression level |
| `CONFIG_WEBRTC_AEC_SAMPLE_RATE_HZ` | 16000 | int (`8000`, `16000`) | Native AEC processing rate (32/48 kHz resampled) |
| `CONFIG_WEBRTC_AEC_DELAY_MS` | 0 | int (`0` - `15`, Float) | Float AEC reference to echo delay in ms, must not exceed the real delay |
| `CONFIG_WEBRTC_AEC_AEC3_DELAY_MS` | 20 | int (`0` - `500`, AEC3) | AEC3 nominal echo path delay in ms, used with `WEBRTC_AEC_AEC3_EXTERNAL_DELAY_EST` |
| `CONFIG_WEBRTC_AEC_AECM_DELAY_MS` | 20 | int (`0` - `500`, AECm) | AECm nominal echo path / soundcard buffer delay in ms |
| `CONFIG_WEBRTC_AEC_MIC_DELAY_MS` | 8 | int (`0` - `20`, Float and AEC3) | Microphone delay to keep the echo after the reference, AEC3 fixed capture delay |
| `CONFIG_WEBRTC_AEC_ERLE_TRACE` | n | bool (Float and AEC3) | 1 s ERLE, mic and reference level trace over far-end active frames; AEC3 with linear output reports the linear filter ERLE |
| `CONFIG_WEBRTC_AEC_REF_GAIN` | 16 | int (`1` - `256`) | Float AEC linear gain on the reference, speeds up convergence |
| `CONFIG_WEBRTC_AEC_DELAY_DEBUG` | n | bool | Float AEC delay estimate and level trace every 5 s |
| `CONFIG_WEBRTC_AEC_STEREO_DOWNMIX_REF` | n | bool | Downmix multi-channel reference to mono before AEC |
| `CONFIG_WEBRTC_AEC_STEREO_CONTENT_DETECT` | y | bool (AEC3) | Dynamic stereo vs. dual-mono content detector |
| `CONFIG_WEBRTC_AEC_AEC3_EXTERNAL_DELAY_EST` | n | bool (AEC3) | Lock AEC3 to `WEBRTC_AEC_AEC3_DELAY_MS` instead of matched filter |
| `CONFIG_WEBRTC_AEC_AEC3_FILTER_BLOCKS` | 12 | int (`1` - `30`, AEC3) | AEC3 refined/coarse adaptive filter length in 4 ms blocks |
| `CONFIG_WEBRTC_AEC_AEC3_HW_FPU` | n | bool (AEC3) | Build the webrtc_aec sources, also the Float AEC if built in, with hardware FPU instructions instead of soft-float |
| `CONFIG_WEBRTC_AEC_AEC3_ARENA_SIZE` | 0 | int (bytes, AEC3) | Create AEC3 into one block allocated in prepare, to fail with -ENOMEM instead of a DSP panic, 0 to allocate from the heap |
| `CONFIG_WEBRTC_AEC_AEC3_COARSE_FILTER` | y | bool (AEC3) | Enable AEC3 coarse filter output fallback |
| `CONFIG_WEBRTC_AEC_AEC3_COARSE_FILTER_BLOCKS` | 0 | int (`0` - `30`, AEC3) | AEC3 coarse filter length in 4 ms blocks, 0 for the refined filter length |
| `CONFIG_WEBRTC_AEC_AEC3_LINEAR_OUTPUT` | n | bool (AEC3) | Output the linear filter result and skip the residual echo suppressor, 16 kHz only |
| `CONFIG_WEBRTC_AEC_AEC3_ADAPT_RATE_PCT` | 100 | int (`10` - `100`, AEC3) | Converged state coarse filter step and refined filter leakage in percent |
| `CONFIG_WEBRTC_AEC_DELAY_AGNOSTIC` | n | bool (Float) | Enable signal-based delay estimation and extended filter |
| `CONFIG_WEBRTC_AEC_FLOAT_LINEAR_OUTPUT` | y | bool (Float) | Output the linear filter error without residual echo suppression (NLP) |

The tuning options are the defaults of an instance, the bytes control below
overrides them.

## Bytes Control

Each instance has a bytes control, IPC4 param_id 1, with `struct webrtc_aec_config`
from `webrtc_aec.h`. It selects the backend (0 auto, 1 Float AEC, 2 AEC3, 3 AECm)
and sets the tuning of each backend, e.g. whether the Float AEC and AEC3 suppress
the residual echo, the echo path and microphone delays, the AEC3 filter lengths
and arena size. Without a blob the Kconfig defaults are used. A blob shorter
than the struct sets only its first fields. The blob is checked when it is
received, and it takes effect in the next prepare, i.e. at the next stream
start.

The blobs are generated with `tune/sof_webrtc_aec_blobs.m`:

| Blob | Use |
|---|---|
| `default` | The Kconfig defaults |
| `wov` | Wake on voice, the Float AEC outputs the linear filter error for a mono reference, AEC3 for a stereo reference with the linear output, a fixed 8 ms delay, 8 + 4 filter blocks and a 640 kB arena |
| `voip` | The defaults with residual echo suppression in the Float AEC and AEC3 |

The topology blobs are in `tools/topology/topology2/include/components/webrtc-aec/`,
selected for the SoundWire topologies with `SDW_DMIC_WOV_AEC_PARAMS` (default
`wov`) and `SDW_SPK_AEC_PARAMS` (default `default`). The same blobs for `sof-ctl`
are in `tools/ctl/ipc4/webrtc_aec/`, e.g.

```sh
sof-ctl -i 4 -c name='AEC config' -s tools/ctl/ipc4/webrtc_aec/voip.txt
```

The ERLE of configuration variants can be measured on a device with the
Python tools in `tune/`, with real echo from the speakers or with simulated
echo from a measured echo path model on a nocodec device, see
[tune/README.md](tune/README.md).

---

## Usage & Topology

### Topology Connections

The AEC module requires two input pins:
1. **Pin 0 (Capture)**: Fed by the Microphone capture DAI copier.
2. **Pin 1 (Reference)**: Fed by the Speaker playback reference copier (cross-pipeline).

```
[ Mic DAI Copier (Capture) ] ----------> Pin 0 |
                                               | [ webrtc_aec ] ---> [ Host Copier ]
[ Speaker DAI Copier (Playback Ref) ] -> Pin 1 |
```

#### Topology 2 Code Snippet

```alsa
Object.Widget.webrtc-aec.1 {
    # Pin 0: Microphone Capture
    Object.Base.input_pin_binding.1 {
        input_pin_binding_name "dai-copier.SSP.NoCodec-0.capture"
    }
    # Pin 1: Speaker Playback Reference
    Object.Base.input_pin_binding.2 {
        input_pin_binding_name "dai-copier.SSP.NoCodec-2.capture"
    }
}
```

---

## Performance & MCPS Profile (Aphid / Panther Lake ACE 3.0)

Evaluated directly on Intel Panther Lake (`ptl` / `intel_ace30_ptl`) Aphid hardware at **400 MHz** core clock:

| Backend Mode | Channel Topology | Block Size | Core MCPS (Aphid) | End-to-End Pipeline MCPS | Duty Cycle (@ 400 MHz) |
|---|---|---|:---:|:---:|:---:|
| **Modern AEC3** | Stereo Ref $\times$ Stereo Mic ($2\text{R} \times 2\text{C}$) | 4 ms (64 smp @ 16 kHz) | **221.4 MCPS** | **280.2 MCPS** | **55.3%** |
| **Modern AEC3** | Mono Ref $\times$ Mono Mic ($1\text{R} \times 1\text{C}$) | 4 ms (64 smp @ 16 kHz) | **148.0 MCPS** | **182.5 MCPS** | **37.0%** |
| **Classic Float AEC** | Mono Ref $\times$ Mono Mic ($1\text{R} \times 1\text{C}$) | 10 ms (160 smp @ 16 kHz) | **42.0 MCPS** | **55.0 MCPS** | **10.5%** |
| **Classic AECm** | Mono Ref $\times$ Mono Mic ($1\text{R} \times 1\text{C}$) | 10 ms (160 smp @ 16 kHz) | **12.0 – 16.5 MCPS** | **18.0 MCPS** | **3.5%** |

### Aphid Hardware Telemetry Breakdowns

- **AEC3 Stereo $2\text{R} \times 2\text{C}$ Execution**:
  - Render analysis (`[AEC3_P1]`): ~18.2 k-ticks / 4ms block (~45.5 MCPS).
  - Capture analysis & echo cancellation (`[AEC3_P2]`): ~70.4 k-ticks / 4ms block (~175.9 MCPS).
  - Total block cycle budget: **~88.6 k-ticks per 4ms block** ($2.21\text{ ms}$ processing time per $4.0\text{ ms}$ frame).
- **Buffer Integrity**: Tested with `arecord -D hw:0,1 -r 16000 -c 2 -f S16_LE` under active playback. Recorded wall-clock time was $1.717\text{ s}$ with **zero underruns (0 xruns)**.
