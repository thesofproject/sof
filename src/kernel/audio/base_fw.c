// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2024 Intel Corporation.
//

#include <errno.h>
#include <stdint.h>

#include <sof/audio/codec_info.h>
#include <sof/audio/component.h>
#include <sof/ut.h>
#include <sof/tlv.h>
#include <ipc4/base_fw.h>
#include <ipc4/base_fw_vendor.h>
#include <ipc4/pipeline.h>
#include <ipc4/logging.h>
#include <ipc4/notification.h>
#include <ipc/topology.h>
#include <sof_versions.h>
#include <sof/lib/cpu-clk-manager.h>
#include <sof/lib/cpu.h>
#include <sof/lib/mailbox.h>
#include <sof/lib/memory.h>
#include <sof/math/numbers.h>
#include <sof/kernel/platform.h>
#include <sof/lib_manager.h>
#include <rtos/alloc.h>
#include <rtos/clk.h>
#include <rtos/init.h>
#include <rtos/spinlock.h>
#include <rtos/string.h>
#include <rtos/timer.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/schedule/ll_schedule.h>
#include <sof/debug/telemetry/performance_monitor.h>
#include <sof/debug/telemetry/telemetry.h>
#include <sof/debug/telemetry/performance_monitor.h>
#include <sof/lib/dma.h>
#include <sof/schedule/schedule.h>
/* FIXME:
 * Builds for some platforms like tgl fail because their defines related to memory windows are
 * already defined somewhere else. Remove this ifdef after it's cleaned up
 */
#ifdef CONFIG_SOF_TELEMETRY
#include "mem_window.h"
#include "adsp_debug_window.h"
#endif

#include <zephyr/logging/log_ctrl.h>

LOG_MODULE_REGISTER(basefw, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(basefw);
/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(basefw_comp_tr, SOF_UUID(basefw_uuid), LOG_LEVEL_INFO);

static struct ipc4_system_time_info global_system_time_info;
static uint64_t global_cycle_delta;

__cold static uint32_t get_host_buffer_size(void)
{
	struct sof_dma *dma_host;
	uint32_t periods;

	assert_can_be_cold();

	dma_host = sof_dma_get(SOF_DMA_DIR_HMEM_TO_LMEM, 0, SOF_DMA_DEV_HOST,
			       SOF_DMA_ACCESS_SHARED);
	if (!dma_host) {
		LOG_WRN("Failed to get host DMA channel");
		return 0;
	}

	periods = dma_host->plat_data.period_count;

	sof_dma_put(dma_host);

	return periods;
}

struct sof_ipc4_codec_info_data {
	uint32_t count;
	uint32_t items[CONFIG_SOF_IPC4_CODEC_INFO_MAX_ITEMS];
} __packed __aligned(4);

/* Static owner-tagged slot table to avoid runtime heap churn on LLEXT reload. */
struct sof_codec_info_slot {
	const void *owner;
	uint32_t item;
};

static struct sof_codec_info_slot codec_info_slots[CONFIG_SOF_IPC4_CODEC_INFO_MAX_ITEMS];
static struct k_spinlock codec_info_lock;

/* Append a unique non-zero codec capability item into the IPC4 response buffer. */
static inline void add_codec_info_item(struct sof_ipc4_codec_info_data *info,
				       uint32_t item)
{
	uint32_t i;

	if (!item)
		return;

	/* Deduplicate identical codec/direction pairs reported by multiple owners. */
	for (i = 0; i < info->count; i++) {
		if (info->items[i] == item)
			return;
	}

	if (info->count < ARRAY_SIZE(info->items))
		info->items[info->count++] = item;
}

/* Register one encoded codec capability item under an opaque owner token. */
__cold int sof_codec_info_add(const void *owner, uint32_t item)
{
	k_spinlock_key_t key;
	int free_idx = -1;
	uint32_t i;

	assert_can_be_cold();

	if (!owner || !item)
		return -EINVAL;

	/* Scan atomically for duplicates while remembering the first free slot. */
	key = k_spin_lock(&codec_info_lock);
	for (i = 0; i < ARRAY_SIZE(codec_info_slots); i++) {
		if (codec_info_slots[i].owner == owner && codec_info_slots[i].item == item) {
			k_spin_unlock(&codec_info_lock, key);
			return 0;
		}
		if (!codec_info_slots[i].owner && free_idx < 0)
			free_idx = i;
	}

	/* Reject additions once the static slot table is exhausted. */
	if (free_idx < 0) {
		k_spin_unlock(&codec_info_lock, key);
		return -ENOSPC;
	}

	/* Commit the new owner/item entry inside the lock. */
	codec_info_slots[free_idx].owner = owner;
	codec_info_slots[free_idx].item = item;
	k_spin_unlock(&codec_info_lock, key);

	return 0;
}

/* Register an array of encoded codec capability items for a module or library. */
__cold int sof_codec_info_add_items(const void *owner, const uint32_t *items, size_t count)
{
	size_t i;

	assert_can_be_cold();

	/* Reject invalid item arrays before mutating the slot table. */
	if (!items) {
		LOG_ERR("sof_codec_info_add_items: NULL items for owner %p", owner);
		return -EINVAL;
	}

	/* Insert each item individually so duplicates and bounds are checked uniformly. */
	for (i = 0; i < count; i++) {
		int ret = sof_codec_info_add(owner, items[i]);

		if (ret < 0) {
			LOG_ERR("sof_codec_info_add(%#x) failed for owner %p: %d",
				items[i], owner, ret);
			return ret;
		}
	}

	return 0;
}

/* Remove one item (or all items if @p item is 0) belonging to @p owner. */
__cold void sof_codec_info_remove(const void *owner, uint32_t item)
{
	k_spinlock_key_t key;
	uint32_t i;

	assert_can_be_cold();

	if (!owner)
		return;

	/* Clear matching slots under lock so readers never see partial entries. */
	key = k_spin_lock(&codec_info_lock);
	for (i = 0; i < ARRAY_SIZE(codec_info_slots); i++) {
		if (codec_info_slots[i].owner == owner &&
		    (!item || codec_info_slots[i].item == item)) {
			codec_info_slots[i].owner = NULL;
			codec_info_slots[i].item = 0;
		}
	}
	k_spin_unlock(&codec_info_lock, key);
}

/* Populate the IPC4_SOF_CODEC_INFO TLV tuple from active registry slots. */
static void get_codec_info(struct sof_tlv **tuple, bool include_empty)
{
	struct sof_ipc4_codec_info_data codec_info = { 0 };
	k_spinlock_key_t key;
	uint32_t i;

	/* Snapshot all unique non-zero codec items under the registry spinlock. */
	key = k_spin_lock(&codec_info_lock);
	for (i = 0; i < ARRAY_SIZE(codec_info_slots); i++) {
		if (codec_info_slots[i].owner)
			add_codec_info_item(&codec_info, codec_info_slots[i].item);
	}
	k_spin_unlock(&codec_info_lock, key);

	/* Omit empty codec lists in IPC4_FW_CONFIG for backwards compatibility. */
	if (!codec_info.count && !include_empty)
		return;

	/* Serialize count plus active items into the next TLV slot. */
	tlv_value_set(*tuple, IPC4_SOF_CODEC_INFO, sizeof(codec_info.count) +
		      sizeof(codec_info.items[0]) * codec_info.count, &codec_info);

	*tuple = tlv_next(*tuple);
}

#define SOF_CONFIG_MEMBER_SIZE(struct_name)	(sizeof(struct sof_tlv) + \
						 sizeof(struct struct_name))
#define SOF_CONFIG_SIZE_MAX	(SOF_CONFIG_MEMBER_SIZE(sof_ipc4_codec_info_data) + \
				 sizeof(struct sof_tlv) + sizeof(uint32_t))

/* Upper bound of the uint32_t value tuples basefw_config() writes. */
#define BASEFW_CONFIG_U32_TUPLES_MAX	17

/* Upper bound of the IPC4_FW_CONFIG reply built by basefw_config(), without
 * the nested IPC4_FW_SOF_INFO tuple whose size depends on the active codecs.
 */
#define BASEFW_CONFIG_FIXED_SIZE_MAX	(sizeof(struct sof_tlv) + 4 * sizeof(uint16_t) + \
					 BASEFW_CONFIG_U32_TUPLES_MAX * \
					 (sizeof(struct sof_tlv) + sizeof(uint32_t)) + \
					 sizeof(struct sof_tlv) + \
					 sizeof(struct ipc4_scheduler_config) + \
					 BASEFW_VENDOR_FW_CONFIG_SIZE_MAX)

/* Serialize nested IPC4_FW_SOF_INFO TLVs (codec list + SOF capability mask). */
static uint32_t build_sof_info_tlvs(char *buf, bool include_empty_codec_info)
{
	struct sof_tlv *sof_config_tuple = (struct sof_tlv *)buf;
	uint32_t caps = IPC4_SOF_CAP_RUNTIME_SOF_INFO;

	/* Advertise dynamic library unload when library manager is compiled in. */
#ifdef CONFIG_LIBRARY_MANAGER
	caps |= IPC4_SOF_CAP_LIBRARY_UNLOAD;
#endif

	/* Emit active codec capabilities, then append the BaseFW SOF capability bits. */
	get_codec_info(&sof_config_tuple, include_empty_codec_info);

	tlv_value_uint32_set(sof_config_tuple, IPC4_SOF_CAPS, caps);
	sof_config_tuple = tlv_next(sof_config_tuple);

	return (uint32_t)((char *)sof_config_tuple - buf);
}

/* Handle IPC4_SOF_INFO_GET query with live codec and SOF capability TLVs. */
__cold static int basefw_sof_info_get(uint32_t *data_offset, char *data)
{
	char sof_config_data[SOF_CONFIG_SIZE_MAX] = { 0 };
	uint32_t sof_config_size;
	int ret;

	assert_can_be_cold();

	/* Build nested TLV payload and verify caller buffer capacity. */
	sof_config_size = build_sof_info_tlvs(sof_config_data, true);
	if (*data_offset < sof_config_size)
		return IPC4_INVALID_CONFIG_DATA_LEN;

	/* Copy TLV payload to IPC response buffer and report exact byte length. */
	ret = memcpy_s(data, *data_offset, sof_config_data, sof_config_size);
	if (ret < 0)
		return IPC4_OUT_OF_MEMORY;

	*data_offset = sof_config_size;

	return IPC4_SUCCESS;
}

__cold static int basefw_config(uint32_t *data_offset, char *data)
{
	uint16_t version[4] = {SOF_MAJOR, SOF_MINOR, SOF_MICRO, SOF_BUILD};
	struct sof_tlv *tuple = (struct sof_tlv *)data;
	struct ipc4_scheduler_config sche_cfg;
	char sof_config_data[SOF_CONFIG_SIZE_MAX] = { 0 };
	uint32_t plat_data_offset = 0;
	uint32_t log_bytes_size = 0;
	uint32_t sof_config_size;

	assert_can_be_cold();

	/* data_offset is in/out: the host max reply length comes in, and the
	 * vendor config path narrows it to what is left of comp_data after
	 * earlier TLVs. The tuples below are written without further checks,
	 * so refuse up front when the reply does not fit. The SOF info tuple
	 * is built once here so the checked size is the size that is written.
	 */
	sof_config_size = build_sof_info_tlvs(sof_config_data, false);
	if (MIN(*data_offset, SOF_IPC_MSG_MAX_SIZE) <
	    BASEFW_CONFIG_FIXED_SIZE_MAX + sizeof(struct sof_tlv) + sof_config_size)
		return IPC4_OUT_OF_MEMORY;

	tlv_value_set(tuple, IPC4_FW_VERSION_FW_CFG, sizeof(version), version);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MEMORY_RECLAIMED_FW_CFG, 1);

#ifndef CONFIG_SOF_ZEPHYR_NO_SOF_CLOCK
	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_FAST_CLOCK_FREQ_HZ_FW_CFG, CLK_MAX_CPU_HZ);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple,
			     IPC4_SLOW_CLOCK_FREQ_HZ_FW_CFG,
			     clock_get_freq(CPU_LOWEST_FREQ_IDX));
#endif

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_DL_MAILBOX_BYTES_FW_CFG, MAILBOX_HOSTBOX_SIZE);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_UL_MAILBOX_BYTES_FW_CFG, MAILBOX_DSPBOX_SIZE);

	/* TODO: add log support */
	tuple = tlv_next(tuple);
#ifdef CONFIG_LOG_BACKEND_ADSP_MTRACE
	log_bytes_size = SOF_IPC4_LOGGING_MTRACE_PAGE_SIZE;
#endif
	tlv_value_uint32_set(tuple, IPC4_TRACE_LOG_BYTES_FW_CFG, log_bytes_size);


	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MAX_PPL_CNT_FW_CFG, IPC4_MAX_PPL_COUNT);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MAX_ASTATE_COUNT_FW_CFG, IPC4_MAX_CLK_STATES);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MAX_MODULE_PIN_COUNT_FW_CFG, IPC4_MAX_SRC_QUEUE);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MAX_MOD_INST_COUNT_FW_CFG, IPC4_MAX_MODULE_INSTANCES);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MAX_LL_TASKS_PER_PRI_COUNT_FW_CFG,
			     IPC4_MAX_LL_TASKS_PER_PRI_COUNT);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_LL_PRI_COUNT, SOF_IPC4_MAX_PIPELINE_PRIORITY + 1);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MAX_DP_TASKS_COUNT_FW_CFG, IPC4_MAX_DP_TASKS_COUNT);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MODULES_COUNT_FW_CFG, 5);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MAX_LIBS_COUNT_FW_CFG, IPC4_MAX_LIBS_COUNT);

	tuple = tlv_next(tuple);
	sche_cfg.sys_tick_cfg_length = 0;
	sche_cfg.sys_tick_divider = 1;
	sche_cfg.sys_tick_multiplier = 1;
	sche_cfg.sys_tick_source = SOF_SCHEDULE_LL_TIMER;
	tlv_value_set(tuple, IPC4_SCHEDULER_CONFIGURATION, sizeof(sche_cfg), &sche_cfg);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_FW_CONTEXT_SAVE,
			     IS_ENABLED(CONFIG_ADSP_IMR_CONTEXT_SAVE));

	tuple = tlv_next(tuple);

	tlv_value_uint32_set(tuple, IPC4_FW_MIN_HOST_BUFFER_PERIODS,
			     get_host_buffer_size());

	tuple = tlv_next(tuple);

	tlv_value_set(tuple, IPC4_FW_SOF_INFO, sof_config_size, sof_config_data);
	tuple = tlv_next(tuple);

	/* add platform specific tuples */
	basefw_vendor_fw_config(&plat_data_offset, (char *)tuple);

	*data_offset = (int)((char *)tuple - data) + plat_data_offset;

	return IPC4_SUCCESS;
}

__cold static int basefw_hw_config(uint32_t *data_offset, char *data)
{
	struct sof_tlv *tuple = (struct sof_tlv *)data;
	uint32_t plat_data_offset = 0;

	assert_can_be_cold();

	tlv_value_uint32_set(tuple, IPC4_CAVS_VER_HW_CFG, HW_CFG_VERSION);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_DSP_CORES_HW_CFG, CONFIG_CORE_COUNT);

	tuple = tlv_next(tuple);
	tlv_value_uint32_set(tuple, IPC4_MEM_PAGE_BYTES_HW_CFG, HOST_PAGE_SIZE);


	tuple = tlv_next(tuple);

	/* add platform specific tuples */
	basefw_vendor_hw_config(&plat_data_offset, (char *)tuple);

	*data_offset = (int)((char *)tuple - data) + plat_data_offset;

	return IPC4_SUCCESS;
}

__cold struct ipc4_system_time_info *basefw_get_system_time_info(void)
{
	assert_can_be_cold();

	return &global_system_time_info;
}

/* Cannot be cold - this function is called from the logger per log_set_timestamp_func() below */
static log_timestamp_t basefw_get_timestamp(void)
{
	return sof_cycle_get_64() + global_cycle_delta;
}

__cold static uint32_t basefw_set_system_time(uint32_t param_id, bool first_block, bool last_block,
					      uint32_t data_offset, const char *data)
{
	uint64_t dsp_time;
	uint64_t dsp_cycle;
	uint64_t host_time;
	uint64_t host_cycle;

	assert_can_be_cold();

	if (!(first_block && last_block))
		return IPC4_INVALID_REQUEST;

	if (data_offset < sizeof(struct ipc4_system_time))
		return IPC4_ERROR_INVALID_PARAM;

	global_system_time_info.host_time.val_l = ((const struct ipc4_system_time *)data)->val_l;
	global_system_time_info.host_time.val_u = ((const struct ipc4_system_time *)data)->val_u;

	dsp_cycle = sof_cycle_get_64();
	dsp_time = k_cyc_to_us_floor64(dsp_cycle);

	global_system_time_info.dsp_time.val_l = (uint32_t)(dsp_time);
	global_system_time_info.dsp_time.val_u = (uint32_t)(dsp_time >> 32);

	/* use default timestamp if 64bit is not enabled since 64bit is necessary for host time */
	if (!IS_ENABLED(CONFIG_LOG_TIMESTAMP_64BIT)) {
		LOG_WRN("64bits timestamp is disabled, so use default timestamp");
		return IPC4_SUCCESS;
	}

	host_time = global_system_time_info.host_time.val_l |
			((uint64_t)global_system_time_info.host_time.val_u << 32);
	host_cycle = k_us_to_cyc_ceil64(host_time);
	global_cycle_delta = host_cycle - dsp_cycle;
	log_set_timestamp_func(basefw_get_timestamp,
			       sys_clock_hw_cycles_per_sec());

	return IPC4_SUCCESS;
}

__cold static uint32_t basefw_get_system_time(uint32_t *data_offset, char *data)
{
	struct ipc4_system_time *system_time = (struct ipc4_system_time *)data;

	assert_can_be_cold();

	system_time->val_l = global_system_time_info.host_time.val_l;
	system_time->val_u = global_system_time_info.host_time.val_u;
	*data_offset = sizeof(struct ipc4_system_time);
	return IPC4_SUCCESS;
}

__cold static int basefw_register_kcps(bool first_block, bool last_block,
				       uint32_t data_offset_or_size, const char *data)
{
	assert_can_be_cold();

	if (!(first_block && last_block))
		return IPC4_ERROR_INVALID_PARAM;

#if CONFIG_KCPS_DYNAMIC_CLOCK_CONTROL
	if (data_offset_or_size < sizeof(int32_t)) {
		tr_err(&ipc_tr, "basefw_register_kcps: payload too small: %u", data_offset_or_size);
		return IPC4_ERROR_INVALID_PARAM;
	}

	/* value of kcps to request on core 0. Can be negative */
	if (core_kcps_adjust(0, *(int32_t *)data))
		return IPC4_ERROR_INVALID_PARAM;
#endif

	return IPC4_SUCCESS;
}

__cold static int basefw_kcps_allocation_request(struct ipc4_resource_kcps *request)
{
	assert_can_be_cold();

#if CONFIG_KCPS_DYNAMIC_CLOCK_CONTROL
	if (request->core_id >= CONFIG_CORE_COUNT) {
		tr_err(&ipc_tr, "invalid core_id %u",
		       request->core_id);
		return IPC4_ERROR_INVALID_PARAM;
	}

	if (core_kcps_adjust(request->core_id, request->kcps))
		return IPC4_ERROR_INVALID_PARAM;
#endif

	return IPC4_SUCCESS;
}

__cold static int basefw_resource_allocation_request(bool first_block, bool last_block,
						     uint32_t data_offset_or_size, const char *data)
{
	struct ipc4_resource_request *request;

	assert_can_be_cold();

	if (!(first_block && last_block))
		return IPC4_ERROR_INVALID_PARAM;

	if (data_offset_or_size < sizeof(struct ipc4_resource_request)) {
		tr_err(&ipc_tr, "basefw_resource_allocation_request: payload too small: %u < %zu",
		       data_offset_or_size, sizeof(struct ipc4_resource_request));
		return IPC4_ERROR_INVALID_PARAM;
	}

	request = (struct ipc4_resource_request *)data;

	switch (request->ra_type) {
	case IPC4_RAT_DSP_KCPS:
		return basefw_kcps_allocation_request(&request->ra_data.kcps);
	case IPC4_RAT_MEMORY:
		return IPC4_ERROR_INVALID_PARAM;
	default:
		return IPC4_ERROR_INVALID_PARAM;
	}
}

__cold static int basefw_power_state_info_get(uint32_t *data_offset, char *data)
{
	assert_can_be_cold();

#if CONFIG_KCPS_DYNAMIC_CLOCK_CONTROL
	struct sof_tlv *tuple = (struct sof_tlv *)data;
	uint32_t core_kcps[CONFIG_CORE_COUNT] = {0};
	int core_id;

	tlv_value_uint32_set(tuple, IPC4_ACTIVE_CORES_MASK, cpu_enabled_cores());
	tuple = tlv_next(tuple);

	for (core_id = 0; core_id < CONFIG_CORE_COUNT; core_id++) {
		if (cpu_is_core_enabled(core_id))
			core_kcps[core_id] = core_kcps_get(core_id);
	}

	tlv_value_set(tuple, IPC4_CORE_KCPS, sizeof(core_kcps), core_kcps);
	tuple = tlv_next(tuple);
	*data_offset = (int)((char *)tuple - data);
	return IPC4_SUCCESS;
#else
	return IPC4_UNAVAILABLE;
#endif
}

__cold static int basefw_libraries_info_get(uint32_t *data_offset, char *data)
{
	assert_can_be_cold();

	if (sizeof(struct ipc4_libraries_info) +
		    LIB_MANAGER_MAX_LIBS * sizeof(struct ipc4_library_props) >
	    SOF_IPC_MSG_MAX_SIZE) {
		tr_err(&basefw_comp_tr, "Error with message size");
		return IPC4_OUT_OF_MEMORY;
	}

	struct ipc4_libraries_info *const libs_info = (struct ipc4_libraries_info *)data;
	const struct sof_man_fw_desc *desc;
	int lib_counter = 0;

	for (int lib_id = 0; lib_id < LIB_MANAGER_MAX_LIBS; ++lib_id) {
		if (lib_id == 0) {
			desc = basefw_vendor_get_manifest();
		} else {
#if CONFIG_LIBRARY_MANAGER
			desc = lib_manager_get_library_manifest(LIB_MANAGER_PACK_LIB_ID(lib_id));
#else
			desc = NULL;
#endif
		}

		if (!desc)
			continue;

		libs_info->libraries[lib_counter].id = lib_id;
		memcpy_s(libs_info->libraries[lib_counter].name,
			 SOF_MAN_FW_HDR_FW_NAME_LEN, desc->header.name, sizeof(desc->header.name));
		libs_info->libraries[lib_counter].major_version =
			desc->header.major_version;
		libs_info->libraries[lib_counter].minor_version =
			desc->header.minor_version;
		libs_info->libraries[lib_counter].hotfix_version =
			desc->header.hotfix_version;
		libs_info->libraries[lib_counter].build_version =
			desc->header.build_version;
		libs_info->libraries[lib_counter].num_module_entries =
			desc->header.num_module_entries;

		lib_counter++;
	}

	libs_info->library_count = lib_counter;
	*data_offset =
		sizeof(*libs_info) + libs_info->library_count * sizeof(libs_info->libraries[0]);

	return IPC4_SUCCESS;
}

__cold static int basefw_modules_info_get(uint32_t *data_offset, char *data)
{
	assert_can_be_cold();

	return basefw_vendor_modules_info_get(data_offset, data);
}

__cold int schedulers_info_get(uint32_t *data_off_size, char *data, uint32_t core_id)
{
	assert_can_be_cold();

	/* Check if the requested core_id is valid and within the number of configured cores */
	if (core_id >= CONFIG_CORE_COUNT)
		return IPC4_ERROR_INVALID_PARAM;

	struct scheduler_props *scheduler_props;
	/* the internal structs have irregular sizes so we cannot use indexing, and have to
	 *  reassign pointers for each element
	 */
	struct schedulers_info *schedulers_info = (struct schedulers_info *)data;

	schedulers_info->scheduler_count = 0;
	/* smallest response possible is just zero schedulers count
	 * here we replace max_len from data_off_size to serve as output size
	 */
	*data_off_size = sizeof(struct schedulers_info);
	/* return empty scheduler_props if core is not active */
	if (!cpu_is_core_enabled(core_id))
		return IPC4_SUCCESS;

	if (!cpu_is_me(core_id))
		return ipc4_process_on_core(core_id, false);

	/* ===================== LL_TIMER SCHEDULER INFO ============================ */
	schedulers_info->scheduler_count++;
	scheduler_props = (struct scheduler_props *)(data + *data_off_size);
	scheduler_get_task_info_ll(scheduler_props, data_off_size);

	/* ===================== DP SCHEDULER INFO ============================ */
#if CONFIG_ZEPHYR_DP_SCHEDULER
	schedulers_info->scheduler_count++;
	scheduler_props = (struct scheduler_props *)(data + *data_off_size);
	scheduler_get_task_info_dp(scheduler_props, data_off_size);
#endif
	return IPC4_SUCCESS;
}

__cold static int basefw_pipeline_list_info_get(uint32_t *data_offset, char *data)
{
	struct ipc4_pipeline_set_state_data *ppl_data = (struct ipc4_pipeline_set_state_data *)data;

	struct ipc *ipc = ipc_get();
	struct ipc_comp_dev *ipc_pipe;
	const struct ipc4_pipeline_set_state_data *pipeline_data;

	assert_can_be_cold();

	pipeline_data = ipc4_get_pipeline_data_wrapper();
	ppl_data->pipelines_count = 0;

	if (pipeline_data->pipelines_count > UINT8_MAX + 1U) {
		tr_err(&ipc_tr, "pipelines_count %u exceeds instance ID scan limit %u",
		       pipeline_data->pipelines_count, UINT8_MAX + 1U);
		return IPC4_ERROR_INVALID_PARAM;
	}

	for (uint32_t ppl = 0; ppl < pipeline_data->pipelines_count; ppl++) {
		ipc_pipe = ipc_get_pipeline_by_id(ipc, ppl);
		if (!ipc_pipe)
			tr_err(&ipc_tr, "No pipeline with instance_id = %u", ppl);
		else
			ppl_data->ppl_id[ppl_data->pipelines_count++] =
				ipc_pipe->pipeline->pipeline_id;
	}

	*data_offset = sizeof(ppl_data->pipelines_count) +
		       ppl_data->pipelines_count * sizeof(ppl_data->ppl_id[0]);
	return IPC4_SUCCESS;
}

__cold int set_perf_meas_state(uint32_t data_size, const uint8_t *data)
{
	assert_can_be_cold();

#ifdef CONFIG_SOF_TELEMETRY
	if (data_size < sizeof(*data)) {
		tr_err(&ipc_tr, "set_perf_meas_state: payload too small: %u", data_size);
		return IPC4_ERROR_INVALID_PARAM;
	}

	uint8_t state = *data;

	switch (state) {
	case IPC4_PERF_MEASUREMENTS_DISABLED:
		disable_performance_counters();
		perf_meas_set_state(IPC4_PERF_MEASUREMENTS_DISABLED);
		break;
	case IPC4_PERF_MEASUREMENTS_STOPPED:
		enable_performance_counters();
		perf_meas_set_state(IPC4_PERF_MEASUREMENTS_STOPPED);
		reset_performance_counters();
		break;
	case IPC4_PERF_MEASUREMENTS_STARTED:
		enable_performance_counters();
		perf_meas_set_state(IPC4_PERF_MEASUREMENTS_STARTED);
		break;
	case IPC4_PERF_MEASUREMENTS_PAUSED:
		enable_performance_counters();
		perf_meas_set_state(IPC4_PERF_MEASUREMENTS_PAUSED);
		break;
	default:
		return IPC4_ERROR_INVALID_PARAM;
	}
#endif
	return IPC4_SUCCESS;
}

__cold static int extended_global_perf_data_get(uint32_t *data_off_size, char *data)
{
	assert_can_be_cold();

#ifdef CONFIG_SOF_TELEMETRY_PERFORMANCE_MEASUREMENTS
	int ret;
	struct extended_global_perf_data *perf_data = (struct extended_global_perf_data *)data;
	/* data_off_size is in/out: the host max reply length comes in, the
	 * vendor config path sets it to what is left of the reply buffer, and
	 * neither may exceed the IPC buffer data points into.
	 */
	uint32_t size = MIN(*data_off_size, SOF_IPC_MSG_MAX_SIZE);

	ret = get_extended_performance_data(perf_data, size);
	if (ret == -ENOBUFS)
		return IPC4_OUT_OF_MEMORY;
	if (ret < 0)
		return IPC4_ERROR_INVALID_PARAM;
	*data_off_size = sizeof(*perf_data)
			+ perf_data->perf_item_count * sizeof(*perf_data->perf_items);

	return IPC4_SUCCESS;
#else
	return IPC4_UNAVAILABLE;
#endif
}

__cold static int global_perf_data_get(uint32_t *data_off_size, char *data)
{
	assert_can_be_cold();

#ifdef CONFIG_SOF_TELEMETRY_PERFORMANCE_MEASUREMENTS
	int ret;
	struct global_perf_data *perf_data = (struct global_perf_data *)data;

	ret = get_performance_data(perf_data);
	if (ret < 0)
		return IPC4_ERROR_INVALID_PARAM;
	*data_off_size = sizeof(*perf_data)
			+ perf_data->perf_item_count * sizeof(*perf_data->perf_items);

	return IPC4_SUCCESS;
#else
	return IPC4_UNAVAILABLE;
#endif
}

__cold static int io_global_perf_state_get(uint32_t *data_off_size, char *data)
{
	assert_can_be_cold();

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	*data = io_perf_monitor_get_state();
	*data_off_size = sizeof(enum ipc4_perf_measurements_state_set);

	return IPC4_SUCCESS;
#else
	return IPC4_UNAVAILABLE;
#endif
}

__cold static int io_global_perf_data_get(uint32_t *data_off_size, char *data)
{
	assert_can_be_cold();

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	int ret;
	struct io_global_perf_data *perf_data = (struct io_global_perf_data *)data;

	ret = io_perf_monitor_get_performance_data(perf_data);
	if (ret < 0)
		return IPC4_ERROR_INVALID_PARAM;
	*data_off_size = sizeof(*perf_data)
			+ perf_data->perf_item_count * sizeof(*perf_data->perf_items);

	return IPC4_SUCCESS;
#else
	return IPC4_UNAVAILABLE;
#endif
}

__cold static int io_perf_monitor_state_set(uint32_t data_size, const uint8_t *data)
{
	assert_can_be_cold();

#ifdef CONFIG_SOF_TELEMETRY_IO_PERFORMANCE_MEASUREMENTS
	if (data_size < sizeof(*data)) {
		tr_err(&ipc_tr, "io_perf_monitor_state_set: payload too small: %u", data_size);
		return IPC4_ERROR_INVALID_PARAM;
	}

	return io_perf_monitor_set_state(*data);
#else
	return IPC4_UNAVAILABLE;
#endif
}

__cold static int basefw_get_large_config(struct comp_dev *dev, uint32_t param_id,
					  bool first_block, bool last_block,
					  uint32_t *data_offset, char *data)
{
	/* We can use extended param id for both extended and standard param id */
	union ipc4_extended_param_id extended_param_id;

	assert_can_be_cold();

	extended_param_id.full = param_id;

	switch (extended_param_id.part.parameter_type) {
	case IPC4_PERF_MEASUREMENTS_STATE:
	case IPC4_GLOBAL_PERF_DATA:
		break;
	default:
		if (!first_block)
			return IPC4_ERROR_INVALID_PARAM;
	}

	switch (extended_param_id.part.parameter_type) {
	case IPC4_FW_CONFIG:
		return basefw_config(data_offset, data);
	case IPC4_HW_CONFIG_GET:
		return basefw_hw_config(data_offset, data);
	case IPC4_SYSTEM_TIME:
		return basefw_get_system_time(data_offset, data);
	case IPC4_POWER_STATE_INFO_GET:
		return basefw_power_state_info_get(data_offset, data);
	case IPC4_SCHEDULERS_INFO_GET:
		return schedulers_info_get(data_offset, data,
					 extended_param_id.part.parameter_instance);
	case IPC4_PIPELINE_LIST_INFO_GET:
		return basefw_pipeline_list_info_get(data_offset, data);
	case IPC4_MODULES_INFO_GET:
		return basefw_modules_info_get(data_offset, data);
	case IPC4_LIBRARIES_INFO_GET:
		return basefw_libraries_info_get(data_offset, data);
	case IPC4_EXTENDED_GLOBAL_PERF_DATA:
		return extended_global_perf_data_get(data_offset, data);
	case IPC4_GLOBAL_PERF_DATA:
		return global_perf_data_get(data_offset, data);
	case IPC4_IO_PERF_MEASUREMENTS_STATE:
		return io_global_perf_state_get(data_offset, data);
	case IPC4_IO_GLOBAL_PERF_DATA:
		return io_global_perf_data_get(data_offset, data);
	case IPC4_SOF_INFO_GET:
		return basefw_sof_info_get(data_offset, data);

	/* TODO: add more support */
	case IPC4_DSP_RESOURCE_STATE:
	case IPC4_NOTIFICATION_MASK:
	case IPC4_PIPELINE_PROPS_GET:
	case IPC4_GATEWAYS_INFO_GET:
	case IPC4_PERF_MEASUREMENTS_STATE:
		COMPILER_FALLTHROUGH;
	default:
		break;
	}

	return basefw_vendor_get_large_config(dev, param_id, first_block, last_block,
						data_offset, data);
};

__cold static int basefw_notification_mask_info(uint32_t data_size, const void *data)
{
	const struct ipc4_notification_mask_info *mask_info = data;

	assert_can_be_cold();

	if (data_size < sizeof(struct ipc4_notification_mask_info)) {
		tr_err(&ipc_tr, "basefw_notification_mask_info: payload too small: %u < %zu",
		       data_size, sizeof(struct ipc4_notification_mask_info));
		return IPC4_ERROR_INVALID_PARAM;
	}

	ipc4_update_notification_mask(mask_info->ntfy_mask, mask_info->enabled_mask);

	return IPC4_SUCCESS;
}

__cold static int basefw_astate_table(void)
{
	assert_can_be_cold();

	/* Trivial handler possible due to an empty Astate Table requested in get_large_config */
	STATIC_ASSERT(IPC4_MAX_CLK_STATES == 0, IPC4_NON_ZERO_ASTATE_UNSUPPORTED);

	return IPC4_SUCCESS;
}

/**
 * Handles the DMA Control IPC message to initialize or modify DMA gateway configuration.
 *
 * @param first_block Indicates if this is the first data block in the message.
 * @param last_block Indicates if this is the last data block in the message.
 * @param data_offset The offset of the data in the message.
 * @param data Pointer to the data buffer containing the DMA Control message.
 * @return 0 on success, error code on failure.
 */
__cold static int basefw_dma_control(bool first_block, bool last_block, uint32_t data_offset,
				     const char *data)
{
	struct ipc4_dma_control *dma_control;
	size_t data_size;
	int ret;

	assert_can_be_cold();

	/* Ensure that the message is atomic and contains all necessary information */
	if (!first_block || !last_block) {
		tr_err(&ipc_tr, "Non-atomic DMA Control message received");
		return IPC4_ERROR_INVALID_PARAM;
	}

	dma_control = (struct ipc4_dma_control *)data;

	/* data_offset must cover the fixed header before computing the payload size */
	if (data_offset < sizeof(struct ipc4_dma_control)) {
		tr_err(&ipc_tr, "DMA Control message too short: %u", data_offset);
		return IPC4_ERROR_INVALID_PARAM;
	}

	data_size = data_offset - sizeof(struct ipc4_dma_control);

	if (data_size < (dma_control->config_length * sizeof(uint32_t))) {
		tr_err(&ipc_tr, "DMA Control data too short: got %u, expected %u",
		       data_size, dma_control->config_length);
		return IPC4_ERROR_INVALID_PARAM;
	}

	ret = basefw_vendor_dma_control(dma_control->node_id,
					(const char *)dma_control->config_data,
					data_size);
	if (ret > 0) {
		tr_err(&ipc_tr, "DMA gateway configuration failed, error: %d", ret);
		return ret;
	}

	return IPC4_SUCCESS;
}

/* Handle IPC4_SOF_LIBRARY_UNLOAD requests to free an idle external library. */
__cold static int basefw_library_unload(bool first_block, bool last_block,
					uint32_t data_offset, const char *data)
{
	uint32_t lib_id;
	int ret;

	assert_can_be_cold();

	/* Library unload uses a single small payload carrying the 32-bit library ID. */
	if (!first_block || !last_block || data_offset < sizeof(lib_id) || !data) {
		LOG_ERR("Invalid library unload params: first %d last %d size %u data %p",
			first_block, last_block, data_offset, data);
		return IPC4_ERROR_INVALID_PARAM;
	}

	/* Ask library manager to unload the library and map errno values to IPC4 status. */
	lib_id = *(const uint32_t *)data;
	ret = lib_manager_unload_library(lib_id);
	if (!ret)
		return IPC4_SUCCESS;

	LOG_ERR("Failed to unload library id %u: %d", lib_id, ret);

	switch (ret) {
	case -EBUSY:
		return IPC4_BUSY;
	case -ENOTSUP:
		return IPC4_UNAVAILABLE;
	default:
		return IPC4_ERROR_INVALID_PARAM;
	}
}

__cold static int basefw_set_large_config(struct comp_dev *dev, uint32_t param_id,
					  bool first_block, bool last_block,
					  uint32_t data_offset, const char *data)
{
	assert_can_be_cold();

	switch (param_id) {
	case IPC4_NOTIFICATION_MASK:
		return basefw_notification_mask_info(data_offset, data);
	case IPC4_ASTATE_TABLE:
		return basefw_astate_table();
	case IPC4_DMA_CONTROL:
		return basefw_dma_control(first_block, last_block, data_offset, data);
	case IPC4_PERF_MEASUREMENTS_STATE:
		return set_perf_meas_state(data_offset, (const uint8_t *)data);
	case IPC4_IO_PERF_MEASUREMENTS_STATE:
		return io_perf_monitor_state_set(data_offset, (const uint8_t *)data);
	case IPC4_SYSTEM_TIME:
		return basefw_set_system_time(param_id, first_block,
						last_block, data_offset, data);
	case IPC4_ENABLE_LOGS:
		return ipc4_logging_enable_logs(first_block, last_block, data_offset, data);
	case IPC4_REGISTER_KCPS:
		return basefw_register_kcps(first_block, last_block, data_offset, data);
	case IPC4_RESOURCE_ALLOCATION_REQUEST:
		return basefw_resource_allocation_request(first_block, last_block, data_offset,
							  data);
	case IPC4_SOF_LIBRARY_UNLOAD:
		return basefw_library_unload(first_block, last_block, data_offset, data);
	default:
		break;
	}

	return basefw_vendor_set_large_config(dev, param_id, first_block, last_block,
					      data_offset, data);
};

static const struct comp_driver comp_basefw = {
	.uid	= SOF_RT_UUID(basefw_uuid),
#if !CONFIG_ZEPHYR_LOG
	.tctx	= &basefw_comp_tr,
#endif
	.ops	= {
		.get_large_config = basefw_get_large_config,
		.set_large_config = basefw_set_large_config,
	},
};

static struct comp_driver_info comp_basefw_info = {
	.drv = &comp_basefw,
};

UT_STATIC void sys_comp_basefw_init(void)
{
	comp_register(&comp_basefw_info);
}

DECLARE_MODULE(sys_comp_basefw_init);
SOF_MODULE_INIT(basefw, sys_comp_basefw_init);
