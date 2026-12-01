/*
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_RESONANCE_AUDIO_ROOM_REVERB
#include_next "graph/reflections_node.h"
#else
#ifndef RESONANCE_AUDIO_GRAPH_REFLECTIONS_NODE_H_
#define RESONANCE_AUDIO_GRAPH_REFLECTIONS_NODE_H_

#include "graph/system_settings.h"
#include "node/processing_node.h"

namespace vraudio {

/* Lightweight stub when room reverb/reflections are disabled to save ~430 KB DRAM. */
class ReflectionsNode : public ProcessingNode {
 public:
  explicit ReflectionsNode(const SystemSettings&) {}
  void Update() {}

 protected:
  const AudioBuffer* AudioProcess(const NodeInput&) override { return nullptr; }
};

}  // namespace vraudio

#endif  // RESONANCE_AUDIO_GRAPH_REFLECTIONS_NODE_H_
#endif  // CONFIG_RESONANCE_AUDIO_ROOM_REVERB
