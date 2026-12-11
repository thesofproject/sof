/* SPDX-License-Identifier: BSD-3-Clause
 *
 * C++17 bridge wrapping Resonance Audio SystemSettings + GraphManager directly
 * (avoiding LocklessTaskQueue's 25,600-slot allocation and 64-bit atomics).
 * Caps spatialization at 1st-order HOA (4 internal channels).
 */
#include "resonance_wrapper.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

#include "base/audio_buffer.h"
#include "base/constants_and_types.h"
#include "base/misc_math.h"
#include "base/spherical_angle.h"
#include "dsp/distance_attenuation.h"
#include "graph/graph_manager.h"
#include "graph/system_settings.h"
#include "platforms/common/room_effects_utils.h"
#include "platforms/common/room_properties.h"
#include "utils/planar_interleaved_conversion.h"

namespace {

constexpr size_t kMaxVirtualSpeakers = 8;

/* Standard ITU-R BS.775-3 azimuth angles (degrees) matching BinauralSurroundRendererImpl. */
constexpr float kMonoAngles[] = {0.0f};
constexpr float kStereoAngles[] = {30.0f, -30.0f};
constexpr float kSurround51Angles[] = {30.0f, -30.0f, 0.0f, 0.0f, 110.0f, -110.0f};
constexpr float kSurround71Angles[] = {30.0f, -30.0f, 0.0f, 0.0f, 90.0f, -90.0f, 150.0f, -150.0f};

/* Default shoebox room matching Resonance Audio AESTD1001.1.01-10 surround reverb. */
void ConfigureDefaultRoom(vraudio::SystemSettings* settings,
                          vraudio::GraphManager* graph) {
  vraudio::RoomProperties room_props;
  room_props.position[0] = 0.0f;
  room_props.position[1] = 0.0f;
  room_props.position[2] = 0.0f;
  room_props.rotation[0] = 0.0f;
  room_props.rotation[1] = 0.0f;
  room_props.rotation[2] = 0.0f;
  room_props.rotation[3] = 1.0f;
  room_props.dimensions[0] = 5.0f;
  room_props.dimensions[1] = 3.0f;
  room_props.dimensions[2] = 5.0f;
  room_props.material_names[0] = vraudio::MaterialName::kAcousticCeilingTiles;
  room_props.material_names[1] = vraudio::MaterialName::kAcousticCeilingTiles;
  room_props.material_names[2] = vraudio::MaterialName::kPlasterRough;
  room_props.material_names[3] = vraudio::MaterialName::kParquetOnConcrete;
  room_props.material_names[4] = vraudio::MaterialName::kAcousticCeilingTiles;
  room_props.material_names[5] = vraudio::MaterialName::kAcousticCeilingTiles;
  room_props.reflection_scalar = 1.0f;
  room_props.reverb_gain = 1.0f;
  room_props.reverb_time = 1.0f;
  room_props.reverb_brightness = 0.0f;

  settings->SetReflectionProperties(vraudio::ComputeReflectionProperties(room_props));
  settings->SetReverbProperties(vraudio::ComputeReverbProperties(room_props));
  graph->UpdateRoomReflections();
  graph->UpdateRoomReverb();
}

}  // namespace

struct resonance_inst {
  resonance_cfg cfg;
  std::unique_ptr<vraudio::SystemSettings> settings;
  std::unique_ptr<vraudio::GraphManager> graph;
  std::vector<vraudio::SourceId> source_ids;
  size_t expected_in_channels = 0;
  float gain_compensation = 1.0f;
};

static vraudio::SourceId CreateVirtualSpeaker(resonance_inst* inst,
                                              vraudio::SourceId id,
                                              float azimuth_deg) {
  auto pos = vraudio::SphericalAngle::FromDegrees(azimuth_deg, 0.0f)
                 .GetWorldPositionOnUnitSphere();
  inst->settings->GetSourceParametersManager()->Register(id);
  auto* params = inst->settings->GetSourceParametersManager()->GetMutableParameters(id);
  if (params) {
    params->object_transform.position = pos;
    params->distance_rolloff_model = vraudio::DistanceRolloffModel::kNone;
    params->distance_attenuation = 1.0f;
    params->gain = 1.0f;
  }
  /* Ambisonic order = 1 (4 internal FOA channels), HRTF enabled, direct rendering enabled. */
  inst->graph->CreateSoundObjectSource(id, 1, true, true);
  return id;
}

extern "C" {

resonance_inst_t* resonance_create(const struct resonance_cfg* cfg) {
  if (!cfg || cfg->sample_rate_hz <= 0 || cfg->frames_per_buffer < 32) {
    return nullptr;
  }

  auto inst = std::make_unique<resonance_inst>();
  inst->cfg = *cfg;
  inst->settings = std::make_unique<vraudio::SystemSettings>(
      vraudio::kNumStereoChannels, cfg->frames_per_buffer, cfg->sample_rate_hz);
  inst->settings->SetStereoSpeakerMode(cfg->stereo_speaker_mode);
  inst->graph = std::make_unique<vraudio::GraphManager>(*inst->settings);

  ConfigureDefaultRoom(inst->settings.get(), inst->graph.get());
  inst->graph->EnableRoomEffects(cfg->room_reverb_enable);

  const float* angles = nullptr;
  size_t num_speakers = 0;

  switch (cfg->mode) {
    case RESONANCE_MODE_MONO:
      angles = kMonoAngles;
      num_speakers = 1;
      inst->expected_in_channels = 1;
      inst->gain_compensation = 0.5f;
      break;
    case RESONANCE_MODE_STEREO:
      angles = kStereoAngles;
      num_speakers = 2;
      inst->expected_in_channels = 2;
      inst->gain_compensation = 0.5f;
      break;
    case RESONANCE_MODE_SURROUND_51:
      angles = kSurround51Angles;
      num_speakers = 6;
      inst->expected_in_channels = 6;
      inst->gain_compensation = 0.5f;
      break;
    case RESONANCE_MODE_SURROUND_71:
      angles = kSurround71Angles;
      num_speakers = 8;
      inst->expected_in_channels = 8;
      inst->gain_compensation = 0.5f;
      break;
    case RESONANCE_MODE_FOA_AMBIX:
      inst->expected_in_channels = vraudio::kNumFirstOrderAmbisonicChannels;
      inst->gain_compensation = 1.0f;
      {
        const vraudio::SourceId id = 0;
        inst->settings->GetSourceParametersManager()->Register(id);
        auto* params =
            inst->settings->GetSourceParametersManager()->GetMutableParameters(id);
        if (params) {
          params->gain = 1.0f;
        }
        inst->graph->CreateAmbisonicSource(id, vraudio::kNumFirstOrderAmbisonicChannels);
        inst->source_ids.push_back(id);
      }
      break;
    default:
      return nullptr;
  }

  if (angles && num_speakers > 0 && num_speakers <= kMaxVirtualSpeakers) {
    inst->source_ids.reserve(num_speakers);
    for (size_t i = 0; i < num_speakers; ++i) {
      inst->source_ids.push_back(
          CreateVirtualSpeaker(inst.get(), static_cast<vraudio::SourceId>(i), angles[i]));
    }
  }

  const float vol = (cfg->master_volume > 0.0f) ? cfg->master_volume : 1.0f;
  inst->settings->SetMasterGain(vol * inst->gain_compensation);
  return inst.release();
}

int resonance_process(resonance_inst_t* inst, const float* in_interleaved,
                      size_t in_channels, float* out_interleaved,
                      size_t num_frames) {
  if (!inst || !inst->graph || !in_interleaved || !out_interleaved) {
    return -1;
  }
  if (in_channels != inst->expected_in_channels ||
      num_frames != inst->cfg.frames_per_buffer) {
    return -1;
  }

  if (inst->cfg.mode == RESONANCE_MODE_FOA_AMBIX) {
    vraudio::AudioBuffer* buf = inst->graph->GetMutableAudioBuffer(inst->source_ids[0]);
    if (!buf) {
      return -1;
    }
    vraudio::FillAudioBuffer(in_interleaved, num_frames, in_channels, buf);
  } else {
    /* Deinterleave each channel directly into its virtual speaker mono AudioBuffer. */
    for (size_t ch = 0; ch < in_channels; ++ch) {
      vraudio::AudioBuffer* buf =
          inst->graph->GetMutableAudioBuffer(inst->source_ids[ch]);
      if (!buf) {
        return -1;
      }
      float* dst = (*buf)[0].begin();
      for (size_t f = 0; f < num_frames; ++f) {
        dst[f] = in_interleaved[f * in_channels + ch];
      }
    }
  }

  if (inst->graph->GetRoomEffectsEnabled()) {
    inst->graph->UpdateRoomReflections();
    inst->graph->UpdateRoomReverb();
  }

  const float master_gain = inst->settings->GetMasterGain();
  const auto& listener_pos = inst->settings->GetHeadPosition();
  const float refl_gain = inst->settings->GetReflectionProperties().gain;
  const float rev_gain = inst->settings->GetReverbProperties().gain;
  inst->settings->GetSourceParametersManager()->ProcessAllParameters(
      [master_gain, refl_gain, rev_gain, &listener_pos](
          vraudio::SourceParameters* parameters) {
        vraudio::UpdateAttenuationParameters(master_gain, refl_gain, rev_gain,
                                             listener_pos, parameters);
      });

  inst->graph->Process();
  const vraudio::AudioBuffer* stereo = inst->graph->GetStereoBuffer();
  if (!stereo) {
    std::memset(out_interleaved, 0,
                num_frames * vraudio::kNumStereoChannels * sizeof(float));
    return 0;
  }

  const float* left = (*stereo)[0].begin();
  const float* right = (*stereo)[1].begin();
  for (size_t f = 0; f < num_frames; ++f) {
    out_interleaved[f * 2 + 0] = left[f];
    out_interleaved[f * 2 + 1] = right[f];
  }
  return 0;
}

void resonance_set_head_pose(resonance_inst_t* inst, const float pos[3],
                             const float quat[4]) {
  if (!inst || !inst->settings) {
    return;
  }
  if (pos) {
    inst->settings->SetHeadPosition(
        vraudio::WorldPosition(pos[0], pos[1], pos[2]));
  }
  if (quat) {
    /* WorldRotation = Eigen::Quaternion(w, x, y, z); external ABI is (x, y, z, w). */
    vraudio::WorldRotation q(quat[3], quat[0], quat[1], quat[2]);
    if (q.squaredNorm() > 1e-12f) {
      q.normalize();
    } else {
      q = vraudio::WorldRotation::Identity();
    }
    inst->settings->SetHeadRotation(q);
  }
}

void resonance_set_stereo_speaker_mode(resonance_inst_t* inst, bool enabled) {
  if (inst && inst->settings) {
    inst->settings->SetStereoSpeakerMode(enabled);
  }
}

void resonance_set_master_volume(resonance_inst_t* inst, float volume) {
  if (inst && inst->settings) {
    inst->settings->SetMasterGain(
        std::max(0.0f, volume) * inst->gain_compensation);
  }
}

void resonance_set_room_enabled(resonance_inst_t* inst, bool enabled) {
  if (inst && inst->graph) {
    inst->graph->EnableRoomEffects(enabled);
  }
}

void resonance_free(resonance_inst_t* inst) {
  delete inst;
}

}  // extern "C"
