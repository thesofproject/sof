/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * A module sets the period and the period frame count of its component with
 * these functions, in its prepare operation, and the stream direction in its
 * init operation, instead of writing them to the component. The code of a DP
 * module in CONFIG_SOF_USERSPACE_APPLICATION builds runs in the module's own
 * memory domain, so for such a module the values are kept in the module, and
 * the module adapter sets them for the component when the operation returns.
 * Other modules set them for the component directly.
 */

#ifndef __SOF_AUDIO_MODULE_ADAPTER_MODULE_PERIOD_H__
#define __SOF_AUDIO_MODULE_ADAPTER_MODULE_PERIOD_H__

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <stdbool.h>
#include <stdint.h>

#if CONFIG_SOF_USERSPACE_APPLICATION
static inline bool module_period_deferred(const struct processing_module *mod)
{
	return mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP;
}
#endif

/**
 * \brief Set the period of the component.
 * \param[in,out] mod Processing module.
 * \param[in] period Period in microseconds.
 */
static inline void module_set_period(struct processing_module *mod, uint32_t period)
{
#if CONFIG_SOF_USERSPACE_APPLICATION
	if (module_period_deferred(mod)) {
		mod->dp_period = period;
		mod->dp_period_set = true;
		return;
	}
#endif
	mod->dev->period = period;
}

/**
 * \brief Get the period of the component, including one set by the module.
 * \param[in] mod Processing module.
 * \return Period in microseconds.
 */
static inline uint32_t module_get_period(const struct processing_module *mod)
{
#if CONFIG_SOF_USERSPACE_APPLICATION
	if (mod->dp_period_set)
		return mod->dp_period;
#endif
	return mod->dev->period;
}

/**
 * \brief Set the period frame count of the component for a sample rate.
 * \param[in,out] mod Processing module.
 * \param[in] rate Sample rate in Hz.
 * \return Period frame count, see component_set_nearest_period_frames().
 */
static inline uint32_t module_set_period_frames(struct processing_module *mod, uint32_t rate)
{
#if CONFIG_SOF_USERSPACE_APPLICATION
	if (module_period_deferred(mod)) {
		mod->dp_frames_rate = rate;
		mod->dp_frames = (uint32_t)comp_nearest_period_frames(rate, module_get_period(mod));
		mod->dp_frames_set = true;
		return mod->dp_frames;
	}
#endif
	component_set_nearest_period_frames(mod->dev, rate);
	return mod->dev->frames;
}

/**
 * \brief Get the period frame count of the component, including one set by
 *	  the module.
 * \param[in] mod Processing module.
 * \return Period frame count.
 */
static inline uint32_t module_get_period_frames(const struct processing_module *mod)
{
#if CONFIG_SOF_USERSPACE_APPLICATION
	if (mod->dp_frames_set)
		return mod->dp_frames;
#endif
	return mod->dev->frames;
}

/**
 * \brief Set the stream direction of the component, in the init operation.
 * \param[in,out] mod Processing module.
 * \param[in] direction SOF_IPC_STREAM_PLAYBACK or SOF_IPC_STREAM_CAPTURE.
 */
static inline void module_set_direction(struct processing_module *mod, uint32_t direction)
{
#if CONFIG_SOF_USERSPACE_APPLICATION
	if (module_period_deferred(mod)) {
		mod->dp_direction = direction;
		mod->dp_direction_set = true;
		return;
	}
#endif
	mod->dev->direction = direction;
	mod->dev->direction_set = true;
}

/**
 * \brief comp_verify_params() for a module.
 * \param[in,out] mod Processing module.
 * \param[in] flag Specifies which parameter should not be updated.
 * \param[in,out] params PCM stream parameters.
 * \return 0 on success, negative error code on failure.
 */
static inline int module_verify_params(struct processing_module *mod, uint32_t flag,
				       struct sof_ipc_stream_params *params)
{
#if CONFIG_SOF_USERSPACE_APPLICATION
	if (module_period_deferred(mod)) {
		struct comp_buffer *buf;
		int ret = comp_verify_buffer_params(mod->dev, flag, params, &buf);

		if (!ret && buf)
			module_set_period_frames(mod, audio_stream_get_rate(&buf->stream));

		return ret;
	}
#endif
	return comp_verify_params(mod->dev, flag, params);
}

#endif /* __SOF_AUDIO_MODULE_ADAPTER_MODULE_PERIOD_H__ */
