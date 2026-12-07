# Up/Down Mixer Architecture

This directory contains the up/down channel mixer.

## Overview

The module converts the channel configuration of interleaved PCM: mono,
dual mono, stereo, 2.1, 3.0, 3.1, quatro, 4.0, 5.0, 5.1 or 7.1 input to mono,
stereo, 5.1 or 7.1 output. The input is 16-bit, 24-bit (LSB-aligned in a
32-bit container) or 32-bit integer PCM; other sample types are rejected at
init. The input is widened to Q1.31, and the output is 32-bit Q1.31 (32 valid
bits) for every input.

At init the module builds a mix matrix from the input format, the output
channel configuration, the coefficient selection and the input and output
channel maps (`up_down_mixer_build_matrix()`). Each output channel is a sum
of input channels times Q1.31 coefficients, accumulated with 64-bit
saturation and rounded to 32 bits half away from zero with saturation. A
channel whose only term is 1.0 is copied exactly, and a channel without
terms is silent. Init fails if a channel map does not contain the channels
of its configuration within the frame.

- Downmix to stereo uses ITU-R BS.775 weights (1.0 front, 0.707 centre and
  surround) normalised so that no output can exceed full scale; the 7.1 side
  pair adds 0.1 before the same normalisation. Downmix to mono is half the sum
  of the stereo outputs. LFE is not mixed down.
- Upmix copies the channels that both configurations have and leaves the
  others silent, except that mono and stereo also feed the surround pair, the
  4.0 centre surround feeds the surround pair at -3 dB, and 7.1 to 5.1 mixes
  the surround and side pairs at -6 dB each.
- Custom coefficients (8 Q1.31 values indexed by channel) replace the
  default stereo and mono downmix weights; they are rejected for 5.1 and 7.1
  outputs. A 5.0 or 5.1 input whose map names the side pair uses the side
  coefficients for it.

The mix kernels are `up_down_mixer_generic.c` (reference C),
`up_down_mixer_hifi3.c` (HiFi3 and HiFi4), `up_down_mixer_hifi5.c`
(HiFi5, two frames per iteration), `up_down_mixer_arm.c` (ARMv7E-M /
ARMv8-M DSP and AArch64 NEON) and `up_down_mixer_riscv.c` (RV32IM /
RV64IM and ESP32-P4 PIE 128-bit SIMD), selected with the
`UP_DOWN_MIXER_*` options in `Kconfig.simd`. All kernels give
bit-exact results.

## Configuration and Scripts

- **Kconfig**: Enabled via `COMP_UP_DOWN_MIXER`, for `IPC_MAJOR_4`.
- **CMakeLists.txt**: Builds `up_down_mixer.c` and the mix kernels.
- **up_down_mixer.toml**: Module manifest entry (`UPDWMIX`, UUID binding
  `UUIDREG_STR_UP_DOWN_MIXER`) with per-platform configurations.
- **test/ztest/unit/audio/up_down_mixer**: Unit tests of the matrices, the
  kernel and the module.
