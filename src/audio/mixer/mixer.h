/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2019 Intel Corporation. All rights reserved.
 *
 * Author: Janusz Jankowski <janusz.jankowski@linux.intel.com>
 */

#ifndef __SOF_AUDIO_MIXER_H__
#define __SOF_AUDIO_MIXER_H__

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/format.h>
#include <stddef.h>
#include <stdint.h>

#ifdef UNIT_TEST
void sys_comp_module_mixer_interface_init(void);
#endif

#define MIXER_GENERIC

#if defined(__XCC__)
#include <xtensa/config/core-isa.h>

#if XCHAL_HAVE_HIFI3 || XCHAL_HAVE_HIFI4
#undef MIXER_GENERIC
#endif

#elif defined(CONFIG_MIXER_ARM_SIMD) || defined(CONFIG_MIXER_RISCV_SIMD)
#undef MIXER_GENERIC
#endif

#define MIXER_MAX_SOURCES	2

/**
 * \brief mixer processing function interface
 *
 * The buffers are acquired and committed by the module's process callback. Each
 * processing function receives ready-to-use circular buffer descriptors and only
 * performs the mixing.
 *
 * \param[in,out] sink Sink circular buffer descriptor to write mixed data to.
 * \param[in] sources Array of source circular buffer descriptors to mix.
 * \param[in] num_sources Number of valid entries in \p sources.
 * \param[in] samples Total number of samples (frames * channels) to mix.
 */
typedef void (*mixer_func)(struct cir_buf_sink *sink, struct cir_buf_source *sources,
			   int num_sources, size_t samples);

/* mixer component private data */
struct mixer_data {
	mixer_func mix_func;
};

/** \brief Volume processing functions map. */
struct mixer_func_map {
	enum sof_ipc_frame frame_fmt;	/**< frame format */
	mixer_func func;	/**< volume processing function */
};

/** \brief Map of formats with dedicated processing functions. */
extern const struct mixer_func_map mixer_func_map[];

/** \brief Number of processing functions. */
extern const size_t mixer_func_count;

/**
 * \brief Retrievies mixer processing function.
 * \param[in,out] dev Mixer base component device.
 * \param[in] fmt Frame format to match against.
 */
static inline mixer_func mixer_get_processing_function(struct comp_dev *dev,
						       enum sof_ipc_frame fmt)
{
	int i;

	/* map the volume function for source and sink buffers */
	for (i = 0; i < mixer_func_count; i++) {
		if (fmt != mixer_func_map[i].frame_fmt)
			continue;

		return mixer_func_map[i].func;
	}

	return NULL;
}

#endif /* __SOF_AUDIO_MIXER_H__ */
