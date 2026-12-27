/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2020 - 2023 Intel Corporation. All rights reserved.
 *
 *
 * \file generic.h
 * \brief Generic Module API header file
 * \author Marcin Rajwa <marcin.rajwa@linux.intel.com>
 * \author Adrian Warecki <adrian.warecki@intel.com>
 *
 */

#ifndef __SOF_AUDIO_MODULE_GENERIC__
#define __SOF_AUDIO_MODULE_GENERIC__

#include <zephyr/kernel.h>
#include <zephyr/sys/mutex.h>
#include <sof/objpool.h>
#include <sof/ut.h>
#include <sof/audio/component.h>
#include <sof/audio/sink_api.h>
#include <sof/audio/source_api.h>
#include <sof/ipc/msg.h>
#include "module_interface.h"

#include <sof/compiler_attributes.h>

#if CONFIG_IPC_MAJOR_4
#define IPC_MOD_CMD(v)
#elif CONFIG_IPC_MAJOR_3
#define IPC_MOD_CMD(v) .cmd = v,
#endif

/*
 * \brief Macro to declare a module adapter component.
 * \param adapter - name of the module.
 * \param uuid - UUID of the module.
 * \param tr - unused legacy trace context parameter.
 *
 * This macro declares a module component with the specified name and UUID, and
 * struct module_interface operations.
 */
#define DECLARE_MODULE_ADAPTER(adapter, uuid, tr) \
static const struct comp_driver comp_##adapter##_module = { \
	.type = SOF_COMP_MODULE_ADAPTER, \
	.uid = SOF_RT_UUID(uuid), \
	.ops = { \
		.create = module_adapter_new, \
		.prepare = module_adapter_prepare, \
		.params = module_adapter_params, \
		.copy = module_adapter_copy, \
		IPC_MOD_CMD(module_adapter_cmd) \
		.trigger = module_adapter_trigger, \
		.reset = module_adapter_reset, \
		.free = module_adapter_free, \
		.set_large_config = module_set_large_config,\
		.get_large_config = module_get_large_config,\
		.get_attribute = module_adapter_get_attribute,\
		.set_attribute = module_adapter_set_attribute,\
		.bind = module_adapter_bind,\
		.unbind = module_adapter_unbind,\
		.get_total_data_processed = module_adapter_get_total_data_processed,\
		.dai_get_hw_params = module_adapter_get_hw_params,\
		.position = module_adapter_position,\
		.dai_ts_config = module_adapter_ts_config_op,\
		.dai_ts_start = module_adapter_ts_start_op,\
		.dai_ts_stop = module_adapter_ts_stop_op,\
		.dai_ts_get = module_adapter_ts_get_op,\
	}, \
	.adapter_ops = &(adapter), \
}; \
\
static struct comp_driver_info comp_module_##adapter##_info = { \
	.drv = &comp_##adapter##_module, \
}; \
\
UT_STATIC void sys_comp_module_##adapter##_init(void) \
{ \
	comp_register(&comp_module_##adapter##_info); \
} \
\
DECLARE_MODULE(sys_comp_module_##adapter##_init)

/**
 * \enum module_state
 * \brief Module-specific states
 */
enum module_state {
	MODULE_DISABLED,	/**< Module isn't initialized yet or has been freed.*/
	MODULE_INITIALIZED,	/**< Module initialized or reset. */
	MODULE_IDLE,		/**< Module is idle now. */
	MODULE_PROCESSING,	/**< Module is processing samples now. */
};

/**
 * \struct module_param
 * \brief Module TLV parameters container - used for both config types.
 * For example if one want to set the sample_rate to 16 [kHz] and this
 * parameter was assigned to id 0x01, its max size is four bytes then the
 * configuration filed should look like this (note little-endian format):
 * 0x01 0x00 0x00 0x00, 0x0C 0x00 0x00 0x00, 0x10 0x00 0x00 0x00.
 */
struct module_param {
	/**
	 * Specifies the unique id of a parameter. For example the parameter
	 * sample_rate may have an id of 0x01.
	 */
	uint32_t id;
	uint32_t size;		/**< The size of whole parameter - id + size + data */
	int32_t data[];		/**< A pointer to memory where config is stored.*/
};

/**
 * \struct module_resources
 * \brief module resources block - used for module allocation records
 * The allocations are recorded so that they can be automatically freed
 * when the module unloads.
 */
struct module_resources {
	struct objpool_head objpool;
	size_t heap_usage;
	size_t heap_high_water_mark;
	struct mod_alloc_ctx *alloc;
	bool interim;	/* the pipeline is complete, the region only has its interim heap */
};

enum mod_resource_type {
	MOD_RES_UNINITIALIZED = 0,
	MOD_RES_HEAP,
	MOD_RES_BLOB_HANDLER,
	MOD_RES_FAST_GET,
};

/**
 * \struct module_resource
 * \brief module memory container - used for every memory allocated by module
 */
struct module_resource {
	union {
		void *ptr; /**< Pointer to heap allocated memory */
		struct comp_data_blob_handler *bhp; /**< Blob handler ptr */
		const void *sram_ptr; /**< SRAM ptr from fast_get() */
	};
	size_t size; /**< Size of allocated heap memory, 0 if not from heap */
	enum mod_resource_type type; /**< Resource type */
};

/**
 * \struct module_processing_data
 * \brief Processing data shared between particular module & module_adapter
 */
struct module_processing_data {
	uint32_t in_buff_size; /**< Specifies the size of module input buffer. */
	uint32_t out_buff_size; /**< Specifies the size of module output buffer.*/
	uint32_t avail; /**< Specifies how much data is available for module to process.*/
	uint32_t produced; /**< Specifies how much data the module produced in its last task.*/
	uint32_t consumed; /**< Specified how much data the module consumed in its last task */
	uint32_t init_done; /**< Specifies if the module initialization is finished */
	bool eos_reached; /**< End of stream processing is reached */
	bool eos_notification_sent; /**< EOS notification is sent to host */
	void *in_buff; /**< A pointer to module input buffer. */
	void *out_buff; /**< A pointer to module output buffer. */
};

/*
 * Definition used to extend structure definitions to include fields for exclusive use by SOF.
 * This is a temporary solution used until work on separating a common interface for loadable
 * modules is completed.
 */
#define SOF_MODULE_API_PRIVATE

#include <module/module/base.h>

/*****************************************************************************/
/* Module generic interfaces						     */
/*****************************************************************************/
int module_load_config(struct comp_dev *dev, const void *cfg, size_t size);
int module_init(struct processing_module *mod);
/**
 * @brief Allocate aligned stream buffer memory for a processing module.
 *
 * Allocates buffer memory via the module's allocation context using
 * #SOF_MEM_FLAG_USER and #SOF_MEM_FLAG_LARGE_BUFFER. Tracked in module
 * resources and automatically freed on module teardown.
 *
 * @param mod Pointer to processing module.
 * @param size Buffer size in bytes.
 * @param alignment Required alignment in bytes.
 * @return Pointer to allocated buffer, or NULL on failure.
 */
#if defined(__ZEPHYR__) && defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)
void *mod_balloc_align(struct processing_module *mod, size_t size, size_t alignment);
/*
 * The module resource functions run the implementation in kernel code, and in
 * user mode for the modules of the calling thread, see mod_res_user() in
 * generic.c.
 */
void *z_impl_mod_balloc_align(struct processing_module *mod, size_t size, size_t alignment);
#else
void *z_impl_mod_balloc_align(struct processing_module *mod, size_t size, size_t alignment);
#define mod_balloc_align z_impl_mod_balloc_align
#endif

/**
 * @brief Initialize module resource management locks and containers.
 * @param mod Pointer to processing module.
 */
void mod_resource_init(struct processing_module *mod);

/**
 * @brief Whether the DP thread of a module releases the module resources.
 *
 * With CONFIG_SOF_USERSPACE_APPLICATION, a DP module runs in its own user
 * thread, which frees the module resources when the module is deleted, see
 * module_free(). The IPC thread then does not free them.
 *
 * Decided from state that the DP thread can not write, not from the
 * processing domain in module memory: in kernel mode from the kernel task
 * record, which goes with the task, so check before the task is freed, and
 * in the LL and IPC user threads from their list of LL modules.
 *
 * @param mod Pointer to processing module.
 */
#if CONFIG_SOF_USERSPACE_APPLICATION
bool module_is_user_dp(const struct processing_module *mod);
#else
static inline bool module_is_user_dp(const struct processing_module *mod)
{
	return false;
}
#endif

#if CONFIG_SOF_USERSPACE_LL
/**
 * @brief Let the LL and IPC user threads use the resources of an LL module.
 *
 * In user mode only, for a module whose memory and resource pool are in LL
 * memory. The module resource functions then run in user mode for @p mod,
 * see mod_res_user() in generic.c, and use the system calls for any other
 * module.
 *
 * @param mod Pointer to processing module.
 * @return 0 on success or a negative error code.
 */
int mod_res_user_add(struct processing_module *mod);

/**
 * @brief Undo mod_res_user_add(), before the module memory is freed.
 * @param mod Pointer to processing module.
 */
void mod_res_user_remove(struct processing_module *mod);
#else
static inline int mod_res_user_add(struct processing_module *mod)
{
	return 0;
}

static inline void mod_res_user_remove(struct processing_module *mod) {}
#endif

/**
 * @brief Query module memory heap boundary and size.
 * @param mod Pointer to processing module.
 * @param size Pointer to receive heap size in bytes.
 * @param start Pointer to receive heap start address.
 */
void mod_heap_info(struct processing_module *mod, size_t *size, uintptr_t *start);

/**
 * @brief Allocate memory for a module with explicit flags and alignment.
 *
 * Allocates memory from the module's allocation context (mod_alloc_ctx).
 * Automatically registered in module resources and released on module removal.
 *
 * @param mod Pointer to processing module.
 * @param flags Memory allocation flags (SOF_MEM_FLAG_...).
 * @param size Size in bytes to allocate.
 * @param alignment Required alignment in bytes.
 * @return Pointer to allocated memory, or NULL on failure.
 */
#if defined(__ZEPHYR__) && defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)
void *mod_alloc_ext(struct processing_module *mod, uint32_t flags, size_t size,
		    size_t alignment);
/**
 * @brief Free a memory block previously allocated for a module.
 * @param mod Pointer to processing module.
 * @param ptr Pointer to memory to free.
 * @return 0 on success, negative error code on failure.
 */
int mod_free(struct processing_module *mod, const void *ptr);

/**
 * @brief Free all heap resources currently tracked for a module.
 * @param mod Pointer to processing module.
 */
void mod_free_all(struct processing_module *mod);

void *z_impl_mod_alloc_ext(struct processing_module *mod, uint32_t flags, size_t size,
			   size_t alignment);
int z_impl_mod_free(struct processing_module *mod, const void *ptr);
void z_impl_mod_free_all(struct processing_module *mod);
#else
void *z_impl_mod_alloc_ext(struct processing_module *mod, uint32_t flags, size_t size,
			   size_t alignment);
int z_impl_mod_free(struct processing_module *mod, const void *ptr);
void z_impl_mod_free_all(struct processing_module *mod);
#define mod_alloc_ext z_impl_mod_alloc_ext
#define mod_free z_impl_mod_free
#define mod_free_all z_impl_mod_free_all
#endif

/**
 * @brief Allocate aligned memory block for module with user privileges.
 * @param mod Pointer to processing module.
 * @param size Size in bytes.
 * @param alignment Alignment in bytes.
 * @return Pointer to allocated memory, or NULL on failure.
 *
 * The allocated memory is automatically freed when the module is unloaded.
 */
static inline void *mod_alloc_align(struct processing_module *mod, size_t size, size_t alignment)
{
	return mod_alloc_ext(mod, SOF_MEM_FLAG_USER, size, alignment);
}

/**
 * @brief Allocate stream buffer memory for module with natural alignment.
 * @param mod Pointer to processing module.
 * @param size Size in bytes.
 * @return Pointer to allocated buffer, or NULL on failure.
 */
static inline void *mod_balloc(struct processing_module *mod, size_t size)
{
	return mod_balloc_align(mod, size, 0);
}

/**
 * @brief Allocate memory block for module with default natural alignment.
 * @param mod Pointer to processing module.
 * @param size Size in bytes.
 * @return Pointer to allocated memory, or NULL on failure.
 */
static inline void *mod_alloc(struct processing_module *mod, size_t size)
{
	return mod_alloc_align(mod, size, 0);
}

/**
 * @brief Allocate zero-initialized memory block for module.
 * @param mod Pointer to processing module.
 * @param size Size in bytes.
 * @return Pointer to zero-initialized allocated memory, or NULL on failure.
 */
static inline void *mod_zalloc(struct processing_module *mod, size_t size)
{
	void *ret = mod_alloc(mod, size);

	if (ret)
		memset(ret, 0, size);

	return ret;
}

/**
 * \brief Initialize a new IPC message using the module allocator.
 * @param mod Module to allocate from
 * @param header Message header metadata
 * @param extension Message header extension metadata
 * @param size Message data size in bytes.
 * @return New IPC message.
 */
static inline struct ipc_msg *mod_ipc_msg_w_ext_init(struct processing_module *mod,
						     uint32_t header,
						     uint32_t extension,
						     uint32_t size)
{
	struct ipc_msg *msg;

	/* msg->list is linked into ipc->msg_list and handled cross-core: must be uncached */
	msg = mod_alloc_ext(mod, SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT, sizeof(*msg), 0);
	if (!msg)
		return NULL;

	memset(msg, 0, sizeof(*msg));

	if (size) {
		msg->tx_data = mod_alloc_ext(mod, SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT,
					     size, 0);
		if (!msg->tx_data) {
			mod_free(mod, msg);
			return NULL;
		}
		memset(msg->tx_data, 0, size);
	}

	msg->header = header;
	msg->extension = extension;
	msg->tx_size = size;
	list_init(&msg->list);

	return msg;
}

static inline struct ipc_msg *mod_ipc_msg_init(struct processing_module *mod,
					       uint32_t header, uint32_t size)
{
	return mod_ipc_msg_w_ext_init(mod, header, 0, size);
}

/**
 * \brief Free an IPC message allocated with mod_ipc_msg_init() or
 *        mod_ipc_msg_w_ext_init().
 * @param mod Module that owns the message.
 * @param msg Message to free (may be NULL).
 */
static inline void mod_ipc_msg_free(struct processing_module *mod,
				    struct ipc_msg *msg)
{
	if (!msg)
		return;

	ipc_msg_list_remove(msg);

	mod_free(mod, msg->tx_data);
	mod_free(mod, msg);
}

#if CONFIG_COMP_BLOB
#if defined(__ZEPHYR__) && defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)
/**
 * \brief Module-managed wrapper for comp_data_blob_handler_new_ext().
 */
struct comp_data_blob_handler *mod_data_blob_handler_new(struct processing_module *mod);
/**
 * \brief Module-managed wrapper for comp_data_blob_set().
 *
 * Note, that only one data blob per module is allowed.
 */
int mod_data_blob_set(struct processing_module *mod,
		      enum module_cfg_fragment_position pos, uint32_t data_offset_size,
		      const uint8_t *fragment, size_t fragment_size);

struct comp_data_blob_handler *z_impl_mod_data_blob_handler_new(struct processing_module *mod);
int z_impl_mod_data_blob_set(struct processing_module *mod,
			     enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			     const uint8_t *fragment, size_t fragment_size);
#else
struct comp_data_blob_handler *z_impl_mod_data_blob_handler_new(struct processing_module *mod);
int z_impl_mod_data_blob_set(struct processing_module *mod,
			     enum module_cfg_fragment_position pos, uint32_t data_offset_size,
			     const uint8_t *fragment, size_t fragment_size);
#define mod_data_blob_handler_new z_impl_mod_data_blob_handler_new
#define mod_data_blob_set z_impl_mod_data_blob_set
#endif
void mod_data_blob_handler_free(struct processing_module *mod, struct comp_data_blob_handler *dbh);
#endif
#if CONFIG_FAST_GET
#if defined(__ZEPHYR__) && defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)
const void *mod_fast_get(struct processing_module *mod, const void * const dram_ptr,
			 size_t size);
const void *z_impl_mod_fast_get(struct processing_module *mod, const void * const dram_ptr,
				size_t size);
#else
const void *z_impl_mod_fast_get(struct processing_module *mod, const void * const dram_ptr,
				size_t size);
#define mod_fast_get z_impl_mod_fast_get
#endif
void mod_fast_put(struct processing_module *mod, const void *sram_ptr);
#endif
int module_prepare(struct processing_module *mod,
		   struct sof_source **sources, int num_of_sources,
		   struct sof_sink **sinks, int num_of_sinks);

static inline
bool generic_module_is_ready_to_process(struct processing_module *mod,
					struct sof_source **sources,
					int num_of_sources,
					struct sof_sink **sinks,
					int num_of_sinks)
{
	int i;

	if (!num_of_sources && !num_of_sinks)
		return false;

	for (i = 0; i < num_of_sources; i++)
		if (source_get_data_available(sources[i]) < source_get_min_available(sources[i]))
			return false;

	for (i = 0; i < num_of_sinks; i++)
		if (sink_get_free_size(sinks[i]) < sink_get_min_free_space(sinks[i]))
			return false;

	return true;
}

static inline
bool module_is_ready_to_process(struct processing_module *mod,
				struct sof_source **sources,
				int num_of_sources,
				struct sof_sink **sinks,
				int num_of_sinks)
{
	const struct module_interface *const ops = mod->dev->drv->adapter_ops;

	/* LL module has to be always ready for processing */
	if (mod->dev->ipc_config.proc_domain == COMP_PROCESSING_DOMAIN_LL)
		return true;

	if (ops->is_ready_to_process)
		return ops->is_ready_to_process(mod, sources, num_of_sources, sinks, num_of_sinks);
	/* default action - the module is ready if there's enough data for processing and enough
	 * space to store result. IBS/OBS as declared in init_instance
	 */
	return generic_module_is_ready_to_process(mod, sources, num_of_sources, sinks,
						  num_of_sinks);
}

int module_process_sink_src(struct processing_module *mod,
			    struct sof_source **sources, int num_of_sources,
			    struct sof_sink **sinks, int num_of_sinks);
int module_reset(struct processing_module *mod);
int module_free(struct processing_module *mod);
int module_set_configuration(struct processing_module *mod,
			     uint32_t config_id,
			     enum module_cfg_fragment_position pos, size_t data_offset_size,
			     const uint8_t *fragment, size_t fragment_size, uint8_t *response,
			     size_t response_size);
int module_bind(struct processing_module *mod, const struct bind_info *bind_data);
int module_unbind(struct processing_module *mod, const struct bind_info *unbind_data);

/*
 * The module operations above for system code, with the component that the
 * caller holds instead of mod->dev: for a DP module in
 * CONFIG_SOF_USERSPACE_APPLICATION builds the module is in memory that the
 * module's domain can write, so mod->dev may not lead to its component.
 */
int comp_module_init(struct comp_dev *dev);
int comp_module_prepare(struct comp_dev *dev,
			struct sof_source **sources, int num_of_sources,
			struct sof_sink **sinks, int num_of_sinks);
int comp_module_reset(struct comp_dev *dev);
int comp_module_free(struct comp_dev *dev);
int comp_module_bind(struct comp_dev *dev, const struct bind_info *bind_data);
int comp_module_unbind(struct comp_dev *dev, const struct bind_info *unbind_data);

struct comp_dev *module_adapter_new(const struct comp_driver *drv,
				    const struct comp_ipc_config *config, const void *spec);
struct userspace_context;
struct comp_dev *module_adapter_new_ext(const struct comp_driver *drv,
					const struct comp_ipc_config *config, const void *spec,
					void *mod_priv, struct userspace_context *user_ctx);
int module_adapter_prepare(struct comp_dev *dev);
int module_adapter_params(struct comp_dev *dev, struct sof_ipc_stream_params *params);
int module_adapter_copy(struct comp_dev *dev);
int module_adapter_cmd(struct comp_dev *dev, int cmd, void *data, int max_data_size);
int module_adapter_trigger(struct comp_dev *dev, int cmd);
void module_adapter_free(struct comp_dev *dev);
int module_adapter_reset(struct comp_dev *dev);

size_t module_adapter_heap_usage(struct processing_module *mod, size_t *hwm);

#if CONFIG_IPC_MAJOR_3
static inline
int module_adapter_get_attribute(struct comp_dev *dev, uint32_t type, void *value)
{
	return -EINVAL;
}

static inline
int module_adapter_set_attribute(struct comp_dev *dev, uint32_t type, void *value)
{
	return -EINVAL;
}

static inline
int module_set_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
			    bool last_block, uint32_t data_offset, const char *data)
{
	return 0;
}

static inline
int module_get_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
			    bool last_block, uint32_t *data_offset, char *data)
{
	return 0;
}

static inline
int module_adapter_bind(struct comp_dev *dev, const struct bind_info *bind_data)
{
	return 0;
}

static inline
int module_adapter_unbind(struct comp_dev *dev, const struct bind_info *unbind_data)
{
	return 0;
}

static inline
uint64_t module_adapter_get_total_data_processed(struct comp_dev *dev,
						 uint32_t stream_no, bool input)
{
	return 0;
}

#else
int module_set_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
			    bool last_block, uint32_t data_offset, const char *data);
int module_get_large_config(struct comp_dev *dev, uint32_t param_id, bool first_block,
			    bool last_block, uint32_t *data_offset, char *data);
int module_adapter_get_attribute(struct comp_dev *dev, uint32_t type, void *value);
int module_adapter_set_attribute(struct comp_dev *dev, uint32_t type, void *value);
int module_adapter_bind(struct comp_dev *dev, const struct bind_info *bind_data);
int module_adapter_unbind(struct comp_dev *dev, const struct bind_info *unbind_data);
uint64_t module_adapter_get_total_data_processed(struct comp_dev *dev,
						 uint32_t stream_no, bool input);

#endif

int module_adapter_get_hw_params(struct comp_dev *dev, struct sof_ipc_stream_params *params,
				 int dir);
int module_adapter_position(struct comp_dev *dev, struct sof_ipc_stream_posn *posn);
int module_adapter_ts_config_op(struct comp_dev *dev);
int module_adapter_ts_start_op(struct comp_dev *dev);
int module_adapter_ts_stop_op(struct comp_dev *dev);
#if CONFIG_ZEPHYR_NATIVE_DRIVERS
int module_adapter_ts_get_op(struct comp_dev *dev, struct dai_ts_data *tsd);
#else
int module_adapter_ts_get_op(struct comp_dev *dev, struct timestamp_data *tsd);
#endif

struct module_ext_init_data;
#if CONFIG_IPC_MAJOR_4
int module_ext_init_decode(const struct comp_driver *drv, struct module_ext_init_data *ext_data,
			   struct ipc_config_process *spec);
#else
static inline
int module_ext_init_decode(const struct comp_driver *drv, struct module_ext_init_data *ext_data,
			   struct ipc_config_process *spec)
{
	return 0;
}
#endif
struct vregion;

/**
 * \brief Initialize the configuration of a module from its init request.
 * \param[in] dev Component of the module.
 * \param[out] dst Configuration of the module.
 * \param[in] config Component IPC descriptor.
 * \param[in] spec Data passed down from the driver.
 * \param[in] vreg Region of a DP module that kernel code creates, for the
 *		   allocations made here, NULL otherwise. The allocation context
 *		   of such a module is in user-writable memory.
 * \return 0 on success, negative error code on failure.
 */
int module_adapter_init_data(struct comp_dev *dev,
			     struct module_config *dst,
			     const struct comp_ipc_config *config,
			     const void *spec,
			     struct vregion *vreg);
void module_adapter_reset_data(struct module_config *dst);
void module_adapter_set_params(struct processing_module *mod, struct sof_ipc_stream_params *params);
int module_adapter_set_state(struct processing_module *mod, struct comp_dev *dev,
			     int cmd);
int module_adapter_sink_src_prepare(struct comp_dev *dev);

/**
 * Get a deadline based on current LFT reported by all sinks
 * it returns a value >= UINT32_MAX / 2 in case the deadline cannot be calculated:
 *  - if a module is in a dealayed start
 *  - if there's no sink - i.e. DP module is a pure data consumer (like key phrare detector)
 *
 * @return a deadline the module must finish processing since NOW [in us]
 */
uint32_t module_get_deadline(struct processing_module *mod);

/**
 * Get a Longest Processing Time estimation for the module, in us
 * It is either
 *  - a value taken from the manifest or estimated from module period (TODO)
 *  - or a value taken from IPC call (TODO)
 *  - a worst case - module period
 *    note that module period may be calculated reasonably late, i.e. in prepare() method
 */
static inline uint32_t module_get_lpt(struct processing_module *mod)
{
	/* return worst case of LPT - a module period. See zephyr_dp_schedule.c for description */
	return mod->dev->period;
}

#if defined(__ZEPHYR__) && defined(CONFIG_SOF_FULL_ZEPHYR_APPLICATION)
/*
 * Without user-space LL and the owner heap of the DP regions, for instance with
 * the userspace proxy or CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP, user threads have
 * no user-mode path to their module resources. They use these system calls,
 * which run the module resource functions in kernel mode. Modules call the
 * functions without the dp prefix.
 */
#if CONFIG_USERSPACE && !CONFIG_SOF_USERSPACE_LL && !CONFIG_SOF_VREGION_OWNER_HEAP
#define MOD_DP_SYSCALLS 1
__syscall void *mod_dp_balloc_align(struct processing_module *mod, size_t size,
				    size_t alignment);
__syscall void *mod_dp_alloc_ext(struct processing_module *mod, uint32_t flags, size_t size,
				 size_t alignment);
__syscall int mod_dp_free(struct processing_module *mod, const void *ptr);
__syscall void mod_dp_free_all(struct processing_module *mod);
__syscall struct comp_data_blob_handler *
mod_dp_data_blob_handler_new(struct processing_module *mod);
__syscall int mod_dp_data_blob_set(struct processing_module *mod,
				   enum module_cfg_fragment_position pos,
				   uint32_t data_offset_size, const uint8_t *fragment,
				   size_t fragment_size);
__syscall const void *mod_dp_fast_get(struct processing_module *mod,
				      const void * const dram_ptr, size_t size);

#include <zephyr/syscalls/generic.h>
#else
#define MOD_DP_SYSCALLS 0
#endif
#else
#define MOD_DP_SYSCALLS 0
#endif

#endif /* __SOF_AUDIO_MODULE_GENERIC__ */
