/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Minimal DirectSoundPath header for DSP-only Valve Steam Audio LLEXT build
 * (avoids pulling in offline raytracing scene.h / mesh.fbs.h headers).
 */
#pragma once

#include "bands.h"

namespace ipl {

struct DirectSoundPath
{
	float distanceAttenuation;
	float airAbsorption[Bands::kNumBands];
	float delay;
	float occlusion;
	float transmission[Bands::kNumBands];
	float directivity;
};

} /* namespace ipl */
