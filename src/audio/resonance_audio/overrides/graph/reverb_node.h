/*
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_RESONANCE_AUDIO_ROOM_REVERB
#include_next "graph/reverb_node.h"
#else
#ifndef RESONANCE_AUDIO_GRAPH_REVERB_NODE_H_
#define RESONANCE_AUDIO_GRAPH_REVERB_NODE_H_

#include "dsp/fft_manager.h"
#include "graph/system_settings.h"
#include "node/processing_node.h"

namespace vraudio {

/* Lightweight stub when room reverb is disabled to save ~1.28 MB DRAM + ~78 KB rodata. */
class ReverbNode : public ProcessingNode {
 public:
  ReverbNode(const SystemSettings&, FftManager*) {}
  void Update() {}

 protected:
  const AudioBuffer* AudioProcess(const NodeInput&) override { return nullptr; }
};

}  // namespace vraudio

#endif  // RESONANCE_AUDIO_GRAPH_REVERB_NODE_H_
#endif  // CONFIG_RESONANCE_AUDIO_ROOM_REVERB
