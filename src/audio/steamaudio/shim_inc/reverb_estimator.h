/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal Reverb struct header for DSP-only Valve Steam Audio LLEXT build
 * (avoids pulling in offline baking energy_field.h / flatbuffers headers).
 */
#pragma once

#include "bands.h"

namespace ipl {

struct Reverb
{
	float reverbTimes[Bands::kNumBands];
};

struct I3DL2Reverb
{
	float room;
	float roomHigh;
	float roomLow;
	float decayTime;
	float decayHighRatio;
	float reflections;
	float reflectionsDelay;
	float reverb;
	float reverbDelay;
	float hfReference;
	float lfReference;
	float roomRolloff;
	float diffusion;
	float density;
};

} /* namespace ipl */
