// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2020 Intel Corporation. All rights reserved.
//
// Author: Jaroslaw Stelter <jaroslaw.stelter@linux.intel.com>

/*
 * SOF System Agent - register IADK Loadable Library in SOF infrastructure.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sof/lib/string.h>
#include <sof/userspace/userspace_data.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <utilities/array.h>
#include <module/iadk/adsp_error_code.h>
#include <system_service.h>
#include <system_agent_interface.h>
#include <module_initial_settings_concrete.h>
#include <iadk_module_adapter.h>
#include <system_agent.h>
#include <sof/audio/module_adapter/iadk/iadk_execution_context.h>
#include <sof/audio/module_adapter/iadk/iadk_kpb_service.h>
#include <sof/audio/module_adapter/iadk/iadk_timestamping_service.h>
#include <sof/audio/module_adapter/library/native_system_service.h>
#include <sof/audio/module_adapter/library/native_system_agent.h>

using namespace intel_adsp;
using namespace intel_adsp::system;
using namespace dsp_fw;

void* operator new(size_t size, intel_adsp::ModuleHandle *placeholder) throw()
{
	return placeholder;
}

namespace intel_adsp
{
namespace system
{
IadkExecutionContext::IadkExecutionContext(uint32_t resource_id)
	: previous_context_(k_thread_custom_data_get())
{
	k_thread_custom_data_set(UINT_TO_POINTER(resource_id));
}

IadkExecutionContext::~IadkExecutionContext()
{
	k_thread_custom_data_set(previous_context_);
}

/** \brief Create an IADK notification and tag module events with the active identity. */
static AdspErrorCode iadk_system_service_create_notification(struct notification_params *params,
							    uint8_t *notification_buffer,
							    uint32_t notification_buffer_size,
							    struct notification_handle **handle)
{
	AdspErrorCode error = native_system_service_create_notification(
		params, notification_buffer, notification_buffer_size, handle);

	if (error != ADSP_NO_ERROR)
		return error;

	if (params->type == NOTIFICATION_TYPE_MODULE_EVENT_NOTIFICATION) {
		auto *module_event =
			reinterpret_cast<module_event_notification *>(params->payload);

		module_event->module_instance_id =
			static_cast<uint32_t>(POINTER_TO_UINT(k_thread_custom_data_get()));
	}

	return ADSP_NO_ERROR;
}

/* IADK interfaces are C++ objects, not ABI-compatible with native ones: no native fallback */
static AdspErrorCode iadk_system_service_get_interface(enum interface_id id,
						       struct system_service_iface **iface)
{
	if (!iface)
		return ADSP_INVALID_PARAMETERS;

	*iface = NULL;

	if (id == INTERFACE_ID_TIMESTAMPING_SERVICE)
		return GetTimestampingServiceInterface(INTERFACE_VERSION_TIMESTAMPING_SERVICE_V1,
						      iface);

#if CONFIG_COMP_KPB
	if (id == INTERFACE_ID_KPB_SERVICE)
		return GetKpbServiceInterface(INTERFACE_VERSION_KPB_SERVICE_V1, iface);
#endif

	return ADSP_SERVICE_UNAVAILABLE;
}

static AdspErrorCode iadk_system_service_get_interface_versioned(enum interface_id id,
								 uint32_t version,
								 struct system_service_iface **iface)
{
	if (!iface)
		return ADSP_INVALID_PARAMETERS;

	*iface = NULL;

	if (id == INTERFACE_ID_TIMESTAMPING_SERVICE)
		return GetTimestampingServiceInterface(version, iface);

#if CONFIG_COMP_KPB
	if (id == INTERFACE_ID_KPB_SERVICE)
		return GetKpbServiceInterface(version, iface);
#endif

	return ADSP_SERVICE_UNAVAILABLE;
}

/* Structure storing handles to system service operations */
const APP_TASK_DATA AdspSystemService SystemAgent::system_service_ = {
	native_system_service_log_message,
	native_system_service_safe_memcpy,
	native_system_service_safe_memmove,
	native_system_service_vec_memset,
	iadk_system_service_create_notification,
	native_system_service_send_notif_msg,
	iadk_system_service_get_interface,
	iadk_system_service_get_interface_versioned,
};

SystemAgent::SystemAgent(uint32_t module_id,
			 uint32_t instance_id,
			 uint32_t core_id,
			 uint32_t log_handle,
			 void *module_bss,
			 size_t module_bss_size) :
			     log_handle_(log_handle),
			     core_id_(core_id),
			     module_id_(module_id),
			     instance_id_(instance_id),
			     module_bss_(module_bss),
			     module_bss_size_(module_bss_size),
			     module_handle_(NULL),
			     module_size_(0)
{}

void SystemAgent::CheckIn(ProcessingModuleInterface& processing_module,
			  ModuleHandle &module_handle,
			  LogHandle *&log_handle)
{
	module_handle_ = &module_handle;
	/* Initializes the ModuleAdapter into the ModuleHandle */
	IadkModuleAdapter* module_adapter =
		new (module_handle_)IadkModuleAdapter(processing_module,
		NULL,
		module_id_,
		instance_id_,
		core_id_,
		module_size_
		);
	(void)module_adapter;
	log_handle = reinterpret_cast<LogHandle*>(log_handle_);
}

void SystemAgent::CheckInDetector(DetectorModuleInterface& processing_module,
				  ModuleHandle &module_handle,
				  LogHandle *&log_handle)
{
	CheckIn(static_cast<ProcessingModuleInterface&>(processing_module),
		module_handle, log_handle);
}

void *SystemAgent::GetBssBase(void)
{
	return module_bss_;
}

int SystemAgent::CheckIn(ProcessingModuleFactoryInterface& module_factory,
			 ModulePlaceholder *module_placeholder,
			 size_t processing_module_size,
			 uint32_t core_id,
			 const void *obfuscated_mod_cfg,
			 void *obfuscated_parent_ppl,
			 void **obfuscated_modinst_p)
{
	ErrorCode::Type error;

	if (!module_placeholder) {
		if (!module_bss_ || processing_module_size > module_bss_size_)
			return -ENOMEM;

		module_placeholder = reinterpret_cast<ModulePlaceholder *>(module_bss_);
	}

	module_size_ = processing_module_size;

	IoPinsInfo pins_info;
	const dsp_fw::DwordArray& cfg_ipc_msg =
			*reinterpret_cast<const dsp_fw::DwordArray*>(obfuscated_mod_cfg);
	ModuleInitialSettingsConcrete settings(cfg_ipc_msg);
	if (!settings.IsParsable())
		return -EINVAL;

	ProcessingModulePrerequisites prerequisites;
	module_factory.GetPrerequisites(prerequisites);

	/* Note: If module has no output pins, it requires HungryRTSink */
	/*       to terminate parent Pipeline */
	const bool hungry_rt_sink_required = prerequisites.output_pins_count == 0;
	if (hungry_rt_sink_required) prerequisites.output_pins_count = 1;

	if ((prerequisites.input_pins_count < 1) ||
		(prerequisites.input_pins_count > INPUT_PIN_COUNT) ||
		(prerequisites.output_pins_count < 1) ||
		(prerequisites.output_pins_count > OUTPUT_PIN_COUNT))
		return -EINVAL;

	/* Deduce BaseModuleCfgExt if it was not part of the INIT_INSTANCE IPC message */
	settings.DeduceBaseModuleCfgExt(prerequisites.input_pins_count,
					prerequisites.output_pins_count);

	error = module_factory.Create(*this, module_placeholder, ModuleInitialSettings(settings),
				      pins_info);
	if (error != ErrorCode::NO_ERROR)
		return -EINVAL;

	if (!module_handle_)
		return -EINVAL;

	IadkModuleAdapter& module_adapter = *reinterpret_cast<IadkModuleAdapter*>(module_handle_);
	*obfuscated_modinst_p = &module_adapter;
	return 0;
}

} /* namespace system */
} /* namespace intel_adsp */

/* The create_instance_f is a function call type known in IADK module. The module entry_point
 * points to this type of function which starts module creation.
 */
typedef int (*create_instance_f)(uint32_t module_id, uint32_t instance_id, uint32_t core_id,
				 void *mod_cfg, void *parent_ppl, void **mod_ptr);

int system_agent_start(const struct system_agent_params *params,
		       const void **adapter)
{
	uint32_t ret;
	SystemAgent system_agent(params->module_id, params->instance_id, params->core_id,
				 params->log_handle, params->module_bss, params->module_bss_size);
	void* system_agent_p = reinterpret_cast<void*>(&system_agent);

	create_instance_f ci = (create_instance_f)(params->entry_point);
	IadkExecutionContext context(
		IadkExecutionContext::PackResourceId(params->module_id, params->instance_id));

	ret = ci(params->module_id, params->instance_id, params->core_id, params->mod_cfg, NULL,
		 &system_agent_p);

	IadkModuleAdapter* module_adapter = reinterpret_cast<IadkModuleAdapter*>(system_agent_p);
	*adapter = module_adapter;
	return ret;
}

extern "C" void __cxa_pure_virtual()  __attribute__((weak));

void __cxa_pure_virtual()
{
}
