# IIR Equalizer Architecture

This directory contains the Infinite Impulse Response (IIR) EQ component.

## Overview

IIR equalizers provide frequency shaping (like parametric EQs, shelves, high/low passes) typically using arrays of biquad filters.

## Architecture Diagram

```mermaid
graph LR
  In[Input Frame] --> IIR[Biquad Cascade]
  Coeffs[(Biquad Coefficients)] --> IIR
  IIR --> Out[Output Frame]
```

## Configuration and Scripts

- **Kconfig**: Activates the IIR component (`COMP_IIR`), selecting `MATH_IIR_DF1` and depending on the module adapter.
- **CMakeLists.txt**: Compiles generic logic (`eq_iir_generic.c`) and IPC-specific files depending on the Zephyr IPC configuration.
- **eq_iir.toml**: Topology parameters tailored by platform. Defines custom `mod_cfg` arrays with varying constraints based on `CONFIG_METEORLAKE` versus `CONFIG_LUNARLAKE` and ACE SOCs.
- **Topology (.conf)**: Dictated by `tools/topology/topology2/include/components/eqiir.conf`, representing an `effect` widget object with UUID `e6:c0:50:51:f9:27:c8:4e:83:51:c7:05:b6:42:d1:2f`.
- **MATLAB Tuning (`tune/`)**: `sof_example_iir_eq.m` and associated scripts can design parametric biquad presets (e.g., loudness, bass boost, bandpass, flat). These scripts compute the IIR coefficients, calculate precise scaling values, quantize mathematically, and bundle the permutations into binaries and configuration fragments suitable for SOF IPC messages. `sof_ucm2_eq_generate.m` designs a speaker or headphone EQ from a frequency response measurement made with `sof_mls_freq_resp.m`: an IIR with a high-pass filter and biquads fitted with the Levy equation error method and Steiglitz-McBride iterations (`sof_eq_levy_sm_fit.m`) plus a short FIR for the mid band residual. The EQ level and the biquads scaling can be set with the IEC 60268-1 simulated programme signal (`sof_iec60268_program_noise.m`) so that a full scale signal does not clip, and `sof_eq_clip_test.m` reports the peak levels of a test signal at each saturation point of the IIR and FIR.
