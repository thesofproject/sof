/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2026 Intel Corporation. All rights reserved.
 */

#ifndef _IADK_EXECUTION_CONTEXT_H_
#define _IADK_EXECUTION_CONTEXT_H_

#include <stdint.h>

namespace intel_adsp
{
namespace system
{

/**
 * \brief Scope the current thread's custom data to an IADK module identity.
 *
 * Saves and restores the previous value, including across nested callbacks.
 * The custom data slot is reserved for the module identity during this scope.
 */
class IadkExecutionContext {
public:
	/** \brief Pack the module ID in the high word, unlike the IPC4 component ID. */
	static constexpr uint32_t PackResourceId(uint32_t module_id, uint32_t instance_id)
	{
		return (module_id << 16) | (instance_id & 0xffffU);
	}

	/** \brief Enter a module callback with its packed resource ID. */
	explicit IadkExecutionContext(uint32_t resource_id);

	/** \brief Restore the thread's previous custom data on scope exit. */
	~IadkExecutionContext();

	IadkExecutionContext(const IadkExecutionContext &) = delete;
	IadkExecutionContext &operator=(const IadkExecutionContext &) = delete;

private:
	void *previous_context_;
};

} /* namespace system */
} /* namespace intel_adsp */

#endif /* _IADK_EXECUTION_CONTEXT_H_ */
