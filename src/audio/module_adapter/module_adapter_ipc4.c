// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2023 Intel Corporation. All rights reserved.
//
// Author: Baofeng Tian <baofeng.tian@intel.com>

/**
 * \file
 * \brief Module Adapter ipc4: module adapter ipc4 specific code
 * \author Baofeng Tian <baofeng.tian@intel.com>
 */

#include <sof/audio/buffer.h>
#include <sof/audio/component.h>
#include <sof/audio/ipc-config.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline.h>
#include <sof/common.h>
#include <sof/lib/cold.h>
#include <sof/lib/mailbox.h>
#include <sof/lib/vregion.h>
#include <sof/ut.h>
#include <sof/schedule/dp_schedule.h>
#include <module/module/interface.h>
#include <rtos/symbol.h>
#include <ipc4/base_fw.h>
#include <limits.h>
#include <stdint.h>

LOG_MODULE_DECLARE(module_adapter, CONFIG_SOF_LOG_LEVEL);

__cold int module_ext_init_decode(const struct comp_driver *drv,
				  struct module_ext_init_data *ext_data,
				  struct ipc_config_process *spec)
{
	const struct ipc4_module_init_ext_init *ext_init;
	const struct ipc4_module_init_ext_object *obj;
	bool last_object;
	size_t consumed;

	assert_can_be_cold();

	assert(drv->type == SOF_COMP_MODULE_ADAPTER);

	/* Validate size before dereferencing ext_init pointer */
	if (spec->size < sizeof(*ext_init)) {
		comp_cl_err(drv, "Size too small for ext init %u < %zu",
			    spec->size, sizeof(*ext_init));
		return -EINVAL;
	}

	ext_init = (const struct ipc4_module_init_ext_init *)spec->data;
	last_object = !ext_init->data_obj_array;
	/* TODO: Handle ext_init->gna_used and ext_init->rtos_domain here */
	/* Get the first obj struct right after ext_init struct */
	obj = (const struct ipc4_module_init_ext_object *)(ext_init + 1);
	while (!last_object) {
		const struct ipc4_module_init_ext_object *next_obj;

		/* Check if there is space for the object header */
		if ((unsigned char *)(obj + 1) - spec->data > spec->size) {
			comp_cl_err(drv, "ext init obj overflow, %u > %u",
				    (unsigned char *)(obj + 1) - spec->data, spec->size);
			return -EINVAL;
		}
		/* Calculate would be next object position and check if current object fits */
		next_obj = (const struct ipc4_module_init_ext_object *)
			(((uint32_t *) (obj + 1)) + obj->object_words);
		if ((unsigned char *)next_obj - spec->data > spec->size) {
			comp_cl_err(drv, "ext init object array overflow, %u > %u",
				    (unsigned char *)obj - spec->data, spec->size);
			return -EINVAL;
		}
		switch (obj->object_id) {
		case IPC4_MOD_INIT_DATA_ID_DP_DATA:
		{
			/* Get dp_data struct that follows the obj struct */
			const struct ipc4_module_init_ext_obj_dp_data *dp_data =
				(const struct ipc4_module_init_ext_obj_dp_data *)(obj + 1);

			if (obj->object_words * sizeof(uint32_t) < sizeof(*dp_data)) {
				comp_cl_warn(drv, "dp_data object too small %zu < %zu",
					     obj->object_words * sizeof(uint32_t),
					     sizeof(*dp_data));
				break;
			}
			ext_data->dp_data = dp_data;
			comp_cl_info(drv,
				     "init_ext_obj_dp_data domain %u stack %u heap %u",
				     dp_data->domain_id, dp_data->stack_bytes,
				     dp_data->heap_bytes);
			break;
		}
		case IPC4_MOD_INIT_DATA_ID_MODULE_DATA:
		{
			/*
			 * set the module init_data. Modules must copy/save this in their init
			 * callbacks if they need this to be persistent
			 */
			ext_data->module_data = (const void *)(obj + 1);
			ext_data->module_data_size = obj->object_words * sizeof(uint32_t);
			comp_cl_info(drv, "module init data size %u bytes",
				     ext_data->module_data_size);
			break;
		}
		default:
			comp_cl_info(drv, "Unknown ext init object id %u of %u words",
				     obj->object_id, obj->object_words);
		}
		/* Read the last object flag from obj header */
		last_object = obj->last_object;
		/* Move to next object */
		obj = next_obj;
	}

	/*
	 * Remove decoded ext_init payload from spec.
	 * consumed <= spec->size is guaranteed here:
	 * - no-loop path: consumed == sizeof(*ext_init) <= spec->size (validated above)
	 * - loop path: in-loop bounds checks (obj/next_obj vs spec->size) ensure
	 *   obj never advances past spec->data + spec->size
	 */
	consumed = (unsigned char *)obj - spec->data;
	assert(consumed <= spec->size);

	spec->size -= consumed;
	spec->data = (const unsigned char *)obj;

	return 0;
}

/**
 * \brief Check whether the entire base configuration is zeroed.
 * \param[in] base_cfg - Base module configuration to inspect.
 *
 * \return: true if every byte is zero, otherwise false.
 */
static bool is_probe_module(struct ipc4_base_module_cfg *base_cfg)
{
	const unsigned char *p = (const unsigned char *)base_cfg;
	size_t s = sizeof(*base_cfg);

	for (size_t i = 0; i < s; i++) {
		if (p[i] != 0) {
			return false;
		}
	}
	return true;
}

/*
 * \module adapter data initialize.
 * \param[in] dev - device.
 * \param[in] config - component ipc descriptor pointer.
 * \param[in] dst - module adapter config data.
 * \param[in] spec - passdowned data from driver.
 *
 * \return: 0 - no error; < 0, error happened.
 */
__cold int module_adapter_init_data(struct comp_dev *dev,
				    struct module_config *dst,
				    const struct comp_ipc_config *config,
				    const void *spec,
				    struct vregion *vreg)
{
	const struct ipc4_base_module_extended_cfg *cfg;
	const struct ipc_config_process *args = spec;
	size_t cfgsz = args->size;

	assert_can_be_cold();

	assert(dev->drv->type == SOF_COMP_MODULE_ADAPTER);
	cfg = (const struct ipc4_base_module_extended_cfg *)args->data;

	if (cfg == NULL)
		return -EINVAL;
	if (cfgsz > MAILBOX_HOSTBOX_SIZE || cfgsz < sizeof(cfg->base_cfg)) {
		comp_err(dev, "invalid config size %zu", cfgsz);
		return -EINVAL;
	}

	dst->base_cfg = cfg->base_cfg;
	dst->size = cfgsz;

	/* Host-supplied channel count indexes CONFIG_PLATFORM_MAX_CHANNELS arrays. */
	if ((dst->base_cfg.audio_fmt.channels_count == 0 ||
	     dst->base_cfg.audio_fmt.channels_count > CONFIG_PLATFORM_MAX_CHANNELS) &&
	    !is_probe_module(&dst->base_cfg)) {
		comp_err(dev, "invalid channels count %u",
			 dst->base_cfg.audio_fmt.channels_count);
		return -EINVAL;
	}

	if (cfgsz >= sizeof(*cfg)) {
		int n_in = cfg->base_cfg_ext.nb_input_pins;
		int n_out = cfg->base_cfg_ext.nb_output_pins;
		size_t pinsz = (n_in * sizeof(*dst->input_pins))
			     + (n_out * sizeof(*dst->output_pins));

		if (cfgsz == (sizeof(*cfg) + pinsz)) {
			if (n_in > IPC4_MAX_SRC_QUEUE || n_out > IPC4_MAX_DST_QUEUE)
				return -EINVAL;

			dst->nb_input_pins = n_in;
			dst->nb_output_pins = n_out;
			/*
			 * A DP module is created in kernel mode, and its allocation
			 * context is in user-writable memory: take the pins from
			 * the lifetime area of its region, which the kernel holds.
			 * They are freed with the region.
			 */
			if (vreg)
				dst->input_pins = vregion_lifetime_alloc_align(vreg, pinsz, 0,
									       true);
			else
				dst->input_pins = sof_ctx_alloc(dev->mod->priv.resources.alloc,
								 SOF_MEM_FLAG_USER |
								 SOF_MEM_FLAG_COHERENT,
								 pinsz, 0);
			if (!dst->input_pins)
				return -ENOMEM;

			dst->output_pins = (void *)&dst->input_pins[n_in];
			memcpy_s(dst->input_pins, pinsz,
				 &cfg->base_cfg_ext.pin_formats[0], pinsz);
		}
	}

	/* Always provide init_data so legacy modules have a valid pointer.
	 * Extended-init-aware modules (e.g. cadence) read
	 * ext_data->module_data directly and never dereference init_data.
	 * Note: cfg points into the IPC mailbox and must not be used
	 * persistently; it is reset to NULL by module_adapter_reset_data()
	 * in module_adapter_new_ext() after module_init() returns.
	 */
	dst->init_data = cfg;
	if (!config->ipc_extended_init || !dst->ext_data->module_data)
		dst->avail = true;

	return 0;
}

void module_adapter_reset_data(struct module_config *dst)
{
	dst->init_data = NULL;
}

void module_adapter_set_params(struct processing_module *mod, struct sof_ipc_stream_params *params)
{
	ipc4_base_module_cfg_to_stream_params(&mod->priv.cfg.base_cfg, params);
}

int module_adapter_set_state(struct processing_module *mod, struct comp_dev *dev,
			     int cmd)
{
	return comp_set_state(dev, cmd);
}
EXPORT_SYMBOL(module_adapter_set_state);

__cold int module_set_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
				   bool last_block, uint32_t data_offset_size, const char *data)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;
	struct module_data *md = &mod->priv;
	enum module_cfg_fragment_position pos;
	size_t fragment_size;

	assert_can_be_cold();

	/* set fragment position */
	pos = first_last_block_to_frag_pos(first_block, last_block);

	switch (pos) {
	case MODULE_CFG_FRAGMENT_SINGLE:
		fragment_size = data_offset_size;
		break;
	case MODULE_CFG_FRAGMENT_MIDDLE:
		fragment_size = MAILBOX_DSPBOX_SIZE;
		break;
	case MODULE_CFG_FRAGMENT_FIRST:
		if (md->runtime_params) {
			comp_err(dev, "FIRST fragment while a request is in progress");
			return -EBUSY;
		}
		md->new_cfg_size = data_offset_size;
		fragment_size = MAILBOX_DSPBOX_SIZE;
		break;
	case MODULE_CFG_FRAGMENT_LAST:
		fragment_size = md->new_cfg_size - data_offset_size;
		break;
	default:
		comp_err(dev, "invalid fragment position");
		return -EINVAL;
	}

	if (fragment_size > MAILBOX_HOSTBOX_SIZE) {
		comp_err(dev, "invalid large_config fragment size %u", fragment_size);
		return -EINVAL;
	}

	if (interface->set_configuration) {
#if CONFIG_SOF_USERSPACE_APPLICATION
		if (mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP) {
			union scheduler_dp_thread_ipc_param param = {
				.set_config = {
					.param_id = param_id,
					.position = pos,
					.data_offset_size = data_offset_size,
					.data = data,
					.fragment_size = fragment_size,
				},
			};

			return scheduler_dp_thread_ipc(mod, SOF_IPC4_MOD_LARGE_CONFIG_SET, &param);
		} else
#endif
			return interface->set_configuration(mod, param_id, pos, data_offset_size,
							    (const uint8_t *)data, fragment_size,
							    NULL, 0);
	}

	return 0;
}

__cold int module_get_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
				   bool last_block, uint32_t *data_offset_size, char *data)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;
	struct module_data *md = &mod->priv;
	size_t fragment_size;

	assert_can_be_cold();

	/* set fragment size */
	if (first_block) {
		if (last_block)
			fragment_size = md->cfg.size;
		else
			fragment_size = SOF_IPC_MSG_MAX_SIZE;
	} else {
		if (!last_block) {
			fragment_size = SOF_IPC_MSG_MAX_SIZE;
		} else {
			if (*data_offset_size > md->cfg.size) {
				comp_err(dev, "invalid data_offset_size %u > cfg size %zu",
					 *data_offset_size, md->cfg.size);
				return -EINVAL;
			}
			fragment_size = md->cfg.size - *data_offset_size;
		}
	}

	if (interface->get_configuration) {
#if CONFIG_SOF_USERSPACE_APPLICATION
		if (mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP) {
			union scheduler_dp_thread_ipc_param param = {
				.get_config = {
					.param_id = param_id,
					.data_offset_size = *data_offset_size,
					.data = data,
					.fragment_size = fragment_size,
				},
			};

			int ret = scheduler_dp_thread_ipc(mod, SOF_IPC4_MOD_LARGE_CONFIG_GET,
							  &param);
			if (!ret)
				*data_offset_size = param.get_config.data_offset_size;
			return ret;
		} else
#endif
			return interface->get_configuration(mod, param_id, data_offset_size,
							    (uint8_t *)data, fragment_size);
	}

	/*
	 * Return error if getter is not implemented. Otherwise, the host will suppose
	 * the GET_VALUE command is successful, but the received cdata is not filled.
	 */
	return -EIO;
}

int module_adapter_get_attribute(struct comp_dev *dev, uint32_t type, void *value)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	switch (type) {
	case COMP_ATTR_BASE_CONFIG:
		memcpy_s(value, sizeof(struct ipc4_base_module_cfg),
			 &mod->priv.cfg.base_cfg, sizeof(mod->priv.cfg.base_cfg));
		break;
	case COMP_ATTR_IPC4_CONFIG:
#if CONFIG_SOF_USERSPACE_APPLICATION
		/* run the module code in the DP thread, it checks the operation exists */
		if (mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP) {
			union scheduler_dp_thread_ipc_param param = { 0 };
			int ret = scheduler_dp_thread_ipc(mod, SOF_IPC4_MOD_CONFIG_GET, &param);

			if (!ret)
				*(uint32_t *)value = param.config_param;
			return ret;
		}
#endif
		if (interface->get_config_param)
			return interface->get_config_param(mod, (uint32_t *)value);
		return -ENOEXEC;
	default:
		return -EINVAL;
	}

	return 0;
}

int module_adapter_set_attribute(struct comp_dev *dev, uint32_t type, void *value)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	switch (type) {
	case COMP_ATTR_IPC4_CONFIG:
#if CONFIG_SOF_USERSPACE_APPLICATION
		/* run the module code in the DP thread, it checks the operation exists */
		if (mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_DP) {
			union scheduler_dp_thread_ipc_param param = {
				.config_param = *(uint32_t *)value,
			};

			return scheduler_dp_thread_ipc(mod, SOF_IPC4_MOD_CONFIG_SET, &param);
		}
#endif
		if (interface->set_config_param)
			return interface->set_config_param(mod, *(uint32_t *)value);
		return -ENOEXEC;
	default:
		return -EINVAL;
	}

	return 0;
}

__cold static void module_adapter_update_sinks_sources(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);
	struct comp_buffer *sink_buffer;
	struct comp_buffer *source_buffer;
	int i;

	assert_can_be_cold();

	/* acquire all sink and source buffers, get handlers to sink/source API */
	i = 0;
	comp_dev_for_each_consumer(dev, sink_buffer) {
		mod->sinks[i] = audio_buffer_get_sink(&sink_buffer->audio_buffer);
		i++;
	}
	mod->num_of_sinks = i;

	i = 0;
	comp_dev_for_each_producer(dev, source_buffer) {
		mod->sources[i] = audio_buffer_get_source(&source_buffer->audio_buffer);
		i++;
	}
	mod->num_of_sources = i;

	comp_dbg(dev, "num_sources=%d num_sinks=%d", mod->num_of_sinks, mod->num_of_sources);
}

__cold static int module_update_source_buffer_params(struct processing_module *mod,
						     const struct bind_info *bind_data)
{
	struct module_config *dst = &mod->priv.cfg;
	struct sof_ipc_stream_params params;
	struct comp_buffer *buffer;
	int dst_queue_id = bind_data->ipc4_data->extension.r.dst_queue;

	assert_can_be_cold();

	/* only update buffer params for sink components */
	if (bind_data->bind_type != COMP_BIND_TYPE_SOURCE)
		return 0;

	comp_dev_for_each_producer(mod->dev, buffer) {
		if (IPC4_SINK_QUEUE_ID(buffer->stream.runtime_stream_params.id) != dst_queue_id)
			continue;

		/* use base_cfg params for pin 0 or if base config extn is missing */
		if (!dst_queue_id || dst_queue_id >= dst->nb_input_pins) {
			buffer_set_params(buffer, mod->stream_params, BUFFER_UPDATE_FORCE);
			return 0;
		}

		/* otherwise use the respective input pin audio format */
		ipc4_audio_format_to_stream_params(&dst->input_pins[dst_queue_id].audio_fmt,
						   &params);
		buffer_set_params(buffer, &params, BUFFER_UPDATE_FORCE);
		return 0;
	}

	return 0;
}

__cold int module_adapter_bind(struct comp_dev *dev, const struct bind_info *bind_data)
{
	struct processing_module *mod = comp_mod(dev);
	struct comp_buffer *buffer;
	unsigned int count = 0;
	int ret;

	assert_can_be_cold();

	/*
	 * The buffer is already connected here and every connected buffer
	 * takes a slot in mod->sinks[] or mod->sources[].
	 */
	if (bind_data->bind_type == COMP_BIND_TYPE_SINK) {
		comp_dev_for_each_consumer(dev, buffer)
			count++;
	} else {
		comp_dev_for_each_producer(dev, buffer)
			count++;
	}

	if (count > CONFIG_MODULE_MAX_CONNECTIONS) {
		comp_err(dev, "%u connections exceed max %d", count, CONFIG_MODULE_MAX_CONNECTIONS);
		return -EINVAL;
	}

	ret = module_update_source_buffer_params(mod, bind_data);
	if (ret < 0)
		return ret;

	ret = module_bind(mod, bind_data);
	if (ret < 0)
		return ret;

	module_adapter_update_sinks_sources(dev);

	return 0;
}

__cold int module_adapter_unbind(struct comp_dev *dev, const struct bind_info *unbind_data)
{
	struct processing_module *mod = comp_mod(dev);
	int ret;

	assert_can_be_cold();

	ret = module_unbind(mod, unbind_data);
	if (ret < 0)
		return ret;

	module_adapter_update_sinks_sources(dev);

	return 0;
}

uint64_t module_adapter_get_total_data_processed(struct comp_dev *dev,
						 uint32_t stream_no, bool input)
{
	struct processing_module *mod = comp_mod(dev);
	const struct module_interface *const interface = mod->dev->drv->adapter_ops;

	if (interface->endpoint_ops && interface->endpoint_ops->get_total_data_processed)
		return interface->endpoint_ops->get_total_data_processed(dev, stream_no, input);

	if (input)
		return mod->total_data_consumed;
	else
		return mod->total_data_produced;
}

int module_adapter_sink_src_prepare(struct comp_dev *dev)
{
	struct processing_module *mod = comp_mod(dev);

	/* Prepare module */
	return module_prepare(mod, mod->sources, mod->num_of_sources,
			      mod->sinks, mod->num_of_sinks);
}
