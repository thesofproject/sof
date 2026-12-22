// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2022 Intel Corporation. All rights reserved.
//
// Author: Jaroslaw Stelter <jaroslaw.stelter@intel.com>
//         Pawel Dobrowolski <pawelx.dobrowolski@intel.com>
//         Adrian Warecki <adrian.warecki@intel.com>

/*
 * Dynamic module loading functions.
 */

#include <sof/audio/buffer.h>
#include <sof/audio/component_ext.h>
#include <sof/lib/dma.h>
#include <sof/common.h>
#include <sof/compiler_attributes.h>
#include <sof/ipc/topology.h>

#include <rtos/clk.h>
#include <rtos/sof.h>
#include <rtos/spinlock.h>
#include <rtos/userspace_helper.h>
#include <rtos/timer.h>
#include <sof/lib/cold.h>
#include <sof/lib/cpu-clk-manager.h>
#include <sof/lib_manager.h>
#include <sof/kernel/llext_manager.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/module_adapter/module/modules.h>
#include <sof/audio/module_adapter/library/userspace_proxy.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <utilities/array.h>
#include <system_agent.h>
#include <native_system_agent.h>
#include <api_version.h>
#include <module/module/api_ver.h>

#include <zephyr/cache.h>
#include <zephyr/drivers/mm/system_mm.h>
#if CONFIG_LLEXT
#include <zephyr/llext/llext.h>
#endif
#include <zephyr/sys/math_extras.h>

#if CONFIG_LIBRARY_AUTH_SUPPORT
#include <auth/intel_auth_api.h>
#else
struct auth_api_ctx;
#endif

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_REGISTER(lib_manager, CONFIG_SOF_LOG_LEVEL);
/* 54cf5598-8b29-11ec-a8a3-0242ac120002 */

SOF_DEFINE_REG_UUID(lib_manager);

/* unused with Zephyr, generates no output */
DECLARE_TR_CTX(lib_manager_tr, SOF_UUID(lib_manager_uuid), LOG_LEVEL_INFO);

struct lib_manager_dma_ext {
	struct sof_dma *dma;
	uint32_t chan;			/**< DMA channel index */
	uintptr_t dma_addr;		/**< buffer start pointer */
	uint32_t addr_align;
};

static struct ext_library loader_ext_lib;

#if CONFIG_LIBRARY_AUTH_SUPPORT
__cold static int lib_manager_auth_init(struct auth_api_ctx *auth_ctx, void **auth_buffer)
{
	int ret;

	assert_can_be_cold();

	if (!auth_api_get_callbacks()) {
		tr_err(&lib_manager_tr, "auth API not published by the ROM extension");
		return -ENODEV;
	}

	if (auth_api_version().major != AUTH_API_VERSION_MAJOR) {
		tr_err(&lib_manager_tr, "auth API version %u, expected %u",
		       auth_api_version().major, AUTH_API_VERSION_MAJOR);
		return -EINVAL;
	}

	*auth_buffer = rballoc_align(SOF_MEM_FLAG_KERNEL,
				     AUTH_SCRATCH_BUFF_SZ, CONFIG_MM_DRV_PAGE_SIZE);
	if (!*auth_buffer) {
		tr_err(&lib_manager_tr, "failed to allocate %u bytes auth buffer",
		       AUTH_SCRATCH_BUFF_SZ);
		return -ENOMEM;
	}

	ret = auth_api_init(auth_ctx, *auth_buffer, AUTH_SCRATCH_BUFF_SZ, IMG_TYPE_LIB);
	if (ret != 0) {
		tr_err(&lib_manager_tr, "auth_api_init() failed with error: %d", ret);
		rfree(*auth_buffer);
		return -EACCES;
	}

	return 0;
}

static void lib_manager_auth_deinit(struct auth_api_ctx *auth_ctx, void *auth_buffer)
{
	ARG_UNUSED(auth_ctx);
	rfree(auth_buffer);
}

__cold static int lib_manager_auth_proc(const void *buffer_data, size_t buffer_size,
					enum auth_phase phase, struct auth_api_ctx *auth_ctx)
{
	int ret;

	assert_can_be_cold();

	ret = auth_api_init_auth_proc(auth_ctx, buffer_data, buffer_size, phase);

	if (ret != 0) {
		tr_err(&lib_manager_tr, "auth_api_init_auth_proc() failed with error: %d", ret);
		return -ENOTSUP;
	}

	/* The auth_api_busy() will timeouts internally in case of failure */
	while (auth_api_busy(auth_ctx))
		;

	if (phase != AUTH_PHASE_LAST)
		return 0;

	ret = auth_api_result(auth_ctx);
	auth_api_cleanup(auth_ctx);

	if (ret != AUTH_IMAGE_TRUSTED) {
		tr_err(&lib_manager_tr, "Untrusted library!");
		return -EACCES;
	}

	return 0;
}
#endif /* CONFIG_LIBRARY_AUTH_SUPPORT */

#if IS_ENABLED(CONFIG_MM_DRV)

#define PAGE_SZ		CONFIG_MM_DRV_PAGE_SIZE

static int lib_manager_load_data_from_storage(void __sparse_cache *vma, void *s_addr, size_t size,
					      uint32_t flags)
{
	/* Region must be first mapped as writable in order to initialize its contents. */
	int ret = sys_mm_drv_map_region((__sparse_force void *)vma, POINTER_TO_UINT(NULL), size,
					SYS_MM_MEM_PERM_RW);
	if (ret < 0)
		return ret;

	ret = memcpy_s((__sparse_force void *)vma, size, s_addr, size);
	if (ret < 0)
		return ret;

	sys_cache_data_flush_range((__sparse_force void *)vma, size);

	return sys_mm_drv_update_region_flags((__sparse_force void *)vma, size, flags);
}

__cold static int lib_manager_load_module(const struct sof_man_fw_desc *const desc,
					  const uint32_t module_id,
					  const struct sof_man_module *const mod)
{
	struct lib_manager_mod_ctx *ctx = lib_manager_get_mod_ctx(module_id);
	const uintptr_t load_offset = POINTER_TO_UINT(ctx->base_addr);
	size_t lib_size;
	size_t file_offset;
	void *src;
	void __sparse_cache *va_base;
	size_t size;
	uint32_t flags;
	int ret, idx;

	assert_can_be_cold();

	/*
	 * ELF file segment offsets and sizes come from library files, so they
	 * have to be validated.
	 */
	if (size_mul_overflow(desc->header.preload_page_count, PAGE_SZ, &lib_size))
		return -EOVERFLOW;

	for (idx = 0; idx < ARRAY_SIZE(mod->segment); ++idx) {
		if (!mod->segment[idx].flags.r.load)
			continue;

		flags = 0;

		if (mod->segment[idx].flags.r.code)
			flags = SYS_MM_MEM_PERM_EXEC;
		else if (!mod->segment[idx].flags.r.readonly)
			flags = SYS_MM_MEM_PERM_RW;

		file_offset = mod->segment[idx].file_offset;
		if (size_mul_overflow(mod->segment[idx].flags.r.length, PAGE_SZ, &size)) {
			ret = -EOVERFLOW;
			goto err;
		}

		/* Reject segments that would read outside the loaded library image. */
		if (file_offset > lib_size || size > lib_size - file_offset) {
			tr_err(&lib_manager_tr,
			       "segment %d out of bounds: file_offset %#zx, size %#zx, total %#zx",
			       idx, file_offset, size, lib_size);
			ret = -ENOSPC;
			goto err;
		}

		src = UINT_TO_POINTER(file_offset + load_offset);
		va_base = (void __sparse_cache *)UINT_TO_POINTER(mod->segment[idx].v_base_addr);
		ret = lib_manager_load_data_from_storage(va_base, src, size, flags);
		if (ret < 0)
			goto err;
	}

	return 0;

err:
	for (--idx; idx >= 0; --idx) {
		if (!mod->segment[idx].flags.r.load)
			continue;

		va_base = (void __sparse_cache *)UINT_TO_POINTER(mod->segment[idx].v_base_addr);
		size = mod->segment[idx].flags.r.length * PAGE_SZ;
		sys_mm_drv_unmap_region((__sparse_force void *)va_base, size);
	}

	return ret;
}

__cold static int lib_manager_unload_module(const struct sof_man_module *const mod)
{
	void __sparse_cache *va_base;
	size_t size;
	uint32_t idx;
	int ret;

	assert_can_be_cold();

	for (idx = 0; idx < ARRAY_SIZE(mod->segment); ++idx) {
		if (!mod->segment[idx].flags.r.load)
			continue;

		va_base = (void __sparse_cache *)UINT_TO_POINTER(mod->segment[idx].v_base_addr);
		size = mod->segment[idx].flags.r.length * PAGE_SZ;
		ret = sys_mm_drv_unmap_region((__sparse_force void *)va_base, size);
		if (ret < 0)
			return ret;
	}

	return 0;
}

#ifdef CONFIG_LIBCODE_MODULE_SUPPORT
/* There are modules marked as lib_code. This is code shared between several modules inside
 * the library. Load all lib_code modules with first none lib_code module load.
 */
static int lib_manager_load_libcode_modules(const uint32_t module_id)
{
	const struct sof_man_fw_desc *const desc = lib_manager_get_library_manifest(module_id);
	struct ext_library *const ext_lib = ext_lib_get();
	const struct sof_man_module *module_entry = (struct sof_man_module *)
		((char *)desc + SOF_MAN_MODULE_OFFSET(0));
	const uint32_t lib_id = LIB_MANAGER_GET_LIB_ID(module_id);
	int ret, idx;

	if (++ext_lib->mods_exec_load_cnt > 1)
		return 0;

	for (idx = 0; idx < desc->header.num_module_entries; ++idx, ++module_entry) {
		if (module_entry->type.lib_code) {
			ret = lib_manager_load_module(desc,
						      lib_id << LIB_MANAGER_LIB_ID_SHIFT | idx,
						      module_entry);
			if (ret < 0)
				goto err;
		}
	}

	return 0;

err:
	for (--idx, --module_entry; idx >= 0; --idx, --module_entry) {
		if (module_entry->type.lib_code) {
			ret = lib_manager_unload_module(module_entry);
			if (ret < 0)
				goto err;
		}
	}

	return ret;
}

/* There are modules marked as lib_code. This is code shared between several modules inside
 * the library. Unload all lib_code modules with last none lib_code module unload.
 */
static int lib_manager_unload_libcode_modules(const uint32_t module_id)
{
	const struct sof_man_fw_desc *const desc = lib_manager_get_library_manifest(module_id);
	const struct sof_man_module *module_entry = (struct sof_man_module *)
		((char *)desc + SOF_MAN_MODULE_OFFSET(0));
	struct ext_library *const ext_lib = ext_lib_get();
	int ret, idx;

	if (--ext_lib->mods_exec_load_cnt > 0)
		return 0;

	for (idx = 0; idx < desc->header.num_module_entries; ++idx, ++module_entry) {
		if (module_entry->type.lib_code) {
			ret = lib_manager_unload_module(module_entry);
			if (ret < 0)
				return ret;
		}
	}

	return 0;
}
#endif /* CONFIG_LIBCODE_MODULE_SUPPORT */

void lib_manager_get_instance_bss_address(uint32_t instance_id,
					  const struct sof_man_module *mod,
					  void __sparse_cache **va_addr, size_t *size)
{
	/* mod->instance_max_count should never be 0, assume 1 if that happens */
	unsigned int inst_cnt = mod->instance_max_count ? : 1;

	*size = mod->segment[SOF_MAN_SEGMENT_BSS].flags.r.length / inst_cnt *
		PAGE_SZ;
	size_t inst_offset = *size * instance_id;
	*va_addr = (void __sparse_cache *)(mod->segment[SOF_MAN_SEGMENT_BSS].v_base_addr +
					   inst_offset);

	tr_dbg(&lib_manager_tr, "instance_bss_size: %#zx, pointer: %p", *size,
	       (__sparse_force void *)*va_addr);
}

__cold static int lib_manager_allocate_module_instance(uint32_t instance_id, uint32_t is_pages,
						       const struct sof_man_module *mod)
{
	size_t bss_size;
	void __sparse_cache *va_base;

	assert_can_be_cold();

	lib_manager_get_instance_bss_address(instance_id, mod, &va_base, &bss_size);

	if ((is_pages * PAGE_SZ) > bss_size) {
		tr_err(&lib_manager_tr, "invalid is_pages: %u, required: %u",
		       is_pages, bss_size / PAGE_SZ);
		return -ENOMEM;
	}

	/*
	 * Map bss memory and clear it.
	 */
	if (sys_mm_drv_map_region((__sparse_force void *)va_base, POINTER_TO_UINT(NULL),
				  bss_size, SYS_MM_MEM_PERM_RW) < 0)
		return -ENOMEM;

	memset((__sparse_force void *)va_base, 0, bss_size);

	return 0;
}

static int lib_manager_free_module_instance(uint32_t instance_id, const struct sof_man_module *mod)
{
	size_t bss_size;
	void __sparse_cache *va_base;

	lib_manager_get_instance_bss_address(instance_id, mod, &va_base, &bss_size);
	/*
	 * Unmap bss memory.
	 */
	return sys_mm_drv_unmap_region((__sparse_force void *)va_base, bss_size);
}

/*
 * \brief Allocate module
 *
 * param[in] mod - module manifest
 * param[in] ipc_config - audio component base configuration from IPC at creation
 * param[in] ipc_specific_config - ipc4 base configuration
 *
 * Function is responsible to allocate module in available free memory and assigning proper address.
 */
__cold static uintptr_t lib_manager_allocate_module(const struct sof_man_fw_desc *const desc,
						    const struct sof_man_module *mod,
						    const struct comp_ipc_config *ipc_config,
						    const void *ipc_specific_config)
{
	const struct ipc4_base_module_cfg *base_cfg = ipc_specific_config;
	const uint32_t module_id = IPC4_MOD_ID(ipc_config->id);
	int ret;

	assert_can_be_cold();

	tr_dbg(&lib_manager_tr, "mod_id: %#x", ipc_config->id);

	if (module_is_llext(mod))
		return llext_manager_allocate_module(ipc_config, ipc_specific_config);

	ret = lib_manager_load_module(desc, module_id, mod);
	if (ret < 0)
		return 0;

#ifdef CONFIG_LIBCODE_MODULE_SUPPORT
	ret = lib_manager_load_libcode_modules(module_id);
	if (ret < 0)
		goto err;
#endif /* CONFIG_LIBCODE_MODULE_SUPPORT */

	ret = lib_manager_allocate_module_instance(IPC4_INST_ID(ipc_config->id), base_cfg->is_pages,
						   mod);
	if (ret < 0) {
		tr_err(&lib_manager_tr, "module allocation failed: %d", ret);
#ifdef CONFIG_LIBCODE_MODULE_SUPPORT
		lib_manager_unload_libcode_modules(module_id);
#endif /* CONFIG_LIBCODE_MODULE_SUPPORT */
		goto err;
	}
	return mod->entry_point;

err:
	lib_manager_unload_module(mod);
	return 0;
}

/*
 * \brief Free module
 *
 * param[in] component_id - component id coming from ipc config. This function reguires valid
 * lib_id and module_id fields of component id.
 *
 * Function is responsible to free module resources in HP memory.
 */
__cold int z_impl_lib_manager_free_module(const uint32_t component_id)
{
	const struct sof_man_module *mod;
	const uint32_t module_id = IPC4_MOD_ID(component_id);
	int ret;

	assert_can_be_cold();

	tr_dbg(&lib_manager_tr, "mod_id: %#x", component_id);

	const struct lib_manager_mod_ctx *const ctx = lib_manager_get_mod_ctx(module_id);

	/* component_id can come from a user thread via the system call */
	if (!ctx) {
		tr_err(&lib_manager_tr, "no library for mod_id %#x", component_id);
		return -EINVAL;
	}

	if (ctx->load_type == SOF_MAN_MOD_TYPE_LLEXT ||
	    ctx->load_type == SOF_MAN_MOD_TYPE_LLEXT_AUX)
		return llext_manager_free_module(component_id);

	mod = lib_manager_get_module_manifest(module_id);
	if (!mod) {
		tr_err(&lib_manager_tr, "failed to get module descriptor");
		return -EINVAL;
	}

	ret = lib_manager_unload_module(mod);
	if (ret < 0)
		return ret;

#ifdef CONFIG_LIBCODE_MODULE_SUPPORT
	ret = lib_manager_unload_libcode_modules(module_id);
	if (ret < 0)
		return ret;
#endif /* CONFIG_LIBCODE_MODULE_SUPPORT */

	ret = lib_manager_free_module_instance(IPC4_INST_ID(component_id), mod);
	if (ret < 0) {
		tr_err(&lib_manager_tr, "free module instance failed: %d", ret);
		return ret;
	}
	return 0;
}

#else /* CONFIG_MM_DRV */

#define PAGE_SZ		4096 /* equals to MAN_PAGE_SIZE used by rimage */

static uintptr_t lib_manager_allocate_module(const struct sof_man_fw_desc *const desc,
					const struct comp_ipc_config *ipc_config,
					const void *ipc_specific_config, const void **buildinfo)
{
	tr_err(&lib_manager_tr, "Dynamic module allocation is not supported");
	return 0;
}

static int z_impl_lib_manager_free_module(const uint32_t component_id)
{
	/* Since we cannot allocate the freeing is not considered to be an error */
	tr_warn(&lib_manager_tr, "Dynamic module freeing is not supported");
	return 0;
}
#endif /* CONFIG_MM_DRV */

void lib_manager_init(void)
{
	struct sof *sof = sof_get();

	if (!sof->ext_library)
		sof->ext_library = &loader_ext_lib;
}

const struct sof_man_fw_desc *lib_manager_get_library_manifest(int module_id)
{
	struct lib_manager_mod_ctx *ctx = lib_manager_get_mod_ctx(module_id);
	uint8_t *buffptr = ctx ? ctx->base_addr : NULL;

	if (!buffptr)
		return NULL;
	return (struct sof_man_fw_desc *)(buffptr + SOF_MAN_ELF_TEXT_OFFSET);
}

__cold static void lib_manager_update_sof_ctx(void *base_addr, uint32_t lib_id)
{
	struct ext_library *_ext_lib = ext_lib_get();
	/* Never freed, will panic if fails */
	struct lib_manager_mod_ctx *ctx = rzalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
						  sizeof(*ctx));

	assert_can_be_cold();

	if (!ctx) {
		tr_err(&lib_manager_tr, "allocation failed");
		k_panic();
	}

	ctx->base_addr = base_addr;
	ctx->load_type = SOF_MAN_MOD_TYPE_MODULE;

	_ext_lib->desc[lib_id] = ctx;
	/* TODO: maybe need to call dcache_writeback here? */
}

const struct sof_man_module *lib_manager_get_module_manifest(const uint32_t module_id)
{
	const uint32_t entry_index = LIB_MANAGER_GET_MODULE_INDEX(module_id);
	const struct lib_manager_mod_ctx *const ctx = lib_manager_get_mod_ctx(module_id);
	const struct sof_man_fw_desc *desc;

	if (!ctx || !ctx->base_addr)
		return NULL;

	desc = (const struct sof_man_fw_desc *)((const char *)ctx->base_addr +
							      SOF_MAN_ELF_TEXT_OFFSET);

	if (entry_index >= desc->header.num_module_entries) {
		tr_err(&lib_manager_tr, "Entry index %d out of bounds.", entry_index);
		return NULL;
	}

	return (const struct sof_man_module *)((const char *)desc +
					       SOF_MAN_MODULE_OFFSET(entry_index));
}

/**
 * \brief Starts system agent and returns module interface into agent_interface variable.
 *
 * \param[in] drv - Pointer to the component driver structure.
 * \param[in] config - Pointer to component ipc config structure
 * \param[in] args - Pointer to components' ipc configuration arguments.
 * \param[in] module_entry_point - Entry point address of the module.
 * \param[in] agent - Function pointer to the system agent start function.
 * \param[out] agent_interface - Pointer to store the module interface returned by the system agent.
 * \param[out] userspace - Pointer to store the userspace module proxy context.
 * \param[out] ops - Pointer to store pointer to the module interface structure.
 *
 * \return Error code returned by the system agent, 0 on success.
 */
__cold static int lib_manager_start_agent(const struct comp_driver *drv,
					  const struct comp_ipc_config *config,
					  const struct sof_man_module *mod_manifest,
					  const struct ipc_config_process *args,
					  const uintptr_t module_entry_point,
					  const system_agent_start_fn agent,
					  const void **agent_interface,
					  struct userspace_context **userspace,
					  const struct module_interface **ops)
{
	struct system_agent_params agent_params;
	void __sparse_cache *module_bss;
	size_t module_bss_size;
	byte_array_t mod_cfg;
	int ret = 0;

	assert_can_be_cold();

	mod_cfg.data = (uint8_t *)args->data;
	/* Intel modules expects DW size here */
	mod_cfg.size = args->size >> 2;

	agent_params.entry_point = module_entry_point;
	agent_params.module_id = IPC4_MOD_ID(config->id);
	agent_params.instance_id = IPC4_INST_ID(config->id);
	agent_params.core_id = config->core;
#if !CONFIG_ZEPHYR_LOG
	agent_params.log_handle = (uint32_t)drv->tctx;
#endif
	agent_params.mod_cfg = &mod_cfg;
	lib_manager_get_instance_bss_address(agent_params.instance_id, mod_manifest,
					     &module_bss, &module_bss_size);
	agent_params.module_bss = (__sparse_force void *)module_bss;
	agent_params.module_bss_size = module_bss_size;

#if CONFIG_SOF_USERSPACE_PROXY
	/* If drv->user_heap is allocated, it means the module is userspace. */
	if (drv->user_heap) {
		ret = userspace_proxy_create(userspace, drv, mod_manifest, agent, &agent_params,
					     agent_interface, ops);
		if (ret)
			tr_err(&lib_manager_tr, "userspace_proxy_create failed! %d", ret);
	} else
#endif /* CONFIG_SOF_USERSPACE_PROXY */
	if (agent) {
		ret = agent(&agent_params, agent_interface);
		if (ret)
			tr_err(&lib_manager_tr, "System agent start failed %d!", ret);
	}

	return ret;
}

enum buildinfo_mod_type { MOD_TYPE_INVALID, MOD_TYPE_IADK, MOD_TYPE_LMDK, MOD_TYPE_LLEXT };

/**
 * \brief Get module type based on its build information.
 *
 * \param[in] desc - Pointer to the firmware descriptor containing module information.
 * \param[in] mod - Pointer to the module manifest structure.
 *
 * \return The type of the module as an enum value.
 */
__cold static enum buildinfo_mod_type
lib_manager_get_module_type(const struct sof_man_fw_desc *const desc,
			    const struct sof_man_module *mod)
{
	const struct sof_module_api_build_info *const build_info =
		(const struct sof_module_api_build_info *)((const char *)desc -
		SOF_MAN_ELF_TEXT_OFFSET + mod->segment[SOF_MAN_SEGMENT_TEXT].file_offset);
	const size_t lib_size = (size_t)desc->header.preload_page_count * PAGE_SZ;
	const uint32_t text_off = mod->segment[SOF_MAN_SEGMENT_TEXT].file_offset;

	assert_can_be_cold();

	/*
	 * llext modules store build info structure in separate section which is not accessible now.
	 */
	if (module_is_llext(mod))
		return MOD_TYPE_LLEXT;

	/*
	 * build_info is derived from a manifest-supplied file_offset; bound it
	 * against the library image size before dereferencing so a crafted
	 * offset cannot read outside the library buffer.
	 */
	if (text_off > lib_size || lib_size - text_off < sizeof(*build_info)) {
		tr_err(&lib_manager_tr, "Invalid TEXT file_offset %u, lib_size %zu",
		       text_off, lib_size);
		return MOD_TYPE_INVALID;
	}

	tr_info(&lib_manager_tr, "Module API version: %u.%u.%u, format: 0x%x",
		build_info->api_version_number.fields.major,
		build_info->api_version_number.fields.middle,
		build_info->api_version_number.fields.minor,
		build_info->format);

	/* Check if module is IADK */
	if (IS_ENABLED(CONFIG_INTEL_MODULES) &&
	    build_info->format == IADK_MODULE_API_BUILD_INFO_FORMAT &&
	    (build_info->api_version_number.full == IADK_MODULE_API_CURRENT_VERSION ||
	     build_info->api_version_number.full == IADK_MODULE_API_VERSION_4_5_0)) {
		return MOD_TYPE_IADK;
	} else {
		/* Check if module is NOT native */
		if (build_info->format != SOF_MODULE_API_BUILD_INFO_FORMAT ||
		    build_info->api_version_number.full != SOF_MODULE_API_CURRENT_VERSION) {
			tr_err(&lib_manager_tr, "Unsupported module API version");
			return MOD_TYPE_INVALID;
		}

		return MOD_TYPE_LMDK;
	}
}

/* Error path resource freeing */
static void lib_manager_mod_free_priv(const struct comp_driver *drv,
				      const struct comp_ipc_config *config,
				      struct userspace_context *userspace)
{
#if CONFIG_SOF_USERSPACE_PROXY
	if (userspace)
		userspace_proxy_destroy(drv, userspace);
#endif /* CONFIG_SOF_USERSPACE_PROXY */
	lib_manager_free_module(config->id);
}

__cold int lib_manager_mod_create_priv(const struct comp_driver *drv,
				       const struct comp_ipc_config *config,
				       const void *spec, void **adapter_priv,
				       struct userspace_context **userspace)
{
	const struct sof_man_fw_desc *const desc = lib_manager_get_library_manifest(config->id);
	const struct ipc_config_process *args = (const struct ipc_config_process *)spec;
	const uint32_t entry_index = LIB_MANAGER_GET_MODULE_INDEX(config->id);
	const struct module_interface *ops = NULL;
	const struct sof_man_module *mod;
	system_agent_start_fn agent;
	const void **agent_iface;
	int ret;

	assert_can_be_cold();

#ifdef CONFIG_SOF_USERSPACE_PROXY
	if (drv->user_heap && config->proc_domain != COMP_PROCESSING_DOMAIN_DP) {
		tr_err(&lib_manager_tr, "Userspace supports only DP modules.");
		return -EOPNOTSUPP;
	}
#endif

	tr_dbg(&lib_manager_tr, "start");
	if (!desc) {
		tr_err(&lib_manager_tr, "Error: Couldn't find loadable module with id %u.",
		       config->id);
		return -ENOENT;
	}

	if (entry_index >= desc->header.num_module_entries) {
		tr_err(&lib_manager_tr, "Entry index %u out of bounds.", entry_index);
		return -EINVAL;
	}

	mod = (const struct sof_man_module *)
		((const uint8_t *)desc + SOF_MAN_MODULE_OFFSET(entry_index));

	const uintptr_t module_entry_point = lib_manager_allocate_module(desc, mod, config,
									 args->data);

	if (!module_entry_point) {
		tr_err(&lib_manager_tr, "lib_manager_allocate_module() failed!");
		return -ENOENT;
	}

	switch (lib_manager_get_module_type(desc, mod)) {
	case MOD_TYPE_LLEXT:
		agent = NULL;
		ops = (const struct module_interface *)module_entry_point;
		agent_iface = NULL;
		break;
	case MOD_TYPE_LMDK:
		agent = &native_system_agent_start;
		agent_iface = (const void **)&ops;
		break;
#if CONFIG_INTEL_MODULES
	case MOD_TYPE_IADK:
		agent = &system_agent_start;
		ops = &processing_module_adapter_interface;
		agent_iface = (const void **)adapter_priv;
		break;
#endif
	case MOD_TYPE_INVALID:
	default:
		ret = -EINVAL;
		goto err;
	}

	if (agent || IS_ENABLED(CONFIG_SOF_USERSPACE_PROXY)) {
		/* At this point module resources are allocated and it is moved to L2 memory. */
		ret = lib_manager_start_agent(drv, config, mod, args, module_entry_point, agent,
					      agent_iface, userspace, &ops);
		if (ret)
			goto err;
	}

	ret = comp_set_adapter_ops(drv, ops);
	if (ret < 0)
		goto err;

	return 0;

err:
	lib_manager_mod_free_priv(drv, config, *userspace);
	return ret;
}

#ifdef CONFIG_USERSPACE
#include <zephyr/internal/syscall_handler.h>
#include <sof/userspace/syscall_caller.h>

static int z_vrfy_lib_manager_free_module(const uint32_t component_id)
{
#if CONFIG_SOF_USERSPACE_LL
#ifdef CONFIG_SOF_USERSPACE_SYSCALL_CALLER_CHECK
	/*
	 * ipc_thread_user() reads a user-writable table, so it cannot
	 * identify the caller. Use the kernel-only registry instead.
	 */
	SOF_SYSCALL_CALLER_CHECK(SOF_SYSUSER_IPC);
#else
	K_OOPS(k_current_get() != ipc_thread_user(cpu_get_id()));
#endif
	return z_impl_lib_manager_free_module(component_id);
#else
	ARG_UNUSED(component_id);
	return 0;
#endif
}
#include <zephyr/syscalls/lib_manager_free_module_mrsh.c>

#endif /* CONFIG_USERSPACE */

/*
 * \brief Load module code, allocate its instance and create a module adapter component.
 * \param[in] drv - component driver pointer.
 * \param[in] config - component ipc descriptor pointer.
 * \param[in] spec - passdowned data from driver.
 *
 * \return: a pointer to newly created module adapter component on success. NULL on error.
 */
__cold static struct comp_dev *lib_manager_module_create(const struct comp_driver *drv,
							 const struct comp_ipc_config *config,
							 const void *spec)
{
	struct userspace_context *userspace = NULL;
	void *adapter_priv = NULL;
	struct comp_dev *dev;

	assert_can_be_cold();

	if (config->proc_domain == COMP_PROCESSING_DOMAIN_DP ||
	    !IS_ENABLED(CONFIG_SOF_USERSPACE_LL)) {
		int ret = lib_manager_mod_create_priv(drv, config, spec, &adapter_priv,
						      &userspace);

		if (ret < 0)
			return NULL;
	}

	dev = module_adapter_new_ext(drv, config, spec, adapter_priv, userspace);
	if (!dev)
		goto err;

	return dev;

err:
	lib_manager_mod_free_priv(drv, config, userspace);
	return NULL;
}

__cold static void lib_manager_module_free(struct comp_dev *dev)
{
	uint32_t component_id = dev->ipc_config.id;
#if CONFIG_SOF_USERSPACE_PROXY
	const struct comp_driver *drv = dev->drv;
	struct userspace_context *userspace = comp_mod(dev)->user_ctx;
#endif /* CONFIG_SOF_USERSPACE_PROXY */
	int ret;

	assert_can_be_cold();

	/* This call invalidates dev, mod and config pointers! */
	module_adapter_free(dev);

#if CONFIG_SOF_USERSPACE_PROXY
	/* The DP thread is terminated now, so the memory domain of the module can go. */
	if (userspace)
		userspace_proxy_destroy(drv, userspace);
#endif /* CONFIG_SOF_USERSPACE_PROXY */

	/* Free module resources allocated in L2 memory. */
	ret = lib_manager_free_module(component_id);
	if (ret < 0)
		tr_err(&lib_manager_tr, "lib_manager_free_module() failed!");
}

static void lib_manager_prepare_module_adapter(struct comp_driver *drv, const struct sof_uuid *uuid)
{
	drv->type = SOF_COMP_MODULE_ADAPTER;
	drv->uid_cp = *uuid;
	drv->uid = &drv->uid_cp;
#if !CONFIG_ZEPHYR_LOG
	drv->tctx = &lib_manager_tr;
#endif
	drv->ops.create = lib_manager_module_create;
	drv->ops.prepare = module_adapter_prepare;
	drv->ops.params = module_adapter_params;
	drv->ops.copy = module_adapter_copy;
#if CONFIG_IPC_MAJOR_3
	drv->ops.cmd = module_adapter_cmd;
#endif
	drv->ops.trigger = module_adapter_trigger;
	drv->ops.reset = module_adapter_reset;
	drv->ops.free = lib_manager_module_free;
	drv->ops.set_large_config = module_set_large_config;
	drv->ops.get_large_config = module_get_large_config;
	drv->ops.get_attribute = module_adapter_get_attribute;
	drv->ops.set_attribute = module_adapter_set_attribute;
	drv->ops.bind = module_adapter_bind;
	drv->ops.unbind = module_adapter_unbind;
	drv->ops.get_total_data_processed = module_adapter_get_total_data_processed;
	drv->ops.dai_get_hw_params = module_adapter_get_hw_params;
	drv->ops.position = module_adapter_position;
	drv->ops.dai_ts_config = module_adapter_ts_config_op;
	drv->ops.dai_ts_start = module_adapter_ts_start_op;
	drv->ops.dai_ts_stop = module_adapter_ts_stop_op;
	drv->ops.dai_ts_get = module_adapter_ts_get_op;
}

__cold int lib_manager_register_module(const uint32_t component_id)
{
	const struct sof_man_module *mod = lib_manager_get_module_manifest(component_id);
	const struct sof_uuid *uid = (struct sof_uuid *)&mod->uuid;
	struct comp_driver_info *new_drv_info;
	struct k_heap *drv_heap = NULL;
	struct comp_driver *drv = NULL;
	int ret = -ENOMEM;

	assert_can_be_cold();

	if (!mod) {
		tr_err(&lib_manager_tr, "Error: Couldn't find loadable module with id %u.",
		       component_id);
		return -ENOENT;
	}

	/* allocate new comp_driver_info */
	new_drv_info = rmalloc(SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
			       sizeof(struct comp_driver_info));

	if (!new_drv_info) {
		tr_err(&lib_manager_tr, "failed to allocate comp_driver_info");
		return -ENOMEM;
	}

#if CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP
	if (mod->type.user_mode) {
		drv_heap = module_driver_heap_init();
		if (!drv_heap) {
			tr_err(&lib_manager_tr, "failed to allocate driver heap!");
			goto cleanup;
		}
	}
#else
	drv_heap = sof_sys_user_heap_get();
#endif /* CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP */

#if CONFIG_SOF_USERSPACE_LL && !CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP
	/*
	 * LL user threads read the driver, but the kernel calls its ops, for
	 * example to create DP modules, so user threads must not be able to
	 * write it. The kernel does not allocate from the LL user heap
	 * either. Loadable drivers are never unregistered, so the kernel RO
	 * area of the LL region, which is never freed, fits.
	 */
	drv = zephyr_ll_karea_alloc(ZEPHYR_LL_KAREA_RO, SOF_MEM_FLAG_COHERENT,
				    sizeof(struct comp_driver), 0);
#else
	drv = sof_heap_alloc(drv_heap, SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_COHERENT,
			     sizeof(struct comp_driver), 0);
#endif
	if (!drv) {
		tr_err(&lib_manager_tr, "failed to allocate comp_driver");
		goto cleanup;
	}

	memset(drv, 0, sizeof(*drv));
	drv->user_heap = drv_heap;

	lib_manager_prepare_module_adapter(drv, uid);

	/* Fill the new_drv_info structure with already known parameters */
	new_drv_info->drv = drv;
	new_drv_info->adapter_ops = &drv->adapter_ops;

	/* Register new driver in the list */
	ret = comp_register(new_drv_info);

cleanup:
	if (ret < 0) {
		rfree(new_drv_info);
		/* with LL, drv is in a kernel area, which is never freed */
#if !CONFIG_SOF_USERSPACE_LL || CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP
		sof_heap_free(drv_heap, drv);
#endif
#if CONFIG_SOF_USERSPACE_USE_DRIVER_HEAP
		/* only a driver heap of its own, never the shared user heap */
		module_driver_heap_remove(drv_heap);
#endif
	}

	return ret;
}

__cold static int lib_manager_dma_buffer_alloc(struct lib_manager_dma_ext *dma_ext,
					       uint32_t size)
{
	assert_can_be_cold();

	/*
	 * allocate new buffer: this is the actual DMA buffer but we
	 * traditionally allocate a cached address for it
	 */
	dma_ext->dma_addr = (uintptr_t)rballoc_align(SOF_MEM_FLAG_COHERENT | SOF_MEM_FLAG_DMA, size,
						     dma_ext->addr_align);
	if (!dma_ext->dma_addr) {
		tr_err(&lib_manager_tr, "alloc failed");
		return -ENOMEM;
	}

	tr_dbg(&lib_manager_tr, "address: %#lx, size: %u", dma_ext->dma_addr, size);

	return 0;
}

/**
 * \brief Start, init and alloc DMA and buffer used by loader.
 *
 * \return 0 on success, error code otherwise.
 */
__cold static int lib_manager_dma_init(struct lib_manager_dma_ext *dma_ext, uint32_t dma_id)
{
	int chan_index;

	assert_can_be_cold();

	/* Initialize dma_ext with zeros */
	memset(dma_ext, 0, sizeof(struct lib_manager_dma_ext));
	/* request DMA in the dir HMEM->LMEM */
	dma_ext->dma = sof_dma_get(SOF_DMA_DIR_HMEM_TO_LMEM, 0, SOF_DMA_DEV_HOST,
				   SOF_DMA_ACCESS_EXCLUSIVE);
	if (!dma_ext->dma) {
		tr_err(&lib_manager_tr, "dma_ext->dma = NULL");
		return -ENODEV;
	}

	/*
	 * use the sof_dma API: user threads can write dma[], so the Zephyr
	 * DMA API must not be called on dma->z_dev here
	 */
	chan_index = sof_dma_request_channel(dma_ext->dma, dma_id);
	if (chan_index < 0)
		return chan_index;

	dma_ext->chan = chan_index;

	return 0;
}

/**
 * \brief Stop, deinit and free DMA and buffer used by loader.
 *
 * \return 0 on success, error code otherwise.
 */

static int lib_manager_dma_deinit(struct lib_manager_dma_ext *dma_ext, uint32_t dma_id)
{
	if (dma_ext->dma) {
		sof_dma_release_channel(dma_ext->dma, dma_id);
		sof_dma_put(dma_ext->dma);
	}
	return 0;
}

__cold static int lib_manager_load_data_from_host(struct lib_manager_dma_ext *dma_ext,
						  uint32_t size)
{
	uint64_t timeout = k_ms_to_cyc_ceil64(200);
	struct dma_status stat;
	int ret;

	assert_can_be_cold();

	/* Wait till whole data acquired with timeout of 200ms */
	timeout += sof_cycle_get_64();

	for (;;) {
		ret = sof_dma_get_status(dma_ext->dma, dma_ext->chan, &stat);
		if (ret < 0 || stat.pending_length >= size)
			return ret;

		if (sof_cycle_get_64() > timeout)
			break;

		k_usleep(100);
	}

	tr_err(&lib_manager_tr, "timeout during DMA transfer");
	return -ETIMEDOUT;
}

__cold static int lib_manager_store_data(struct lib_manager_dma_ext *dma_ext,
					 void __sparse_cache *dst_addr, uint32_t dst_size)
{
	uint32_t copied_bytes = 0;

	assert_can_be_cold();

	while (copied_bytes < dst_size) {
		uint32_t bytes_to_copy;
		int ret;

		if ((dst_size - copied_bytes) > MAN_MAX_SIZE_V1_8)
			bytes_to_copy = MAN_MAX_SIZE_V1_8;
		else
			bytes_to_copy = dst_size - copied_bytes;

		ret = lib_manager_load_data_from_host(dma_ext, bytes_to_copy);
		if (ret < 0)
			return ret;

		memcpy_s((__sparse_force uint8_t *)dst_addr + copied_bytes, bytes_to_copy,
			 (void *)dma_ext->dma_addr, bytes_to_copy);
		copied_bytes += bytes_to_copy;
		sof_dma_reload(dma_ext->dma, dma_ext->chan, bytes_to_copy);
	}

	return 0;
}

__cold static void __sparse_cache *lib_manager_allocate_store_mem(uint32_t size,
								  uint32_t attribs)
{
	void __sparse_cache *local_add;
#if CONFIG_L3_HEAP
	uint32_t flags = SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_L3 | SOF_MEM_FLAG_DMA;
#else
	uint32_t flags = SOF_MEM_FLAG_KERNEL | SOF_MEM_FLAG_DMA;
#endif

	uint32_t addr_align = PAGE_SZ;

	assert_can_be_cold();

	/* allocate new buffer: cached alias */
	local_add = (__sparse_force void __sparse_cache *)rballoc_align(flags, size, addr_align);

	if (!local_add) {
		tr_err(&lib_manager_tr, "alloc failed");
		return NULL;
	}

	return local_add;
}

__cold static int lib_manager_store_library(struct lib_manager_dma_ext *dma_ext,
					    const void __sparse_cache *man_buffer,
					    uint32_t lib_id, struct auth_api_ctx *auth_ctx)
{
	void __sparse_cache *library_base_address;
	const struct sof_man_fw_desc *man_desc = (struct sof_man_fw_desc *)
		((__sparse_force uint8_t *)man_buffer + SOF_MAN_ELF_TEXT_OFFSET);
	int ret;

	assert_can_be_cold();

	/* Zephyr UINT_MAX is explicitly 32 bits, and so is preload_page_count */
	if (man_desc->header.preload_page_count >= UINT_MAX / PAGE_SZ) {
		tr_err(&lib_manager_tr, "Invalid preload page count %u.",
		       man_desc->header.preload_page_count);
		return -EINVAL;
	}

	uint32_t preload_size = man_desc->header.preload_page_count * PAGE_SZ;

	/*
	 * The module manifest structure always has its maximum size regardless of
	 * the actual size of the manifest.
	 */
	if (preload_size < MAN_MAX_SIZE_V1_8) {
		tr_err(&lib_manager_tr, "Invalid preload_size value %x.", preload_size);
		return -EINVAL;
	}

	/*
	 * num_module_entries comes from the same host-supplied manifest and every
	 * consumer of this library walks the entry array with it:
	 * basefw_vendor_modules_info_get(), enable_performance_counters() and
	 * lib_manager_load_modules() all index it without a bound of their own.
	 * Require the array to fit in the image being loaded, which is the check
	 * llext_manager_mod_init() applies, but only to LLEXT libraries and only
	 * after lib_manager_update_sof_ctx() has published the manifest.
	 */
	if (man_desc->header.num_module_entries >
	    (preload_size - SOF_MAN_ELF_TEXT_OFFSET - SOF_MAN_MODULE_OFFSET(0)) /
	    sizeof(struct sof_man_module)) {
		tr_err(&lib_manager_tr, "Invalid module entry count %u.",
		       man_desc->header.num_module_entries);
		return -EINVAL;
	}

	/*
	 * Prepare storage memory, note: it is never freed, it is assumed, that
	 * this memory is abundant, so we store all loaded modules there
	 * permanently, unloading is unsupported
	 */
	library_base_address = lib_manager_allocate_store_mem(preload_size, 0);
	if (!library_base_address)
		return -ENOMEM;

	tr_dbg(&lib_manager_tr, "pointer: %p", (__sparse_force void *)library_base_address);

#if CONFIG_LIBRARY_AUTH_SUPPORT
	/* AUTH_PHASE_FIRST - checks library manifest only. */
	ret = lib_manager_auth_proc((__sparse_force const void *)man_buffer,
				    MAN_MAX_SIZE_V1_8, AUTH_PHASE_FIRST, auth_ctx);
	if (ret < 0) {
		rfree((__sparse_force void *)library_base_address);
		return ret;
	}
#endif /* CONFIG_LIBRARY_AUTH_SUPPORT */

	/* Copy data from temp_mft_buf to destination memory (pointed by library_base_address) */
	memcpy_s((__sparse_force void *)library_base_address, MAN_MAX_SIZE_V1_8,
		 (__sparse_force const void *)man_buffer, MAN_MAX_SIZE_V1_8);

	/* Copy remaining library part into storage buffer */
	ret = lib_manager_store_data(dma_ext, (uint8_t __sparse_cache *)library_base_address +
				     MAN_MAX_SIZE_V1_8, preload_size - MAN_MAX_SIZE_V1_8);
	if (ret < 0) {
		rfree((__sparse_force void *)library_base_address);
		return ret;
	}

	/* Writeback entire library to ensure it's visible to other cores */
	sys_cache_data_flush_range((__sparse_force void *)library_base_address, preload_size);

#if CONFIG_LIBRARY_AUTH_SUPPORT
	/* AUTH_PHASE_LAST - do final library authentication checks */
	ret = lib_manager_auth_proc((__sparse_force void *)library_base_address,
				    preload_size - MAN_MAX_SIZE_V1_8, AUTH_PHASE_LAST, auth_ctx);
	if (ret < 0) {
		rfree((__sparse_force void *)library_base_address);
		return ret;
	}
#endif /* CONFIG_LIBRARY_AUTH_SUPPORT */

	/* Now update sof context with new library */
	lib_manager_update_sof_ctx((__sparse_force void *)library_base_address, lib_id);

	return 0;
}

__cold static int lib_manager_setup(uint32_t dma_id)
{
	struct ext_library *_ext_lib = ext_lib_get();
	struct lib_manager_dma_ext *dma_ext;
	struct dma_block_config dma_block_cfg = {
		.block_size = MAN_MAX_SIZE_V1_8,
		.flow_control_mode = 1,
	};
	struct dma_config config = {
		.channel_direction = HOST_TO_MEMORY,
		.source_data_size = sizeof(uint32_t),
		.dest_data_size = sizeof(uint32_t),
		.block_count = 1,
		.head_block = &dma_block_cfg,
	};
	int ret;

	assert_can_be_cold();

	if (_ext_lib->runtime_data)
		return 0;

	dma_ext = rzalloc(SOF_MEM_FLAG_KERNEL,
			  sizeof(*dma_ext));
	if (!dma_ext)
		return -ENOMEM;

	ret = lib_manager_dma_init(dma_ext, dma_id);
	if (ret < 0)
		goto err_dma_init;

	ret = sof_dma_get_attribute(dma_ext->dma, DMA_ATTR_BUFFER_ADDRESS_ALIGNMENT,
				    &dma_ext->addr_align);
	if (ret < 0)
		goto err_dma_init;

	ret = lib_manager_dma_buffer_alloc(dma_ext, MAN_MAX_SIZE_V1_8);
	if (ret < 0)
		goto err_dma_buffer;

	dma_block_cfg.dest_address = dma_ext->dma_addr;

#if CONFIG_KCPS_DYNAMIC_CLOCK_CONTROL
	/*
	 * make sure that the DSP is running full speed for the duration of
	 * library loading
	 */
	ret = core_kcps_adjust(cpu_get_id(), CLK_MAX_CPU_HZ / 1000);
	if (ret < 0)
		goto err_dma_buffer;
#endif

	ret = sof_dma_config(dma_ext->dma, dma_ext->chan, &config);
	if (ret < 0)
		goto err_dma;

	ret = sof_dma_start(dma_ext->dma, dma_ext->chan);
	if (ret < 0)
		goto err_dma;

	_ext_lib->runtime_data = dma_ext;

	return 0;

err_dma:
#if CONFIG_KCPS_DYNAMIC_CLOCK_CONTROL
	core_kcps_adjust(cpu_get_id(), -(CLK_MAX_CPU_HZ / 1000));
#endif

err_dma_buffer:
	lib_manager_dma_deinit(dma_ext, dma_id);

err_dma_init:
	rfree(dma_ext);
	return ret;
}

__cold int lib_manager_load_library(uint32_t dma_id, uint32_t lib_id, uint32_t type)
{
	void __sparse_cache *man_tmp_buffer;
	struct lib_manager_dma_ext *dma_ext;
	struct ext_library *_ext_lib;
	int ret, ret2;

	assert_can_be_cold();

	if (type == SOF_IPC4_GLB_LOAD_LIBRARY &&
	    (lib_id == 0 || lib_id >= LIB_MANAGER_MAX_LIBS)) {
		tr_err(&lib_manager_tr, "invalid lib_id: %u", lib_id);
		return -EINVAL;
	}

	lib_manager_init();

	_ext_lib = ext_lib_get();

	if (type == SOF_IPC4_GLB_LOAD_LIBRARY_PREPARE || !_ext_lib->runtime_data) {
		ret = lib_manager_setup(dma_id);
		if (ret)
			return ret;

		if (type == SOF_IPC4_GLB_LOAD_LIBRARY_PREPARE)
			return 0;
	}

	dma_ext = _ext_lib->runtime_data;

	/* allocate temporary manifest buffer */
	man_tmp_buffer = (__sparse_force void __sparse_cache *)
			rballoc_align(SOF_MEM_FLAG_USER | SOF_MEM_FLAG_DMA,
				      MAN_MAX_SIZE_V1_8, CONFIG_MM_DRV_PAGE_SIZE);
	if (!man_tmp_buffer) {
		tr_err(&lib_manager_tr, "failed to allocate manifest buffer");
		ret = -ENOMEM;
		goto cleanup;
	}

	/* Load manifest to temporary buffer. */
	ret = lib_manager_store_data(dma_ext, man_tmp_buffer, MAN_MAX_SIZE_V1_8);
	if (ret < 0)
		goto stop_dma;

#if CONFIG_LIBRARY_AUTH_SUPPORT
	struct auth_api_ctx auth_ctx;
	void *auth_buffer;

	/* Initialize authentication support */
	ret = lib_manager_auth_init(&auth_ctx, &auth_buffer);
	if (ret < 0)
		goto stop_dma;

	ret = lib_manager_store_library(dma_ext, man_tmp_buffer, lib_id, &auth_ctx);

	lib_manager_auth_deinit(&auth_ctx, auth_buffer);
#else
	ret = lib_manager_store_library(dma_ext, man_tmp_buffer, lib_id, NULL);
#endif /* CONFIG_LIBRARY_AUTH_SUPPORT */

stop_dma:
	ret2 = sof_dma_stop(dma_ext->dma, dma_ext->chan);
	if (ret2 < 0) {
		tr_err(&lib_manager_tr, "error stopping DMA: %d", ret);
		if (!ret)
			ret = ret2;
	}

	rfree((__sparse_force void *)man_tmp_buffer);

cleanup:
	rfree((void *)dma_ext->dma_addr);
	lib_manager_dma_deinit(dma_ext, dma_id);
	rfree(dma_ext);
	_ext_lib->runtime_data = NULL;

	uint32_t module_id = lib_id << LIB_MANAGER_LIB_ID_SHIFT;
	const struct sof_man_module *mod = lib_manager_get_module_manifest(module_id);

	if (!ret && mod && module_is_llext(mod))
		/* Auxiliary LLEXT libraries need to be linked upon loading */
		ret = llext_manager_add_library(module_id);

#if CONFIG_KCPS_DYNAMIC_CLOCK_CONTROL
	core_kcps_adjust(cpu_get_id(), -(CLK_MAX_CPU_HZ / 1000));
#endif

	if (!ret)
		tr_info(&lib_manager_tr, "loaded library id: %u", lib_id);
	else
		tr_err(&lib_manager_tr, "failed to load library id: %u, error %d", lib_id, ret);

	return ret;
}

/* Unload an idle LLEXT library, releasing its ELF image and descriptor slot. */
__cold int lib_manager_unload_library(uint32_t lib_id)
{
	struct ext_library *_ext_lib = ext_lib_get();
	struct lib_manager_mod_ctx *ctx;
	uint32_t module_id;
	int ret;

	assert_can_be_cold();

	/* Validate library ID bounds and ensure library table is initialized. */
	if (lib_id == 0 || lib_id >= LIB_MANAGER_MAX_LIBS || !_ext_lib) {
		LOG_ERR("Invalid library id %u (ext_lib %p)", lib_id, _ext_lib);
		return -EINVAL;
	}

	/* Ensure the requested library slot is currently populated. */
	ctx = _ext_lib->desc[lib_id];
	if (!ctx) {
		LOG_ERR("Library id %u is not loaded", lib_id);
		return -ENOENT;
	}

	/* Only LLEXT libraries can be safely unloaded at runtime. */
	module_id = LIB_MANAGER_PACK_LIB_ID(lib_id);
	if (ctx->load_type == SOF_MAN_MOD_TYPE_LLEXT ||
	    ctx->load_type == SOF_MAN_MOD_TYPE_LLEXT_AUX) {
		ret = llext_manager_remove_library(module_id);
		if (ret < 0) {
			LOG_ERR("Failed to remove LLEXT library id %u (mod %#x): %d",
				lib_id, module_id, ret);
			return ret;
		}
	} else {
		LOG_ERR("Unsupported load type %u for unloading library id %u",
			ctx->load_type, lib_id);
		return -ENOTSUP;
	}

	/* Free the cached library binary buffer and descriptor entry. */
	if (ctx->base_addr)
		rfree(ctx->base_addr);

	rfree(ctx);
	_ext_lib->desc[lib_id] = NULL;

	LOG_INF("unloaded library id: %u", lib_id);

	return 0;
}
