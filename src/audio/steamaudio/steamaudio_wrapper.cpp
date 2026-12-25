/* SPDX-License-Identifier: BSD-3-Clause
 *
 * C++17 bridge wrapping Valve Steam Audio v4.8.1 core DSP effects directly
 * (Direct, Binaural/KEMAR, Parametric Reverb, Ambisonics, Panning,
 * Virtual Surround) for SOF DSP LLEXT execution.
 */

#include "steamaudio_wrapper.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

#include "ambisonics_decode_effect.h"
#include "ambisonics_encode_effect.h"
#include "audio_buffer.h"
#include "binaural_effect.h"
#include "direct_effect.h"
#include "hrtf_database.h"
#include "log.h"
#include "memory_allocator.h"
#include "panning_effect.h"
#include "reverb_effect.h"
#include "speaker_layout.h"
#include "virtual_surround_effect.h"

namespace ipl {

Log &gLog()
{
	static Log sDspLog;
	return sDspLog;
}

Memory &gMemory()
{
	static Memory sDspMemory;
	return sDspMemory;
}

} /* namespace ipl */

extern "C" {
int sa_shim_posix_memalign(void **memptr, size_t alignment, size_t size);
void sa_shim_free(void *ptr);
}

static void *sa_ipl_alloc(size_t size, size_t alignment)
{
	void *p = nullptr;

	if (sa_shim_posix_memalign(&p, alignment < 16 ? 16 : alignment, size) != 0)
		return nullptr;
	return p;
}

static void sa_ipl_free(void *ptr)
{
	sa_shim_free(ptr);
}

struct steamaudio_inst {
	struct steamaudio_cfg cfg;
	struct steamaudio_params params;

	ipl::AudioSettings audioSettings;
	ipl::SpeakerLayout stereoLayout;
	ipl::SpeakerLayout surroundLayout;

	std::unique_ptr<ipl::HRTFDatabase> hrtf;
	std::unique_ptr<ipl::DirectEffect> directEffect;
	std::unique_ptr<ipl::BinauralEffect> binauralEffect;
	std::unique_ptr<ipl::ReverbEffect> reverbEffect;
	std::unique_ptr<ipl::PanningEffect> panningEffect;
	std::unique_ptr<ipl::AmbisonicsEncodeEffect> ambisonicsEncode;
	std::unique_ptr<ipl::AmbisonicsDecodeEffect> ambisonicsDecode;
	std::unique_ptr<ipl::VirtualSurroundEffect> virtualSurround;

	std::unique_ptr<ipl::AudioBuffer> monoIn;
	std::unique_ptr<ipl::AudioBuffer> monoTmp;
	std::unique_ptr<ipl::AudioBuffer> monoReverb;
	std::unique_ptr<ipl::AudioBuffer> foaBuf;
	std::unique_ptr<ipl::AudioBuffer> multiIn;
	std::unique_ptr<ipl::AudioBuffer> stereoOut;
};

static void sa_init_default_params(struct steamaudio_params *p,
				   uint32_t mask, float volume)
{
	p->feature_mask = mask ? mask : (SA_FEAT_DIRECT | SA_FEAT_BINAURAL);
	p->direction[0] = 0.7071f;
	p->direction[1] = 0.0f;
	p->direction[2] = -0.7071f;
	p->spatial_blend = 1.0f;
	p->distance_atten = 1.0f;
	p->occlusion = 1.0f;
	p->air_absorption[0] = 1.0f;
	p->air_absorption[1] = 0.95f;
	p->air_absorption[2] = 0.88f;
	p->transmission[0] = 1.0f;
	p->transmission[1] = 1.0f;
	p->transmission[2] = 1.0f;
	p->reverb_t60[0] = 1.2f;
	p->reverb_t60[1] = 1.0f;
	p->reverb_t60[2] = 0.8f;
	p->reverb_wet = 0.25f;
	p->master_volume = volume > 0.0f ? volume : 1.0f;
}

extern "C" {

steamaudio_inst_t *steamaudio_create(const struct steamaudio_cfg *cfg)
{
	if (!cfg || cfg->sample_rate_hz <= 0 || cfg->frames_per_buffer < 16)
		return nullptr;

	/* Wire Valve's ipl::gMemory() allocator to SOF LLEXT heap shims */
	ipl::gMemory().init(sa_ipl_alloc, sa_ipl_free);

	auto inst = std::make_unique<steamaudio_inst>();
	inst->cfg = *cfg;
	sa_init_default_params(&inst->params, cfg->feature_mask, cfg->master_volume);

	inst->audioSettings.samplingRate = cfg->sample_rate_hz;
	inst->audioSettings.frameSize = static_cast<int>(cfg->frames_per_buffer);
	inst->stereoLayout = ipl::SpeakerLayout(ipl::SpeakerLayoutType::Stereo);
	inst->surroundLayout = ipl::SpeakerLayout(ipl::SpeakerLayoutType::FivePointOne);

	/* Built-in KEMAR HRTF database (embedded in hrtf.cpp, zero filesystem I/O) */
	ipl::HRTFSettings hrtfSettings{};
	hrtfSettings.type = ipl::HRTFMapType::Default;
	hrtfSettings.volume = 0.0f;
	hrtfSettings.normType = ipl::HRTFNormType::None;
	inst->hrtf = std::make_unique<ipl::HRTFDatabase>(
		hrtfSettings, inst->audioSettings.samplingRate, inst->audioSettings.frameSize);

	/* Core spatial effects (always-on lightweight set: Direct + Binaural + Panning) */
	ipl::DirectEffectSettings directSettings{};
	directSettings.numChannels = 1;
	inst->directEffect = std::make_unique<ipl::DirectEffect>(
		inst->audioSettings, directSettings);

	ipl::BinauralEffectSettings binSettings{};
	binSettings.hrtf = inst->hrtf.get();
	inst->binauralEffect = std::make_unique<ipl::BinauralEffect>(
		inst->audioSettings, binSettings);

	ipl::PanningEffectSettings panSettings{};
	panSettings.speakerLayout = &inst->stereoLayout;
	inst->panningEffect = std::make_unique<ipl::PanningEffect>(panSettings);

	/* Optional heavier effects allocated only when enabled in feature_mask */
	if (cfg->feature_mask & SA_FEAT_REVERB) {
		inst->reverbEffect = std::make_unique<ipl::ReverbEffect>(inst->audioSettings);
		inst->monoReverb = std::make_unique<ipl::AudioBuffer>(1, inst->audioSettings.frameSize);
	}

	if (cfg->feature_mask & SA_FEAT_AMBISONICS) {
		ipl::AmbisonicsEncodeEffectSettings encSettings{};
		encSettings.maxOrder = 1;
		inst->ambisonicsEncode = std::make_unique<ipl::AmbisonicsEncodeEffect>(encSettings);

		ipl::AmbisonicsDecodeEffectSettings decSettings{};
		decSettings.speakerLayout = &inst->stereoLayout;
		decSettings.maxOrder = 1;
		decSettings.hrtf = inst->hrtf.get();
		inst->ambisonicsDecode = std::make_unique<ipl::AmbisonicsDecodeEffect>(
			inst->audioSettings, decSettings);
		inst->foaBuf = std::make_unique<ipl::AudioBuffer>(4, inst->audioSettings.frameSize);
	}

	/* Working buffers (allocated once at prepare time, zero allocs in process()) */
	const int fs = inst->audioSettings.frameSize;
	inst->monoIn = std::make_unique<ipl::AudioBuffer>(1, fs);
	inst->monoTmp = std::make_unique<ipl::AudioBuffer>(1, fs);
	inst->stereoOut = std::make_unique<ipl::AudioBuffer>(2, fs);

	if (cfg->in_channels == 6) {
		ipl::VirtualSurroundEffectSettings vsSettings{};
		vsSettings.speakerLayout = &inst->surroundLayout;
		vsSettings.hrtf = inst->hrtf.get();
		inst->virtualSurround = std::make_unique<ipl::VirtualSurroundEffect>(
			inst->audioSettings, vsSettings);
		inst->multiIn = std::make_unique<ipl::AudioBuffer>(6, fs);
	}

	return inst.release();
}

void steamaudio_free(steamaudio_inst_t *inst)
{
	delete inst;
}

void steamaudio_reset(steamaudio_inst_t *inst)
{
	if (!inst)
		return;
	if (inst->directEffect)
		inst->directEffect->reset();
	if (inst->binauralEffect)
		inst->binauralEffect->reset();
	if (inst->reverbEffect)
		inst->reverbEffect->reset();
	if (inst->panningEffect)
		inst->panningEffect->reset();
	if (inst->ambisonicsEncode)
		inst->ambisonicsEncode->reset();
	if (inst->ambisonicsDecode)
		inst->ambisonicsDecode->reset();
	if (inst->virtualSurround)
		inst->virtualSurround->reset();
}

void steamaudio_set_params(steamaudio_inst_t *inst,
			   const struct steamaudio_params *params)
{
	if (!inst || !params)
		return;
	inst->params = *params;
}

int steamaudio_process(steamaudio_inst_t *inst,
		       const float *in_interleaved,
		       size_t in_channels,
		       float *out_interleaved,
		       size_t num_frames)
{
	if (!inst || !in_interleaved || !out_interleaved || in_channels == 0)
		return -1;

	const size_t block = static_cast<size_t>(inst->audioSettings.frameSize);
	if (num_frames != block)
		return -1;

	const uint32_t mask = inst->params.feature_mask;
	ipl::Vector3f dir(inst->params.direction[0],
			  inst->params.direction[1],
			  inst->params.direction[2]);
	float len = dir.length();
	if (len > 1e-6f)
		dir = dir / len;
	else
		dir = ipl::Vector3f(0.0f, 0.0f, -1.0f);

	/* Virtual Surround path for 5.1 (6-channel) input */
	if ((mask & SA_FEAT_VIRTUAL_SURROUND) && in_channels == 6 &&
	    inst->virtualSurround && inst->multiIn) {
		for (size_t i = 0; i < block; ++i) {
			for (size_t c = 0; c < 6; ++c)
				(*inst->multiIn)[static_cast<int>(c)][i] =
					in_interleaved[i * 6 + c];
		}
		ipl::VirtualSurroundEffectParams vsParams{};
		vsParams.hrtf = inst->hrtf.get();
		inst->stereoOut->makeSilent();
		inst->virtualSurround->apply(vsParams, *inst->multiIn, *inst->stereoOut);
	} else {
		/* Downmix input to mono for object-based spatialization */
		float inv_ch = 1.0f / static_cast<float>(in_channels);
		float *mono = (*inst->monoIn)[0];

		for (size_t i = 0; i < block; ++i) {
			float s = 0.0f;
			for (size_t c = 0; c < in_channels; ++c)
				s += in_interleaved[i * in_channels + c];
			mono[i] = s * inv_ch;
		}

		ipl::AudioBuffer *curMono = inst->monoIn.get();

		/* 1. Direct Path (Distance Attenuation + Air Absorption + Occlusion) */
		if ((mask & SA_FEAT_DIRECT) && inst->directEffect) {
			ipl::DirectEffectParams dp{};
			dp.flags = static_cast<ipl::DirectEffectFlags>(
				ipl::ApplyDistanceAttenuation |
				ipl::ApplyAirAbsorption |
				ipl::ApplyOcclusion);
			dp.transmissionType = ipl::TransmissionType::FreqDependent;
			dp.directPath.distanceAttenuation = inst->params.distance_atten;
			dp.directPath.directivity = 1.0f;
			dp.directPath.occlusion = inst->params.occlusion;
			for (int b = 0; b < 3; ++b) {
				dp.directPath.airAbsorption[b] = inst->params.air_absorption[b];
				dp.directPath.transmission[b] = inst->params.transmission[b];
			}
			inst->monoTmp->makeSilent();
			inst->directEffect->apply(dp, *curMono, *inst->monoTmp);
			curMono = inst->monoTmp.get();
		}

		/* 2. Spatializer: Ambisonics, Binaural HRTF, or Panning */
		inst->stereoOut->makeSilent();
		if ((mask & SA_FEAT_AMBISONICS) && inst->ambisonicsEncode && inst->ambisonicsDecode) {
			ipl::AmbisonicsEncodeEffectParams encParams{};
			encParams.direction = &dir;
			encParams.order = 1;
			inst->foaBuf->makeSilent();
			inst->ambisonicsEncode->apply(encParams, *curMono, *inst->foaBuf);

			ipl::CoordinateSpace3f orient{};
			ipl::AmbisonicsDecodeEffectParams decParams{};
			decParams.order = 1;
			decParams.orientation = &orient;
			decParams.binaural = true;
			decParams.hrtf = inst->hrtf.get();
			inst->ambisonicsDecode->apply(decParams, *inst->foaBuf, *inst->stereoOut);
		} else if ((mask & SA_FEAT_BINAURAL) && inst->binauralEffect) {
			ipl::BinauralEffectParams bp{};
			bp.direction = &dir;
			bp.interpolation = ipl::HRTFInterpolation::NearestNeighbor;
			bp.spatialBlend = inst->params.spatial_blend;
			bp.hrtf = inst->hrtf.get();
			inst->binauralEffect->apply(bp, *curMono, *inst->stereoOut);
		} else if ((mask & SA_FEAT_PANNING) && inst->panningEffect) {
			ipl::PanningEffectParams pp{};
			pp.direction = &dir;
			inst->panningEffect->apply(pp, *curMono, *inst->stereoOut);
		} else {
			/* Mono-to-stereo copy */
			const float *src = (*curMono)[0];
			float *l = (*inst->stereoOut)[0];
			float *r = (*inst->stereoOut)[1];
			std::memcpy(l, src, block * sizeof(float));
			std::memcpy(r, src, block * sizeof(float));
		}

		/* 3. Parametric Reverb (mixed wet into stereo output) */
		if ((mask & SA_FEAT_REVERB) && inst->reverbEffect && inst->params.reverb_wet > 1e-4f) {
			ipl::Reverb rev{};
			rev.reverbTimes[0] = inst->params.reverb_t60[0];
			rev.reverbTimes[1] = inst->params.reverb_t60[1];
			rev.reverbTimes[2] = inst->params.reverb_t60[2];
			ipl::ReverbEffectParams rp{};
			rp.reverb = &rev;
			inst->monoReverb->makeSilent();
			inst->reverbEffect->apply(rp, *curMono, *inst->monoReverb);

			const float wet = inst->params.reverb_wet;
			const float *rv = (*inst->monoReverb)[0];
			float *l = (*inst->stereoOut)[0];
			float *r = (*inst->stereoOut)[1];
			for (size_t i = 0; i < block; ++i) {
				l[i] += rv[i] * wet;
				r[i] += rv[i] * wet;
			}
		}
	}

	/* Apply master gain and interleave stereo output */
	const float gain = inst->params.master_volume;
	const float *l = (*inst->stereoOut)[0];
	const float *r = (*inst->stereoOut)[1];
	for (size_t i = 0; i < block; ++i) {
		out_interleaved[2 * i] = l[i] * gain;
		out_interleaved[2 * i + 1] = r[i] * gain;
	}

	return 0;
}

} /* extern "C" */
