// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

/*
 * The kernel part of the KPB: the client queue that carries the draining
 * requests of the KPB clients, and the kernel halves of the
 * kpb_cli_q_add(), kpb_cli_q_remove(), kpb_notifier_schedule() and
 * kpb_cli_q_get() syscalls. The rest of the
 * KPB is in src/audio/kpb.c.
 *
 * Clients, the key phrase detectors, can run on any core: they only put
 * their requests in the queue. The KPB takes them in kpb_copy(), on its
 * own core and in its own LL thread, so the requests need no other
 * locking against the KPB processing.
 */

#include <zephyr/llext/symbol.h>
#include <sof/audio/component.h>
#include <sof/audio/kpb.h>
#include <sof/lib/cpu.h>
#include <sof/debug/telemetry/telemetry.h>
#include <zephyr/pm/policy.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <errno.h>
#include <stdint.h>

/*
 * Requests are copied by value, so user space never passes pointers to the
 * kernel. There is room for one request per client.
 */
K_MSGQ_DEFINE(kpb_cli_msgq, sizeof(struct kpb_client), KPB_MAX_NO_OF_CLIENTS,
	      __alignof__(struct kpb_client));

/* the KPB, also read by clients on other cores */
static atomic_ptr_t kpb_cli_q_dev;

int z_impl_kpb_cli_q_add(struct comp_dev *dev)
{
	/* the requests do not say which KPB they are for, so only one KPB */
	if (!atomic_ptr_cas(&kpb_cli_q_dev, NULL, dev))
		return -EBUSY;

	/* drop the requests that were posted for a previous KPB */
	k_msgq_purge(&kpb_cli_msgq);

	return 0;
}

void z_impl_kpb_cli_q_remove(struct comp_dev *dev)
{
	if (atomic_ptr_cas(&kpb_cli_q_dev, dev, NULL))
		k_msgq_purge(&kpb_cli_msgq);
}

int z_impl_kpb_cli_q_get(struct kpb_client *cli)
{
	return k_msgq_get(&kpb_cli_msgq, cli, K_NO_WAIT);
}

int z_impl_kpb_notifier_schedule(uint32_t id, uint32_t drain_req)
{
	struct kpb_client cli = {
		.id = id,
		.drain_req = drain_req,
	};

	if (id >= KPB_MAX_NO_OF_CLIENTS || drain_req > KPB_MAX_DRAINING_REQ)
		return -EINVAL;

	if (!atomic_ptr_get(&kpb_cli_q_dev))
		return -ENODEV;

	return k_msgq_put(&kpb_cli_msgq, &cli, K_NO_WAIT);
}
EXPORT_SYMBOL(z_impl_kpb_notifier_schedule);

/* the KPB is draining: the DSP must stay out of D0ix until the host allows it */
void z_impl_kpb_d0ix_prevent(void)
{
#if defined(CONFIG_PM)
	if (!pm_policy_state_lock_is_active(PM_STATE_RUNTIME_IDLE, PM_ALL_SUBSTATES)) {
		pm_policy_state_lock_get(PM_STATE_RUNTIME_IDLE, PM_ALL_SUBSTATES);
		telemetry_notify_d0ix_disabled();
	}
#endif
}
EXPORT_SYMBOL(z_impl_kpb_d0ix_prevent);
