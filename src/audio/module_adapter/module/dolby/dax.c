// SPDX-License-Identifier: BSD-3-Clause
//
// NO EXPRESS OR IMPLIED LICENSES TO ANY PARTY'S PATENT RIGHTS ARE GRANTED BY THIS LICENSE
//
// Copyright(c) 2025 Dolby Laboratories. All rights reserved.
//
// Author: Jun Lai <jun.lai@dolby.com>
//

#include <zephyr/sys/atomic.h>
#include <rtos/init.h>
#include <sof/audio/data_blob.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/compiler_attributes.h>

#include "dax.h"

/*
 * DAX explicitly does not support user mode: it must always run in a
 * kernel-mode DP thread for following reasons:
 *   - shared state is serialised with k_spin_lock(), which requires privileged
 *     interrupt masking and is therefore not usable from a user thread,
 *   - the cross-instance DAX instance manager is a kernel-only static living in
 *     base firmware. it is not mapped into a DP module memory domain,
 *   - not every helper it calls from module context (for instance comp_data_blob_set)
 *     is exported as a syscall.
 *   - a explicit persist/scratch/IO heap buffer size is required for user mode (default is 20KB)
 */
#if CONFIG_USERSPACE && !CONFIG_SOF_USERSPACE_PROXY
#error "Dolby DAX is not user-mode safe"
#endif

LOG_MODULE_REGISTER(dolby_dax_audio_processing, CONFIG_SOF_LOG_LEVEL);
SOF_DEFINE_REG_UUID(dolby_dax_audio_processing);

#define DAX_ENABLE_MASK 0x1
#define DAX_PROFILE_MASK 0x2
#define DAX_DEVICE_MASK 0x4
#define DAX_CP_MASK 0x8
#define DAX_VOLUME_MASK 0x10
#define DAX_CTC_MASK 0x20
#define DAX_TUNING_FILE_MASK 0x40
#define DAX_PROCESSING_MASK 0x10000
#define DAX_RESET_MASK 0x20000
#define DAX_FREE_MASK 0x40000

#define DAX_SWITCH_ENABLE_CONTROL_ID 0
#define DAX_SWITCH_CP_CONTROL_ID 1
#define DAX_SWITCH_CTC_CONTROL_ID 2
#define DAX_ENUM_PROFILE_CONTROL_ID 0
#define DAX_ENUM_DEVICE_CONTROL_ID 1

#define IPC4_DAX_MODULE_CFG_PARAM_BLOB 1

enum dax_flag_opt_mode {
	DAX_FLAG_READ = 0,
	DAX_FLAG_SET,
	DAX_FLAG_CLEAR,
	DAX_FLAG_READ_AND_CLEAR,
};

static int32_t flag_process(struct dax_adapter_data *adapter_data,
			    uint32_t flag,
			    enum dax_flag_opt_mode opt_mode)
{
#ifdef __ZEPHYR__
	atomic_val_t mask = (atomic_val_t)flag;

	switch (opt_mode) {
	case DAX_FLAG_READ:
		return (atomic_get(&adapter_data->proc_flags) & mask) != 0;
	case DAX_FLAG_SET:
		atomic_or(&adapter_data->proc_flags, mask);
		break;
	case DAX_FLAG_CLEAR:
		atomic_and(&adapter_data->proc_flags, ~mask);
		break;
	case DAX_FLAG_READ_AND_CLEAR:
		return (atomic_and(&adapter_data->proc_flags, ~mask) & mask) != 0;
	default:
		break;
	}
#else
	/* Non-Zephyr builds run single-threaded (no DP mode), there is no synchronous problem */
	int32_t old_flags = atomic_get(&adapter_data->proc_flags);

	switch (opt_mode) {
	case DAX_FLAG_READ:
		return (old_flags & flag) != 0;
	case DAX_FLAG_SET:
		atomic_set(&adapter_data->proc_flags, old_flags | flag);
		break;
	case DAX_FLAG_CLEAR:
		atomic_set(&adapter_data->proc_flags, old_flags & ~flag);
		break;
	case DAX_FLAG_READ_AND_CLEAR:
		atomic_set(&adapter_data->proc_flags, old_flags & ~flag);
		return (old_flags & flag) != 0;
	default:
		break;
	}
#endif
	return 0;
}

static int itostr(int num, char *str)
{
	int index = 0, digit_count = 0;
	int temp;

	if (num < 0) {
		str[0] = '-';
		index = 1;
		num = -num;
	}

	if (num == 0) {
		str[index] = '0';
		str[index + 1] = '\0';
		return index + 1;
	}

	temp = num;
	while (temp > 0) {
		temp /= 10;
		digit_count++;
	}

	temp = index + digit_count - 1;
	while (num > 0) {
		str[temp] = (num % 10) + '0';
		num /= 10;
		temp--;
	}

	str[index + digit_count] = '\0';
	return index + digit_count;
}

static void get_params_str(const void *val, uint32_t val_sz,
			   char *params_str, size_t params_str_sz)
{
	const int32_t *param_val = (const int32_t *)val;
	const uint32_t param_sz = val_sz >> 2;
	uint32_t offset = 0;

	if (params_str_sz == 0)
		return;
	params_str[0] = '\0';

	/* Assume each value is an int32_t with maximum 16 characters when converted to string */
	for (uint32_t i = 0; i < param_sz && offset + 16 < params_str_sz; i++) {
		offset += itostr(param_val[i], params_str + offset);
		params_str[offset] = ',';
		offset++;
		params_str[offset] = '\0';
	}
}

static int sof_to_dax_frame_fmt(enum sof_ipc_frame sof_frame_fmt)
{
	switch (sof_frame_fmt) {
	case SOF_IPC_FRAME_S16_LE:
		return DAX_FMT_SHORT_16;
	case SOF_IPC_FRAME_S32_LE:
		return DAX_FMT_INT;
	case SOF_IPC_FRAME_FLOAT:
		return DAX_FMT_FLOAT;
	default:
		return DAX_FMT_UNSUPPORTED;
	}
}

static int sof_to_dax_sample_rate(uint32_t rate)
{
	switch (rate) {
	case 48000:
		return rate;
	default:
		return DAX_RATE_UNSUPPORTED;
	}
}

static int sof_to_dax_channels(uint32_t channels)
{
	switch (channels) {
	case 2:
	case 6 /* 5.1 */:
	case 8 /* 7.1 */:
		return channels;
	default:
		return DAX_CHANNLES_UNSUPPORTED;
	}
}

static int sof_to_dax_buffer_layout(enum sof_ipc_buffer_format sof_buf_fmt)
{
	switch (sof_buf_fmt) {
	case SOF_IPC_BUFFER_INTERLEAVED:
		return DAX_BUFFER_LAYOUT_INTERLEAVED;
	case SOF_IPC_BUFFER_NONINTERLEAVED:
		return DAX_BUFFER_LAYOUT_NONINTERLEAVED;
	default:
		return DAX_BUFFER_LAYOUT_UNSUPPORTED;
	}
}

void dax_buffer_release(struct processing_module *mod, struct dax_buffer *dax_buff)
{
	if (dax_buff->addr) {
		mod_free(mod, dax_buff->addr);
		dax_buff->addr = NULL;
	}
	dax_buff->size = 0;
	dax_buff->avail = 0;
	dax_buff->free = 0;
}

int dax_buffer_alloc(struct processing_module *mod,
		     struct dax_buffer *dax_buff, uint32_t bytes)
{
	dax_buffer_release(mod, dax_buff);
	dax_buff->addr = mod_balloc(mod, bytes);
	if (!dax_buff->addr)
		dax_buff->addr = mod_zalloc(mod, bytes);
	if (!dax_buff->addr)
		return -ENOMEM;

	dax_buff->size = bytes;
	dax_buff->avail = 0;
	dax_buff->free = bytes;
	return 0;
}

/* After reading from buffer */
static void dax_buffer_consume(struct dax_buffer *dax_buff, uint32_t bytes)
{
	uint8_t *buf = (uint8_t *)dax_buff->addr;
	uint32_t copy_bytes;

	bytes = MIN(bytes, dax_buff->avail);
	copy_bytes = dax_buff->avail - bytes;
	for (int i = 0; i < copy_bytes; i++)
		buf[i] = buf[bytes + i];
	dax_buff->avail = copy_bytes;
	dax_buff->free = dax_buff->size - dax_buff->avail;
}

/* After writing to buffer */
static void dax_buffer_produce(struct dax_buffer *dax_buff, uint32_t bytes)
{
	dax_buff->avail += bytes;
	dax_buff->avail = MIN(dax_buff->avail, dax_buff->size);
	dax_buff->free = dax_buff->size - dax_buff->avail;
}

static int get_next_param(struct comp_dev *dev, void *data, uint32_t data_size,
			      uint32_t *pos, struct module_param **param)
{
	const uint32_t header_size = sizeof(struct module_param);
	struct module_param *p = (struct module_param *)((uint8_t *)data + *pos);
	uint32_t remain = data_size - *pos;

	if (remain < header_size || p->size < header_size || p->size > remain ||
	    (p->size & 0x03) != 0) {
		comp_err(dev, "invalid param at pos %u, remain %u", *pos, remain);
		return -EINVAL;
	}

	*param = p;
	*pos += p->size;
	return 0;
}

static int dax_cache_config(struct processing_module *mod,
			    uint32_t id, void *value, uint32_t size)
{
	int ret = 0;
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct dax_cache_params *cache_params = &adapter_data->cache_params;
	struct dax_buffer new_tuning_buf = { 0 };
	struct dax_buffer old_tuning_buf = { 0 };
	k_spinlock_key_t key;
	int32_t tmp_val;

	switch (id) {
	case DAX_PARAM_ID_TUNING_FILE:
	{
		struct module_param *param;
		uint32_t pos = 0;

		/* The blob carries the tuning file as its first module_param record */
		ret = get_next_param(dev, value, size, &pos, &param);
		if (ret != 0)
			return ret;
		if (param->id != DAX_PARAM_ID_TUNING_FILE ||
		    param->size <= sizeof(struct module_param)) {
			comp_err(dev, "invalid tuning file param %#x, size %u",
				 param->id, param->size);
			return -EINVAL;
		}
		size = param->size - sizeof(struct module_param);

		ret = dax_buffer_alloc(mod, &new_tuning_buf, size);
		if (ret != 0) {
			comp_err(dev, "allocate %u bytes failed for tuning file, ret %d", size,
				 ret);
			break;
		}
		ret = memcpy_s(new_tuning_buf.addr, new_tuning_buf.free, param->data, size);
		if (ret != 0) {
			comp_err(dev, "copy tuning file failed, ret %d", ret);
			dax_buffer_release(mod, &new_tuning_buf);
			break;
		}
		key = k_spin_lock(&adapter_data->lock);
		old_tuning_buf = cache_params->tuning_file;
		cache_params->tuning_file = new_tuning_buf;
		k_spin_unlock(&adapter_data->lock, key);
		dax_buffer_release(mod, &old_tuning_buf);
		flag_process(adapter_data, DAX_TUNING_FILE_MASK, DAX_FLAG_SET);
		comp_info(dev, "allocated: tuning %p, size %u", new_tuning_buf.addr,
			  new_tuning_buf.size);
		break;
	}
	case DAX_PARAM_ID_ENABLE:
		tmp_val = *((int32_t *)value);
		tmp_val = !!tmp_val;
		if (cache_params->enable != tmp_val) {
			cache_params->enable = tmp_val;
			flag_process(adapter_data, DAX_ENABLE_MASK, DAX_FLAG_SET);
		}
		break;
	case DAX_PARAM_ID_ABSOLUTE_VOLUME:
		tmp_val = *((int32_t *)value);
		if (cache_params->volume != tmp_val) {
			cache_params->volume = tmp_val;
			flag_process(adapter_data, DAX_VOLUME_MASK, DAX_FLAG_SET);
		}
		break;
	case DAX_PARAM_ID_OUT_DEVICE:
		tmp_val = *((int32_t *)value);
		if (cache_params->out_device != tmp_val) {
			cache_params->out_device = tmp_val;
			flag_process(adapter_data, DAX_DEVICE_MASK, DAX_FLAG_SET);
		}
		break;
	case DAX_PARAM_ID_PROFILE:
		tmp_val = *((int32_t *)value);
		if (cache_params->profile != tmp_val) {
			cache_params->profile = tmp_val;
			flag_process(adapter_data, DAX_PROFILE_MASK, DAX_FLAG_SET);
		}
		break;
	case DAX_PARAM_ID_CP_ENABLE:
		tmp_val = *((int32_t *)value);
		tmp_val = !!tmp_val;
		if (cache_params->content_processing_enable != tmp_val) {
			cache_params->content_processing_enable = tmp_val;
			flag_process(adapter_data, DAX_CP_MASK, DAX_FLAG_SET);
		}
		break;
	case DAX_PARAM_ID_CTC_ENABLE:
		tmp_val = *((int32_t *)value);
		tmp_val = !!tmp_val;
		if (cache_params->ctc_enable != tmp_val) {
			cache_params->ctc_enable = tmp_val;
			flag_process(adapter_data, DAX_CTC_MASK, DAX_FLAG_SET);
		}
		break;
	default:
		comp_err(dev, "unsupported param %#x", id);
		ret = -EINVAL;
		break;
	}

	return ret;
}

/*
 * This function applies parameters to the DAX instance and only be
 * called from the sof_dax_process() thread.
 */
static int apply_blob_params(struct processing_module *mod, void *data, uint32_t data_size,
			     uint32_t depth)
{
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	struct module_param *param;
	uint32_t param_data_size;
	int ret;

	for (uint32_t pos = 0; pos < data_size;) {
		ret = get_next_param(dev, data, data_size, &pos, &param);
		if (ret != 0)
			return ret;

		param_data_size = param->size - sizeof(struct module_param);
		if (param_data_size == 0)
			continue;

		if (param->id == DAX_PARAM_ID_ENDPOINT) {
			/* Endpoint record: data[0] is the endpoint, followed by nested params */
			if (param_data_size < sizeof(int32_t)) {
				comp_err(dev, "invalid endpoint param size %u", param_data_size);
				return -EINVAL;
			}
			if (dax_ctx->endpoint != param->data[0])
				continue;

			if (depth >= 1) {
				comp_err(dev, "endpoint nesting exceeds");
				return -EINVAL;
			}

			ret = apply_blob_params(mod, &param->data[1],
						param_data_size - sizeof(int32_t), depth + 1);
			comp_info(dev, "switched to endpoint %d, ret %d", dax_ctx->endpoint, ret);
			continue;
		}

		ret = dax_set_param(param->id, param->data, param_data_size, dax_ctx);
		get_params_str(param->data, param_data_size, adapter_data->params_str,
			       sizeof(adapter_data->params_str));
		comp_info(dev, "dax_set_param: ret %d, id %#x, size %u, value %s",
			  ret, param->id, param_data_size >> 2, adapter_data->params_str);
	}

	return 0;
}

static bool is_enabled(struct processing_module *mod)
{
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;

	return dax_ctx->enable && dax_ctx->p_dax;
}

static int set_tuning_file(struct processing_module *mod)
{
	int ret = -EINVAL;
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct dax_cache_params *cache_params = &adapter_data->cache_params;
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	struct dax_buffer old_tuning_buf = {0};
	k_spinlock_key_t key;

	key = k_spin_lock(&adapter_data->lock);
	if (cache_params->tuning_file.addr && cache_params->tuning_file.size > 0) {
		old_tuning_buf = dax_ctx->tuning_file_buffer;
		dax_ctx->tuning_file_buffer = cache_params->tuning_file;
		cache_params->tuning_file = (struct dax_buffer){0};
		ret = 0;
	}
	k_spin_unlock(&adapter_data->lock, key);

	dax_buffer_release(mod, &old_tuning_buf);

	comp_info(dev, "apply tuning %p, ret %d", dax_ctx->tuning_file_buffer.addr, ret);
	return ret;
}

static int set_enable(struct processing_module *mod, int32_t enable)
{
	int ret;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	int32_t old_enable = dax_ctx->enable;

	dax_ctx->enable = enable;
	ret = dax_set_enable(enable, dax_ctx);
	if (ret)
		dax_ctx->enable = old_enable;
	comp_info(mod->dev, "set dax enable %d, ret %d", enable, ret);
	return ret;
}

static int set_volume(struct processing_module *mod, int32_t abs_volume)
{
	int ret;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	int32_t old_volume = dax_ctx->volume;

	dax_ctx->volume = abs_volume;
	ret = dax_set_volume(abs_volume, dax_ctx);
	if (ret)
		dax_ctx->volume = old_volume;
	comp_info(mod->dev, "set volume %d, ret %d", abs_volume, ret);
	return ret;
}

static int set_device(struct processing_module *mod, int32_t out_device)
{
	int ret;
	int tuning_device_ret = -EINVAL;
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	int32_t old_out_device = dax_ctx->out_device;
	uint32_t params_sz = 0;
	void *params;

	dax_ctx->out_device = out_device;
	ret = dax_set_device(out_device, dax_ctx);
	if (ret)
		dax_ctx->out_device = old_out_device;
	comp_info(dev, "set device %d, ret %d", out_device, ret);

	params = dax_find_params(DAX_PARAM_ID_TUNING_DEVICE, dax_ctx->tuning_device,
				 &params_sz, dax_ctx);
	if (params)
		tuning_device_ret = apply_blob_params(mod, params, params_sz, 0);
	comp_info(dev, "switched to tuning device %d, ret %d",
		  dax_ctx->tuning_device, tuning_device_ret);

	return ret;
}

static int set_crosstalk_cancellation_enable(struct processing_module *mod, int32_t enable)
{
	int ret;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	int32_t old_ctc_enable = dax_ctx->ctc_enable;

	dax_ctx->ctc_enable = enable;
	ret = dax_set_ctc_enable(enable, dax_ctx);
	if (ret)
		dax_ctx->ctc_enable = old_ctc_enable;
	comp_info(mod->dev, "set ctc enable %d, ret %d", enable, ret);
	return ret;
}

static int set_profile(struct processing_module *mod, int32_t profile_id)
{
	int ret = -EINVAL;
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	uint32_t params_sz = 0;
	void *params;

	params = dax_find_params(DAX_PARAM_ID_PROFILE, profile_id, &params_sz, dax_ctx);
	if (params)
		ret = apply_blob_params(mod, params, params_sz, 0);
	if (ret == 0)
		dax_ctx->profile = profile_id;
	comp_info(dev, "switched to profile %d, ret %d", profile_id, ret);
	return ret;
}

static int set_content_processing_enable(struct processing_module *mod, int32_t enable)
{
	int ret = -EINVAL;
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	uint32_t params_sz = 0;
	void *params;

	params = dax_find_params(DAX_PARAM_ID_CP_ENABLE, enable, &params_sz, dax_ctx);
	if (params)
		ret = apply_blob_params(mod, params, params_sz, 0);
	if (ret == 0)
		dax_ctx->content_processing_enable = enable;
	comp_info(dev, "set content processing enable %d, ret %d", enable, ret);
	return ret;
}

static void dax_apply_configs(struct processing_module *mod)
{
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct dax_cache_params *cache_params = &adapter_data->cache_params;

	if (flag_process(adapter_data, DAX_ENABLE_MASK, DAX_FLAG_READ_AND_CLEAR)) {
		set_enable(mod, cache_params->enable);
		if (is_enabled(mod)) {
			flag_process(adapter_data, DAX_DEVICE_MASK, DAX_FLAG_SET);
			flag_process(adapter_data, DAX_VOLUME_MASK, DAX_FLAG_SET);
		}
		return;
	}

	if (!is_enabled(mod))
		return;

	if (flag_process(adapter_data, DAX_TUNING_FILE_MASK, DAX_FLAG_READ_AND_CLEAR)) {
		set_tuning_file(mod);
		flag_process(adapter_data, DAX_DEVICE_MASK, DAX_FLAG_SET);
		flag_process(adapter_data, DAX_VOLUME_MASK, DAX_FLAG_SET);
	}

	if (flag_process(adapter_data, DAX_DEVICE_MASK, DAX_FLAG_READ_AND_CLEAR)) {
		set_device(mod, cache_params->out_device);
		flag_process(adapter_data, DAX_PROFILE_MASK, DAX_FLAG_SET);
		return;
	}
	if (flag_process(adapter_data, DAX_CTC_MASK, DAX_FLAG_READ_AND_CLEAR)) {
		set_crosstalk_cancellation_enable(mod, cache_params->ctc_enable);
		flag_process(adapter_data, DAX_PROFILE_MASK, DAX_FLAG_SET);
		return;
	}
	if (flag_process(adapter_data, DAX_PROFILE_MASK, DAX_FLAG_READ_AND_CLEAR)) {
		set_profile(mod, cache_params->profile);
		if (!cache_params->content_processing_enable)
			flag_process(adapter_data, DAX_CP_MASK, DAX_FLAG_SET);
		return;
	}
	if (flag_process(adapter_data, DAX_CP_MASK, DAX_FLAG_READ_AND_CLEAR)) {
		set_content_processing_enable(mod,
					      cache_params->content_processing_enable);
		return;
	}
	if (flag_process(adapter_data, DAX_VOLUME_MASK, DAX_FLAG_READ_AND_CLEAR))
		set_volume(mod, cache_params->volume);
}

static int sof_dax_reset(struct processing_module *mod)
{
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx;

	/* dax instance will be established on prepare(), and destroyed on reset() */
	if (adapter_data) {
		dax_ctx = &adapter_data->dax_ctx;
		if (flag_process(adapter_data, DAX_PROCESSING_MASK, DAX_FLAG_READ)) {
			flag_process(adapter_data, DAX_RESET_MASK, DAX_FLAG_SET);
		} else {
			dax_unregister_user(mod);
			dax_buffer_release(mod, &dax_ctx->input_buffer);
			dax_buffer_release(mod, &dax_ctx->output_buffer);
		}
	}

	return 0;
}

static int sof_dax_free(struct processing_module *mod)
{
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx;

	if (adapter_data) {
		dax_ctx = &adapter_data->dax_ctx;
		if (flag_process(adapter_data, DAX_PROCESSING_MASK, DAX_FLAG_READ)) {
			flag_process(adapter_data, DAX_FREE_MASK, DAX_FLAG_SET);
		} else {
			sof_dax_reset(mod);
			dax_buffer_release(mod, &dax_ctx->tuning_file_buffer);
			mod_data_blob_handler_free(mod, dax_ctx->blob_handler);
			dax_ctx->blob_handler = NULL;
			dax_buffer_release(mod, &adapter_data->cache_params.tuning_file);
			mod_free(mod, adapter_data);
			module_set_private_data(mod, NULL);
		}
	}
	return 0;
}

static void check_and_update_state(struct processing_module *mod)
{
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);

	if (!adapter_data)
		return;

	if (flag_process(adapter_data, DAX_FREE_MASK, DAX_FLAG_READ_AND_CLEAR))
		sof_dax_free(mod);
	else if (flag_process(adapter_data, DAX_RESET_MASK, DAX_FLAG_READ_AND_CLEAR))
		sof_dax_reset(mod);
}

static int sof_dax_init(struct processing_module *mod)
{
	struct comp_dev *dev = mod->dev;
	struct module_data *md = &mod->priv;
	struct dax_adapter_data *adapter_data;
	struct dax_cache_params *cache_params;
	struct sof_dax *dax_ctx;

	md->private = mod_zalloc(mod, sizeof(struct dax_adapter_data));
	if (!md->private) {
		comp_err(dev, "failed to allocate %u bytes for initialization",
			 sizeof(struct dax_adapter_data));
		return -ENOMEM;
	}

	adapter_data = module_get_private_data(mod);
	adapter_data->comp_id = dev->ipc_config.id;
	adapter_data->priority = DAX_USER_PRIORITY_DEFAULT;
	k_spinlock_init(&adapter_data->lock);
	dax_ctx = &adapter_data->dax_ctx;
	cache_params = &adapter_data->cache_params;

	cache_params->enable = 0;
	cache_params->profile = 0;
	cache_params->out_device = 0;
	cache_params->ctc_enable = 1;
	cache_params->content_processing_enable = 1;
	cache_params->volume = 1 << 23;

	dax_ctx->enable = cache_params->enable;
	dax_ctx->profile = cache_params->profile;
	dax_ctx->out_device = cache_params->out_device;
	dax_ctx->ctc_enable = cache_params->ctc_enable;
	dax_ctx->content_processing_enable = cache_params->content_processing_enable;
	dax_ctx->volume = cache_params->volume;
	dax_ctx->update_flags = 0;

	dax_ctx->blob_handler = mod_data_blob_handler_new(mod);
	if (!dax_ctx->blob_handler) {
		comp_err(dev, "create blob handler failed");
		mod_free(mod, adapter_data);
		module_set_private_data(mod, NULL);
		return -ENOMEM;
	}

	return 0;
}

static int check_media_format(struct processing_module *mod)
{
	int ret = 0;
	struct comp_dev *dev = mod->dev;
	struct comp_buffer *source = comp_dev_get_first_data_producer(dev);
	struct comp_buffer *sink = comp_dev_get_first_data_consumer(dev);
	const struct audio_stream *src_stream = &source->stream;
	const struct audio_stream *sink_stream = &sink->stream;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;

	if (audio_stream_get_frm_fmt(src_stream) != audio_stream_get_frm_fmt(sink_stream) ||
	    sof_to_dax_frame_fmt(audio_stream_get_frm_fmt(src_stream)) == DAX_FMT_UNSUPPORTED) {
		comp_err(dev, "unsupported format, source %d, sink %d",
			 audio_stream_get_frm_fmt(src_stream),
			 audio_stream_get_frm_fmt(sink_stream));
		ret = -EINVAL;
	}

	if (audio_stream_get_rate(src_stream) != audio_stream_get_rate(sink_stream) ||
	    sof_to_dax_sample_rate(audio_stream_get_rate(src_stream)) == DAX_RATE_UNSUPPORTED) {
		comp_err(dev, "unsupported sample rate, source %d, sink %d",
			 audio_stream_get_rate(src_stream), audio_stream_get_rate(sink_stream));
		ret = -EINVAL;
	}

	if (audio_stream_get_channels(sink_stream) != 2 ||
	    sof_to_dax_channels(audio_stream_get_channels(src_stream)) ==
				DAX_CHANNLES_UNSUPPORTED) {
		comp_err(dev, "unsupported number of channels, source %d, sink %d",
			 audio_stream_get_channels(src_stream),
			 audio_stream_get_channels(sink_stream));
		ret = -EINVAL;
	}

	if (audio_stream_get_buffer_fmt(src_stream) != audio_stream_get_buffer_fmt(sink_stream) ||
	    sof_to_dax_buffer_layout(audio_stream_get_buffer_fmt(src_stream)) ==
				     DAX_BUFFER_LAYOUT_UNSUPPORTED) {
		comp_err(dev, "unsupported buffer layout %d",
			 audio_stream_get_buffer_fmt(src_stream));
		ret = -EINVAL;
	}

	if (ret != 0)
		return ret;

	dax_ctx->input_media_format.data_format =
		sof_to_dax_frame_fmt(audio_stream_get_frm_fmt(src_stream));
	dax_ctx->input_media_format.sampling_rate =
		sof_to_dax_sample_rate(audio_stream_get_rate(src_stream));
	dax_ctx->input_media_format.num_channels =
		sof_to_dax_channels(audio_stream_get_channels(src_stream));
	dax_ctx->input_media_format.layout =
		sof_to_dax_buffer_layout(audio_stream_get_buffer_fmt(src_stream));
	dax_ctx->input_media_format.bytes_per_sample = audio_stream_sample_bytes(src_stream);

	dax_ctx->output_media_format.data_format =
		sof_to_dax_frame_fmt(audio_stream_get_frm_fmt(sink_stream));
	dax_ctx->output_media_format.sampling_rate =
		sof_to_dax_sample_rate(audio_stream_get_rate(sink_stream));
	dax_ctx->output_media_format.num_channels =
		sof_to_dax_channels(audio_stream_get_channels(sink_stream));
	dax_ctx->output_media_format.layout =
		sof_to_dax_buffer_layout(audio_stream_get_buffer_fmt(sink_stream));
	dax_ctx->output_media_format.bytes_per_sample = audio_stream_sample_bytes(sink_stream);

	comp_info(dev, "format %d, sample rate %d, channels %d, data format %d",
		  dax_ctx->input_media_format.data_format,
		  dax_ctx->input_media_format.sampling_rate,
		  dax_ctx->input_media_format.num_channels,
		  dax_ctx->input_media_format.data_format);
	return 0;
}

static int sof_dax_prepare(struct processing_module *mod, struct sof_source **sources,
			   int num_of_sources, struct sof_sink **sinks, int num_of_sinks)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	uint32_t ibs, obs;

	if (num_of_sources != 1 || num_of_sinks != 1) {
		comp_err(dev, "unsupported number of buffers, in %d, out %d",
			 num_of_sources, num_of_sinks);
		return -EINVAL;
	}

	ret = check_media_format(mod);
	if (ret != 0)
		return ret;

	dax_ctx->sof_period_bytes = dev->frames *
		dax_ctx->output_media_format.num_channels *
		dax_ctx->output_media_format.bytes_per_sample;
	dax_ctx->period_bytes = dax_query_period_frames(dax_ctx) *
		dax_ctx->output_media_format.num_channels *
		dax_ctx->output_media_format.bytes_per_sample;
	dax_ctx->period_us = 1000000 * dax_ctx->period_bytes /
		(dax_ctx->output_media_format.bytes_per_sample *
		 dax_ctx->output_media_format.num_channels *
		 dax_ctx->output_media_format.sampling_rate);

	ibs = (dax_query_period_frames(dax_ctx) + dev->frames) *
		dax_ctx->input_media_format.num_channels *
		dax_ctx->input_media_format.bytes_per_sample;
	obs = dax_ctx->period_bytes + dax_ctx->sof_period_bytes;
	if (dax_buffer_alloc(mod, &dax_ctx->input_buffer, ibs) != 0) {
		comp_err(dev, "allocate %u bytes failed for input", ibs);
		ret = -ENOMEM;
		goto err;
	}
	if (dax_buffer_alloc(mod, &dax_ctx->output_buffer, obs) != 0) {
		comp_err(dev, "allocate %u bytes failed for output", obs);
		ret = -ENOMEM;
		goto err;
	}
	memset(dax_ctx->output_buffer.addr, 0, dax_ctx->output_buffer.size);
	dax_buffer_produce(&dax_ctx->output_buffer, dax_ctx->output_buffer.size);
	comp_info(dev, "allocated: ibs %u, obs %u", ibs, obs);

	dax_register_user(mod);
	dax_check_and_update_instance(mod);

	return 0;

err:
	dax_buffer_release(mod, &dax_ctx->input_buffer);
	dax_buffer_release(mod, &dax_ctx->output_buffer);
	return ret;
}

static int sof_dax_process(struct processing_module *mod, struct sof_source **sources,
			   int num_of_sources, struct sof_sink **sinks, int num_of_sinks)
{
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx;
	struct sof_source *source = sources[0];
	struct sof_sink *sink = sinks[0];
	uint8_t *buf, *bufstart, *bufend, *dax_buf;
	size_t bufsz;
	struct dax_buffer *dax_input_buffer;
	struct dax_buffer *dax_output_buffer;
	uint32_t consumed_bytes, processed_bytes, produced_bytes;
	int ret;

	if (!adapter_data) {
		comp_err(mod->dev, "invalid adapter data");
		return -EINVAL;
	}
	dax_ctx = &adapter_data->dax_ctx;
	dax_input_buffer = &dax_ctx->input_buffer;
	dax_output_buffer = &dax_ctx->output_buffer;
	flag_process(adapter_data, DAX_PROCESSING_MASK, DAX_FLAG_SET);

	/* source stream -> internal input buffer */
	consumed_bytes = MIN(source_get_data_available(source), dax_input_buffer->free);
	source_get_data(source, consumed_bytes, (void *)&buf, (void *)&bufstart, &bufsz);
	bufend = &bufstart[bufsz];
	dax_buf = (uint8_t *)(dax_input_buffer->addr);
	cir_buf_copy(buf, bufstart, bufend,
		     dax_buf + dax_input_buffer->avail,
		     dax_buf,
		     dax_buf + dax_input_buffer->size,
		     consumed_bytes);
	dax_buffer_produce(dax_input_buffer, consumed_bytes);
	source_release_data(source, consumed_bytes);

	/* ret equals to 0 mean a new creation or destruction of dax instance */
	ret = dax_check_and_update_instance(mod);
	if (ret == 0) {
		if (adapter_data->cache_params.enable && dax_ctx->p_dax /* A new creation */) {
			/* set DAX_ENABLE_MASK bit to trigger the fully update of kcontrol values */
			flag_process(adapter_data, DAX_ENABLE_MASK, DAX_FLAG_SET);
		} else if (!dax_ctx->p_dax /* A new destruction */) {
			set_enable(mod, 0);
			comp_info(mod->dev, "falling back to pass-through mode.");
		}
	}

	dax_apply_configs(mod);

	/* internal input buffer -> internal output buffer */
	processed_bytes = dax_process(dax_ctx);
	dax_buffer_consume(dax_input_buffer, processed_bytes);
	dax_buffer_produce(dax_output_buffer, processed_bytes);

	/* internal output buffer -> sink stream */
	produced_bytes = MIN(dax_output_buffer->avail, sink_get_free_size(sink));
	if (produced_bytes > 0) {
		sink_get_buffer(sink, produced_bytes, (void *)&buf, (void *)&bufstart, &bufsz);
		bufend = &bufstart[bufsz];
		dax_buf = (uint8_t *)(dax_output_buffer->addr);
		cir_buf_copy(dax_buf, dax_buf, dax_buf + dax_output_buffer->size,
			     buf, bufstart, bufend, produced_bytes);
		dax_buffer_consume(dax_output_buffer, produced_bytes);
		sink_commit_buffer(sink, produced_bytes);
	}
	flag_process(adapter_data, DAX_PROCESSING_MASK, DAX_FLAG_CLEAR);
	check_and_update_state(mod);

	return 0;
}

static int sof_dax_set_configuration(struct processing_module *mod, uint32_t config_id,
				     enum module_cfg_fragment_position pos,
				     uint32_t data_offset_size, const uint8_t *fragment,
				     size_t fragment_size,
				     uint8_t *response, size_t response_size)
{
	int ret;
	struct comp_dev *dev = mod->dev;
	struct dax_adapter_data *adapter_data = module_get_private_data(mod);
	struct sof_dax *dax_ctx = &adapter_data->dax_ctx;
	int32_t dax_param_id = 0;
	int32_t val;
	void *data = &val;
	size_t data_size = sizeof(val);

#if CONFIG_IPC_MAJOR_4
	const struct sof_ipc4_control_msg_payload *ctl = NULL;

	if (fragment_size == 0)
		return 0;

	switch (config_id) {
	case 0: /* IPC4_VOLUME */
		/* ipc4_peak_volume_config::target_volume */
		val = ((const int32_t *)fragment)[1];
		val = sat_int32(Q_SHIFT_RND((int64_t)val, 31, 23));
		dax_param_id = DAX_PARAM_ID_ABSOLUTE_VOLUME;
		break;
	case SOF_IPC4_SWITCH_CONTROL_PARAM_ID:
		ctl = (const struct sof_ipc4_control_msg_payload *)fragment;
		if (ctl->num_elems != 1)
			return -EINVAL;

		val = ctl->chanv[0].value;
		switch (ctl->id) {
		case DAX_SWITCH_ENABLE_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_ENABLE;
			break;
		case DAX_SWITCH_CP_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_CP_ENABLE;
			break;
		case DAX_SWITCH_CTC_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_CTC_ENABLE;
			break;
		default:
			comp_err(dev, "unknown switch control %d", ctl->id);
			return -EINVAL;
		}
		break;
	case SOF_IPC4_ENUM_CONTROL_PARAM_ID:
		ctl = (const struct sof_ipc4_control_msg_payload *)fragment;
		if (ctl->num_elems != 1)
			return -EINVAL;

		val = ctl->chanv[0].value;
		switch (ctl->id) {
		case DAX_ENUM_PROFILE_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_PROFILE;
			break;
		case DAX_ENUM_DEVICE_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_OUT_DEVICE;
			break;
		default:
			comp_err(dev, "unknown enum control %d", ctl->id);
			return -EINVAL;
		}
		break;
	case IPC4_DAX_MODULE_CFG_PARAM_BLOB:
		dax_param_id = DAX_PARAM_ID_TUNING_FILE;
		break;
	default:
		comp_err(dev, "unsupported config id %u", config_id);
		return -EINVAL;
	}
#else
	struct sof_ipc_ctrl_data *ctl = (struct sof_ipc_ctrl_data *)fragment;

	/*
	 * IPC3 SET_VALUE (volume/switch/enum) always arrives with fragment_size 0,
	 * only SET_DATA (binary) carries a payload size.
	 */
	switch (ctl->cmd) {
	case SOF_CTRL_CMD_VOLUME:
		if (ctl->num_elems < 1)
			return -EINVAL;

		/* Host linear volume is Q8.16, DAX expects Q8.23 */
		val = sat_int32(Q_SHIFT_LEFT((int64_t)ctl->chanv[0].value, 16, 23));
		dax_param_id = DAX_PARAM_ID_ABSOLUTE_VOLUME;
		break;
	case SOF_CTRL_CMD_SWITCH:
		if (ctl->num_elems != 1)
			return -EINVAL;

		val = ctl->chanv[0].value;
		switch (ctl->index) {
		case DAX_SWITCH_ENABLE_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_ENABLE;
			break;
		case DAX_SWITCH_CP_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_CP_ENABLE;
			break;
		case DAX_SWITCH_CTC_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_CTC_ENABLE;
			break;
		default:
			comp_err(dev, "unknown switch control %d", ctl->index);
			return -EINVAL;
		}
		break;
	case SOF_CTRL_CMD_ENUM:
		if (ctl->num_elems != 1)
			return -EINVAL;

		val = ctl->chanv[0].value;
		switch (ctl->index) {
		case DAX_ENUM_PROFILE_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_PROFILE;
			break;
		case DAX_ENUM_DEVICE_CONTROL_ID:
			dax_param_id = DAX_PARAM_ID_OUT_DEVICE;
			break;
		default:
			comp_err(dev, "unknown enum control %d", ctl->index);
			return -EINVAL;
		}
		break;
	case SOF_CTRL_CMD_BINARY:
		if (fragment_size == 0)
			return 0;
		dax_param_id = DAX_PARAM_ID_TUNING_FILE;
		break;
	default:
		comp_err(dev, "unsupported control cmd %d", ctl->cmd);
		return -EINVAL;
	}
#endif

	if (dax_param_id == DAX_PARAM_ID_TUNING_FILE) {
		ret = comp_data_blob_set(dax_ctx->blob_handler, pos,
					 data_offset_size, fragment, fragment_size);
		if (ret != 0)
			return ret;

		/* Non-final fragments are only accumulated, nothing to cache yet */
		if (pos != MODULE_CFG_FRAGMENT_LAST && pos != MODULE_CFG_FRAGMENT_SINGLE)
			return 0;

		data = comp_get_data_blob(dax_ctx->blob_handler, &data_size, NULL);
		if (!data || data_size == 0)
			return 0;
	}

	return dax_cache_config(mod, dax_param_id, data, (uint32_t)data_size);
}

static const struct module_interface dolby_dax_audio_processing_interface = {
	.init = sof_dax_init,
	.prepare = sof_dax_prepare,
	.process = sof_dax_process,
	.set_configuration = sof_dax_set_configuration,
	.reset = sof_dax_reset,
	.free = sof_dax_free,
};

#if CONFIG_COMP_DOLBY_DAX_AUDIO_PROCESSING_MODULE
/* modular: llext dynamic link */

#include <module/module/api_ver.h>
#include <module/module/llext.h>
#include <rimage/sof/user/manifest.h>

static const struct sof_man_module_manifest main_manifest __section(".module") __used = {
	.module = {
		.name = "DAX",
		.uuid = SOF_REG_UUID(dolby_dax_audio_processing),
		.entry_point = (uint32_t)(&dolby_dax_audio_processing_interface),
		.instance_max_count = DAX_MAX_INSTANCE,
		.type = {
			.load_type = SOF_MAN_MOD_TYPE_LLEXT,
			.domain_dp = 1,
		},
		.affinity_mask = 7,
	}
};

SOF_LLEXT_BUILDINFO;

#else

/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(dolby_dax_audio_processing_tr, SOF_UUID(dolby_dax_audio_processing_uuid),
	       LOG_LEVEL_INFO);
DECLARE_MODULE_ADAPTER(dolby_dax_audio_processing_interface, dolby_dax_audio_processing_uuid,
		       dolby_dax_audio_processing_tr);
SOF_MODULE_INIT(dolby_dax_audio_processing,
		sys_comp_module_dolby_dax_audio_processing_interface_init);

#endif
