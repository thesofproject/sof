// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Jyri Sarha <jyri.sarha@intel.com>

#include <sof/audio/module_adapter/module/generic.h>
#include <sof/sof.h>
#include <sof/lib/alloc.h>
#include <zephyr/llext/symbol.h>
#include <ipc/topology.h>
#include <ipc/control.h>
#include <sof/audio/component.h>
#include <sof/audio/data_blob.h>
#include <sof/lib/cold.h>
#include <sof/lib/mailbox.h>
#include <zephyr/sys/__assert.h>
#include <string.h>

LOG_MODULE_REGISTER(data_blob, CONFIG_SOF_LOG_LEVEL);

/** \brief Struct handler for large component configs */
struct comp_data_blob_handler {
	struct comp_dev *dev;	/**< audio component device */
	uint32_t data_size;	/**< size of component's data blob */
	uint32_t new_data_size;	/**< size of component's new data blob */
	void *data;		/**< pointer to data blob */
	void *data_new;		/**< pointer to new data blob */
	bool data_ready;	/**< set when data blob is fully received */
	uint32_t data_pos;	/**< indicates a data position in data
				  *  sending/receiving process
				  */
	uint32_t single_blob:1; /**< Allocate only one blob. Module can not
				  *  be active while reconfguring.
				  */
	void *(*alloc)(struct comp_data_blob_handler *, size_t);/**< allocator, maybe null */
	void (*free)(struct comp_data_blob_handler *, void *);	/**< deallocator, maybe null */

	/** validator for new data, maybe null */
	int (*validator)(struct comp_dev *dev, void *new_data, uint32_t new_data_size);
};

static void comp_free_data_blob(struct comp_data_blob_handler *blob_handler)
{
	__ASSERT_NO_MSG(blob_handler);

	/* data_new may hold a partially received blob even when no blob has
	 * been committed to data yet, so the two must be released independently.
	 */
	blob_handler->free(blob_handler, blob_handler->data);
	blob_handler->free(blob_handler, blob_handler->data_new);
	blob_handler->data = NULL;
	blob_handler->data_new = NULL;
	blob_handler->data_size = 0;
	blob_handler->new_data_size = 0;
	blob_handler->data_pos = 0;
	blob_handler->data_ready = false;
}

void comp_data_blob_set_validator(struct comp_data_blob_handler *blob_handler,
				  int (*validator)(struct comp_dev *dev, void *new_data,
						   uint32_t new_data_size))
{
	__ASSERT_NO_MSG(blob_handler);

	blob_handler->validator = validator;
}
EXPORT_SYMBOL(comp_data_blob_set_validator);

void *comp_get_data_blob(struct comp_data_blob_handler *blob_handler,
			 size_t *size, uint32_t *crc)
{
	__ASSERT_NO_MSG(blob_handler);

	LOG_DBG_COMP(blob_handler->dev, "comp_get_data_blob()");

	if (size)
		*size = 0;

	/* Function returns new data blob if available */
	if (comp_is_new_data_blob_available(blob_handler)) {
		LOG_DBG_COMP(blob_handler->dev, "new data available");

		/* Free "old" data blob and set data to data_new pointer */
		blob_handler->free(blob_handler, blob_handler->data);
		blob_handler->data = blob_handler->data_new;
		blob_handler->data_size = blob_handler->new_data_size;

		blob_handler->data_new = NULL;
		blob_handler->data_ready = false;
		blob_handler->new_data_size = 0;
		blob_handler->data_pos = 0;
	}

	/* If data is available we calculate crc32 when crc pointer is given */
	if (blob_handler->data) {
		if (crc)
			*crc = crc32(0, blob_handler->data,
				     blob_handler->data_size);
	} else {
		/* If blob_handler->data is equal to NULL and there is no new
		 * data blob it means that component hasn't got any config yet.
		 * Function returns NULL in that case.
		 */
		LOG_WRN_COMP(blob_handler->dev, "blob_handler->data is not set.");
	}

	if (size)
		*size = blob_handler->data_size;

	return blob_handler->data;
}
EXPORT_SYMBOL(comp_get_data_blob);

bool comp_is_new_data_blob_available(struct comp_data_blob_handler
					*blob_handler)
{
	__ASSERT_NO_MSG(blob_handler);

	LOG_DBG_COMP(blob_handler->dev, "entry");

	/* New data blob is available when new data blob is allocated (data_new
	 * is not NULL), and the component has received all required chunks of data
	 * (data_ready is set to TRUE)
	 */
	if (blob_handler->data_new && blob_handler->data_ready)
		return true;

	return false;
}
EXPORT_SYMBOL(comp_is_new_data_blob_available);

bool comp_is_current_data_blob_valid(struct comp_data_blob_handler
				     *blob_handler)
{
	return !!blob_handler->data;
}
EXPORT_SYMBOL(comp_is_current_data_blob_valid);

__cold int comp_init_data_blob(struct comp_data_blob_handler *blob_handler,
			       uint32_t size, const void *init_data)
{
	int ret;

	assert_can_be_cold();

	__ASSERT_NO_MSG(blob_handler);

	comp_free_data_blob(blob_handler);

	if (!size)
		return 0;

	/* Data blob allocation */
	blob_handler->data = blob_handler->alloc(blob_handler, size);
	if (!blob_handler->data) {
		LOG_ERR_COMP(blob_handler->dev, "model->data allocation failed");
		return -ENOMEM;
	}

	/* If init_data is given, data will be initialized with it. In other
	 * case, data will be set to zero.
	 */
	if (init_data) {
		ret = memcpy_s(blob_handler->data, size, init_data, size);
		__ASSERT_NO_MSG(!ret);
	} else {
		memset(blob_handler->data, 0, size);
	}

	blob_handler->data_new = NULL;
	blob_handler->data_size = size;
	blob_handler->new_data_size = 0;
	blob_handler->validator = NULL;

	return 0;
}
EXPORT_SYMBOL(comp_init_data_blob);

__cold int comp_data_blob_set(struct comp_data_blob_handler *blob_handler,
			      enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			      const uint8_t *fragment_in, size_t fragment_size)
{
#if CONFIG_IPC_MAJOR_3
	struct sof_ipc_ctrl_data *cdata	= (struct sof_ipc_ctrl_data *)fragment_in;
	const uint8_t *fragment = (const uint8_t *)cdata->data[0].data;
#elif CONFIG_IPC_MAJOR_4
	const uint8_t *fragment = fragment_in;
#endif
	int ret;

	assert_can_be_cold();

	if (!blob_handler)
		return -EINVAL;

#if CONFIG_IPC_MAJOR_3
	if (cdata->cmd != SOF_CTRL_CMD_BINARY) {
		LOG_ERR_COMP(blob_handler->dev, "illegal control command");
		return -EINVAL;
	}
#endif

	LOG_DBG_COMP(blob_handler->dev, "pos = %d, fragment size = %zu",
		 pos, fragment_size);

	/* Check that there is no work-in-progress previous request */
	if (blob_handler->data_new &&
	    (pos == MODULE_CFG_FRAGMENT_FIRST || pos == MODULE_CFG_FRAGMENT_SINGLE)) {
		LOG_ERR_COMP(blob_handler->dev, "busy with previous request");
		return -EBUSY;
	}

	/* In single blob mode the component can not be reconfigured if the component is active.
	 */
	if (blob_handler->single_blob && blob_handler->dev->state == COMP_STATE_ACTIVE) {
		LOG_ERR_COMP(blob_handler->dev, "on the fly updates forbidden in single blob mode");
		return -EBUSY;
	}

	/* in case when the current package is the first, we should allocate
	 * memory for whole model data
	 */
	if (pos == MODULE_CFG_FRAGMENT_FIRST || pos == MODULE_CFG_FRAGMENT_SINGLE) {
		/* in case when required model size is equal to zero we do not
		 * allocate memory and should just return 0.
		 *
		 * Set cmd with cdata->data->size equal to 0 is possible in
		 * following situation:
		 * 1. At first boot and topology parsing stage, the driver will
		 * read all initial values of DSP kcontrols via IPC. Driver send
		 * get_model() cmd to components. If we do not initialize
		 * component earlier driver will get "model" with size 0.
		 * 2. When resuming from runtime suspended, the driver will
		 * restore all pipelines and kcontrols, for the tlv binary
		 * kcontrols, it will call the set_model() with the cached value
		 * and size (0 if it is not updated by any actual end user
		 * sof-ctl settings) - basically driver will send set_model()
		 * command with size equal to 0.
		 */
		if (!fragment_size)
			return 0;

		if (blob_handler->single_blob) {
			if (data_offset_size != blob_handler->data_size) {
				blob_handler->free(blob_handler, blob_handler->data);
				blob_handler->data = NULL;
			} else {
				blob_handler->data_new = blob_handler->data;
				blob_handler->data = NULL;
			}
		}

		if (!blob_handler->data_new) {
			blob_handler->data_new = blob_handler->alloc(blob_handler, data_offset_size);
			if (!blob_handler->data_new) {
				LOG_ERR_COMP(blob_handler->dev, "blob_handler->data_new allocation failed.");
				return -ENOMEM;
			}
		}

		blob_handler->new_data_size = data_offset_size;
		blob_handler->data_ready = false;
		blob_handler->data_pos = 0;
	}

	/* return an error in case when we do not have allocated memory for model data */
	if (!blob_handler->data_new) {
		LOG_ERR_COMP(blob_handler->dev, "buffer not allocated");
		return -ENOMEM;
	}

	ret = memcpy_s((char *)blob_handler->data_new + blob_handler->data_pos,
		       blob_handler->new_data_size - blob_handler->data_pos,
		       fragment, fragment_size);
	if (ret) {
		LOG_ERR_COMP(blob_handler->dev, "failed to copy fragment");
		return ret;
	}

	blob_handler->data_pos += fragment_size;

	if (pos == MODULE_CFG_FRAGMENT_SINGLE || pos == MODULE_CFG_FRAGMENT_LAST) {
		LOG_DBG_COMP(blob_handler->dev, "final package received");
		if (blob_handler->validator) {
			LOG_DBG_COMP(blob_handler->dev, "validating new data...");
			ret = blob_handler->validator(blob_handler->dev, blob_handler->data_new,
						      blob_handler->new_data_size);
			if (ret < 0) {
				LOG_ERR_COMP(blob_handler->dev, "new data is invalid! discarding it...");
				blob_handler->free(blob_handler, blob_handler->data_new);
				blob_handler->data_new = NULL;
				return ret;
			}
		}

		/* If component state is READY we can omit old
		 * configuration immediately. When in playback/capture
		 * the new configuration presence is checked in copy().
		 */
		if (blob_handler->dev->state ==  COMP_STATE_READY) {
			blob_handler->free(blob_handler, blob_handler->data);
			blob_handler->data = NULL;
		}

		/* If there is no existing configuration the received
		 * can be set to current immediately. It will be
		 * applied in prepare() when streaming starts.
		 */
		if (!blob_handler->data) {
			blob_handler->data = blob_handler->data_new;
			blob_handler->data_size = blob_handler->new_data_size;

			blob_handler->data_new = NULL;

			/* The new configuration has been applied */
			blob_handler->data_ready = false;
			blob_handler->new_data_size = 0;
			blob_handler->data_pos = 0;
		} else {
			/* The new configuration is ready to be applied */
			blob_handler->data_ready = true;
		}
	}

	return 0;
}

__cold int ipc4_comp_data_blob_set(struct comp_data_blob_handler *blob_handler,
				   bool first_block,
				   bool last_block,
				   uint32_t data_offset,
				   const char *data)
{
	int ret;
	int valid_data_size;

	assert_can_be_cold();

	__ASSERT_NO_MSG(blob_handler);

	LOG_DBG_COMP(blob_handler->dev,
		 "data_offset = %d",
		 data_offset);

	/* Reject a new first_block mid-transfer: reusing stale data_new while
	 * overwriting new_data_size defeats the memcpy_s bound (heap overflow).
	 */
	if (blob_handler->data_new && first_block) {
		LOG_ERR_COMP(blob_handler->dev, "busy with previous request");
		return -EBUSY;
	}

	/* in case when the current package is the first, we should allocate
	 * memory for whole model data
	 */
	if (first_block) {
		if (!data_offset)
			return 0;

		if (blob_handler->single_blob) {
			if (data_offset != blob_handler->data_size) {
				blob_handler->free(blob_handler, blob_handler->data);
				blob_handler->data = NULL;
			} else {
				blob_handler->data_new = blob_handler->data;
				blob_handler->data = NULL;
			}
		}

		if (!blob_handler->data_new) {
			blob_handler->data_new =
				blob_handler->alloc(blob_handler, data_offset);

			if (!blob_handler->data_new) {
				LOG_ERR_COMP(blob_handler->dev,
					 "blob_handler allocation failed!");
				return -ENOMEM;
			}
		}

		blob_handler->new_data_size = data_offset;
		blob_handler->data_ready = false;
		blob_handler->data_pos = 0;

		valid_data_size = last_block ? data_offset : MAILBOX_DSPBOX_SIZE;

		ret = memcpy_s((char *)blob_handler->data_new,
			       blob_handler->new_data_size, data, valid_data_size);
		if (ret) {
			LOG_ERR_COMP(blob_handler->dev, "failed to copy fragment");
			blob_handler->free(blob_handler, blob_handler->data_new);
			blob_handler->data_new = NULL;
			blob_handler->new_data_size = 0;
			blob_handler->data_pos = 0;
			blob_handler->data_ready = false;
			return ret;
		}

		blob_handler->data_pos += valid_data_size;
	} else {
		/* return an error in case when we do not have allocated memory for
		 * model data
		 */
		if (!blob_handler->data_new) {
			LOG_ERR_COMP(blob_handler->dev,
				 "Buffer not allocated!");
			return -ENOMEM;
		}

		if (blob_handler->data_pos != data_offset) {
			LOG_ERR_COMP(blob_handler->dev,
				 "Wrong data offset received!");
			return -EINVAL;
		}

		valid_data_size = MAILBOX_DSPBOX_SIZE;

		if (last_block)
			valid_data_size = blob_handler->new_data_size - data_offset;

		ret = memcpy_s((char *)blob_handler->data_new + data_offset,
			       blob_handler->new_data_size - data_offset,
			       data, valid_data_size);
		if (ret) {
			LOG_ERR_COMP(blob_handler->dev, "failed to copy fragment");
			blob_handler->free(blob_handler, blob_handler->data_new);
			blob_handler->data_new = NULL;
			blob_handler->new_data_size = 0;
			blob_handler->data_pos = 0;
			blob_handler->data_ready = false;
			return ret;
		}

		blob_handler->data_pos += valid_data_size;
	}

	if (last_block) {
		LOG_DBG_COMP(blob_handler->dev,
			 "final package received");

		/* If component state is READY we can omit old
		 * configuration immediately. When in playback/capture
		 * the new configuration presence is checked in copy().
		 */
		if (blob_handler->dev->state ==  COMP_STATE_READY) {
			blob_handler->free(blob_handler, blob_handler->data);
			blob_handler->data = NULL;
		}

		/* If there is no existing configuration the received
		 * can be set to current immediately. It will be
		 * applied in prepare() when streaming starts.
		 */
		if (!blob_handler->data) {
			blob_handler->data = blob_handler->data_new;
			blob_handler->data_size = blob_handler->new_data_size;

			blob_handler->data_new = NULL;

			/* The new configuration has been applied */
			blob_handler->data_ready = false;
			blob_handler->new_data_size = 0;
			blob_handler->data_pos = 0;
		} else {
			/* The new configuration is ready to be applied */
			blob_handler->data_ready = true;
		}
	}

	return 0;
}
EXPORT_SYMBOL(comp_data_blob_set);

__cold int comp_data_blob_set_cmd(struct comp_data_blob_handler *blob_handler,
				  struct sof_ipc_ctrl_data *cdata)
{
	int ret = 0;

	assert_can_be_cold();

	__ASSERT_NO_MSG(blob_handler);

	LOG_DBG_COMP(blob_handler->dev, "msg_index = %d, num_elems = %d, remaining = %d ",
		 cdata->msg_index, cdata->num_elems,
		 cdata->elems_remaining);

	/* Check that there is no work-in-progress previous request */
	if (blob_handler->data_new && cdata->msg_index == 0) {
		LOG_ERR_COMP(blob_handler->dev, "busy with previous request");
		return -EBUSY;
	}

	/* In single blob mode the component can not be reconfigured if
	 * the component is active.
	 */
	if (blob_handler->single_blob &&
	    blob_handler->dev->state == COMP_STATE_ACTIVE) {
		LOG_ERR_COMP(blob_handler->dev, "on the fly updates forbidden in single blob mode");
		return -EBUSY;
	}

	/* in case when the current package is the first, we should allocate
	 * memory for whole model data
	 */
	if (!cdata->msg_index) {
		/* in case when required model size is equal to zero we do not
		 * allocate memory and should just return 0.
		 *
		 * Set cmd with cdata->data->size equal to 0 is possible in
		 * following situation:
		 * 1. At first boot and topology parsing stage, the driver will
		 * read all initial values of DSP kcontrols via IPC. Driver send
		 * get_model() cmd to components. If we do not initialize
		 * component earlier driver will get "model" with size 0.
		 * 2. When resuming from runtime suspended, the driver will
		 * restore all pipelines and kcontrols, for the tlv binary
		 * kcontrols, it will call the set_model() with the cached value
		 * and size (0 if it is not updated by any actual end user
		 * sof-ctl settings) - basically driver will send set_model()
		 * command with size equal to 0.
		 */
		if (!cdata->data->size)
			return 0;

		if (blob_handler->single_blob) {
			if (cdata->data->size != blob_handler->data_size) {
				blob_handler->free(blob_handler, blob_handler->data);
				blob_handler->data = NULL;
			} else {
				blob_handler->data_new = blob_handler->data;
				blob_handler->data = NULL;
			}
		}

		if (!blob_handler->data_new) {
			blob_handler->data_new =
				blob_handler->alloc(blob_handler, cdata->data->size);
			if (!blob_handler->data_new) {
				LOG_ERR_COMP(blob_handler->dev, "blob_handler->data_new allocation failed.");
				return -ENOMEM;
			}
		}

		blob_handler->new_data_size = cdata->data->size;
		blob_handler->data_ready = false;
		blob_handler->data_pos = 0;
	}

	/* return an error in case when we do not have allocated memory for
	 * model data
	 */
	if (!blob_handler->data_new) {
		LOG_ERR_COMP(blob_handler->dev, "buffer not allocated");
		return -ENOMEM;
	}

	ret = memcpy_s((char *)blob_handler->data_new + blob_handler->data_pos,
		       blob_handler->new_data_size - blob_handler->data_pos,
		       cdata->data->data, cdata->num_elems);
	if (ret) {
		LOG_ERR_COMP(blob_handler->dev, "memcpy_s failed with error %d", ret);
		blob_handler->free(blob_handler, blob_handler->data_new);
		blob_handler->data_new = NULL;
		blob_handler->new_data_size = 0;
		blob_handler->data_pos = 0;
		blob_handler->data_ready = false;
		return ret;
	}

	blob_handler->data_pos += cdata->num_elems;

	if (!cdata->elems_remaining) {
		LOG_DBG_COMP(blob_handler->dev, "final package received");

		if (blob_handler->validator) {
			LOG_DBG_COMP(blob_handler->dev, "validating new data blob");
			ret = blob_handler->validator(blob_handler->dev, blob_handler->data_new,
						      blob_handler->new_data_size);
			if (ret < 0) {
				LOG_ERR_COMP(blob_handler->dev, "new data blob invalid, discarding");
				blob_handler->free(blob_handler, blob_handler->data_new);
				blob_handler->data_new = NULL;
				return ret;
			}
		}

		/* If component state is READY we can omit old
		 * configuration immediately. When in playback/capture
		 * the new configuration presence is checked in copy().
		 */
		if (blob_handler->dev->state ==  COMP_STATE_READY) {
			blob_handler->free(blob_handler, blob_handler->data);
			blob_handler->data = NULL;
		}

		/* If there is no existing configuration the received
		 * can be set to current immediately. It will be
		 * applied in prepare() when streaming starts.
		 */
		if (!blob_handler->data) {
			blob_handler->data = blob_handler->data_new;
			blob_handler->data_size = blob_handler->new_data_size;

			blob_handler->data_new = NULL;

			/* The new configuration has been applied */
			blob_handler->data_ready = false;
			blob_handler->new_data_size = 0;
			blob_handler->data_pos = 0;
		} else {
			/* The new configuration is ready to be applied */
			blob_handler->data_ready = true;
		}
	}

	return 0;
}

__cold int comp_data_blob_get_cmd(struct comp_data_blob_handler *blob_handler,
				  struct sof_ipc_ctrl_data *cdata, int size)
{
	int ret = 0;

	assert_can_be_cold();

	__ASSERT_NO_MSG(blob_handler);

	if (cdata->cmd != SOF_CTRL_CMD_BINARY) {
		LOG_ERR_COMP(blob_handler->dev, "comp_data_blob_set_cmd(), illegal control command");
		return -EINVAL;
	}

	LOG_DBG_COMP(blob_handler->dev, "msg_index = %d, num_elems = %d, remaining = %d ",
		 cdata->msg_index, cdata->num_elems,
		 cdata->elems_remaining);

	/* Copy back to user space */
	if (blob_handler->data) {
		/* reset data_pos variable in case of copying first element */
		if (!cdata->msg_index) {
			blob_handler->data_pos = 0;
			LOG_DBG_COMP(blob_handler->dev, "model data_size = 0x%x",
				 blob_handler->data_size);
		}

		/* return an error in case of mismatch between num_elems and
		 * required size
		 */
		if (cdata->num_elems > size) {
			LOG_ERR_COMP(blob_handler->dev, "invalid cdata->num_elems %d",
				 cdata->num_elems);
			return -EINVAL;
		}

		/* Bound data_pos against data_size: host-controlled num_elems
		 * advances it per fragment and could leak adjacent heap.
		 */
		if (blob_handler->data_pos >= blob_handler->data_size ||
		    cdata->num_elems > blob_handler->data_size - blob_handler->data_pos) {
			LOG_ERR_COMP(blob_handler->dev,
				 "out of bounds read: pos %u elems %u size %u",
				 blob_handler->data_pos, cdata->num_elems,
				 blob_handler->data_size);
			return -EINVAL;
		}

		/* copy required size of data */
		ret = memcpy_s(cdata->data->data, size,
			       (char *)blob_handler->data + blob_handler->data_pos,
			       cdata->num_elems);
		__ASSERT_NO_MSG(!ret);

		cdata->data->abi = SOF_ABI_VERSION;
		cdata->data->size = blob_handler->data_size;
		blob_handler->data_pos += cdata->num_elems;
	} else {
		LOG_WRN_COMP(blob_handler->dev, "model->data not allocated yet.");
		cdata->data->abi = SOF_ABI_VERSION;
		cdata->data->size = 0;
	}

	return ret;
}
EXPORT_SYMBOL(comp_data_blob_get_cmd);

__cold static void *default_alloc(struct comp_data_blob_handler *handler, size_t size)
{
	assert_can_be_cold();

	if (handler->dev->mod)
		return sof_ctx_alloc(handler->dev->mod->priv.resources.alloc,
				     SOF_MEM_FLAG_USER | SOF_MEM_FLAG_LARGE_BUFFER, size, 0);
	return sof_heap_alloc(sof_sys_user_heap_get(),
			      SOF_MEM_FLAG_USER | SOF_MEM_FLAG_LARGE_BUFFER, size, 0);
}

static void default_free(struct comp_data_blob_handler *handler, void *buf)
{
	if (handler->dev->mod)
		sof_ctx_free(handler->dev->mod->priv.resources.alloc, buf);
	else
		sof_heap_free(sof_sys_user_heap_get(), buf);
}

__cold struct comp_data_blob_handler *
comp_data_blob_handler_new_ext(struct comp_dev *dev, bool single_blob,
			       void *(*alloc)(struct comp_data_blob_handler *, size_t),
			       void (*free)(struct comp_data_blob_handler *, void *))
{
	struct comp_data_blob_handler *handler;

	assert_can_be_cold();

	LOG_DBG_COMP(dev, "entry");

	if (dev->mod)
		handler = sof_ctx_alloc(dev->mod->priv.resources.alloc, 0,
					sizeof(struct comp_data_blob_handler), 0);
	else
		handler = sof_heap_alloc(sof_sys_user_heap_get(), SOF_MEM_FLAG_USER,
					 sizeof(struct comp_data_blob_handler), 0);

	if (handler) {
		memset(handler, 0, sizeof(*handler));
		handler->dev = dev;
		handler->single_blob = single_blob;
		handler->alloc = alloc ? alloc : default_alloc;
		handler->free = free ? free : default_free;
	}

	return handler;
}
EXPORT_SYMBOL(comp_data_blob_handler_new_ext);

__cold void comp_data_blob_handler_free(struct comp_data_blob_handler *blob_handler)
{
	assert_can_be_cold();

	if (!blob_handler)
		return;

	comp_free_data_blob(blob_handler);

	if (blob_handler->dev->mod)
		sof_ctx_free(blob_handler->dev->mod->priv.resources.alloc, blob_handler);
	else
		sof_heap_free(sof_sys_user_heap_get(), blob_handler);
}
EXPORT_SYMBOL(comp_data_blob_handler_free);
