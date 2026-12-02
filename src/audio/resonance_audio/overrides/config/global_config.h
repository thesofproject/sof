/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Embedded GlobalConfig override for Resonance Audio on SOF DSP.
 * Caps Ambisonic order at 1st-order HOA (4 internal channels) to minimize
 * SRAM/heap footprint and .rodata HRIR assets.
 */
#ifndef RESONANCE_AUDIO_CONFIG_GLOBAL_CONFIG_H_
#define RESONANCE_AUDIO_CONFIG_GLOBAL_CONFIG_H_

#include "graph/graph_manager_config.h"

namespace vraudio {

inline GraphManagerConfig GlobalConfig() {
  GraphManagerConfig config;
  config.configuration_name = "SOF FOA Config";
  config.max_ambisonic_order = 1;
  config.sh_hrir_filenames = {{1, "WAV/Subject_002/SH/sh_hrir_order_1.wav"}};
  return config;
}

}  // namespace vraudio

#endif  // RESONANCE_AUDIO_CONFIG_GLOBAL_CONFIG_H_
