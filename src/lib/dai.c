// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2018 Intel Corporation. All rights reserved.
//
// Author: Marcin Maka <marcin.maka@linux.intel.com>

#include <sof/lib/dai.h>
#include <sof/lib/alloc.h>
#include <sof/lib/cpu.h>
#include <sof/lib/uuid.h>
#include <zephyr/spinlock.h>
#include <zephyr/logging/log.h>
#include <ipc/topology.h>
#include <ipc/dai.h>
#include <user/trace.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

LOG_MODULE_REGISTER(dai, CONFIG_SOF_LOG_LEVEL);

SOF_DEFINE_REG_UUID(dai_lib);

/* unused with Zephyr, generates no output */

/* The DAI device lookup and the DAI getters, which run in kernel mode, are in
 * src/kernel/lib/dai-kernel.c
 */

struct dai_group_list {
	sys_dlist_t list;
} __aligned(PLATFORM_DCACHE_ALIGN);

static struct dai_group_list *groups[CONFIG_CORE_COUNT];

__cold static struct dai_group_list *dai_group_list_get(int core_id)
{
	struct dai_group_list *group_list = groups[core_id];

	assert_can_be_cold();

	if (!group_list) {
		group_list = rzalloc(SOF_MEM_FLAG_USER,
				     sizeof(*group_list));
		if (!group_list) {
			LOG_ERR("dai_group_list_get(): failed to allocate group_list for core %d",
			       core_id);
			return NULL;
		}

		groups[core_id] = group_list;
		sys_dlist_init(&group_list->list);
	}

	return group_list;
}

__cold static struct dai_group *dai_group_find(uint32_t group_id)
{
	sys_dlist_t *dai_groups;
	struct dai_group_list *group_list;
	sys_dnode_t *group_item;
	struct dai_group *group = NULL;

	assert_can_be_cold();

	group_list = dai_group_list_get(cpu_get_id());
	if (!group_list) {
		LOG_ERR("dai_group_find(): failed to get group_list for core %d",
		       cpu_get_id());
		return NULL;
	}
	dai_groups = &group_list->list;

	SYS_DLIST_FOR_EACH_NODE(dai_groups, group_item) {
		group = container_of(group_item, struct dai_group, list);

		if (group->group_id == group_id)
			break;

		group = NULL;
	}

	return group;
}

__cold static struct dai_group *dai_group_alloc(void)
{
	struct dai_group_list *group_list = dai_group_list_get(cpu_get_id());
	sys_dlist_t *dai_groups;
	struct dai_group *group;

	assert_can_be_cold();
	if (!group_list) {
		LOG_ERR("dai_group_alloc(): failed to get group_list for core %d",
		       cpu_get_id());
		return NULL;
	}
	dai_groups = &group_list->list;

	group = rzalloc(SOF_MEM_FLAG_USER,
			sizeof(*group));
	if (!group) {
		LOG_ERR("dai_group_alloc(): failed to allocate dai group");
		return NULL;
	}

	sys_dlist_init(&group->dais);
	sys_dlist_prepend(dai_groups, &group->list);

	return group;
}

__cold struct dai_group *dai_group_get(uint32_t group_id, uint32_t flags)
{
	struct dai_group *group;

	assert_can_be_cold();

	if (!group_id) {
		LOG_ERR("dai_group_get(): invalid group_id %u",
		       group_id);
		return NULL;
	}

	/* Check if this group already exists */
	group = dai_group_find(group_id);

	/* Check if there's a released and now unused group */
	if (!group)
		group = dai_group_find(0);

	/* Group doesn't exist, let's allocate and initialize it */
	if (!group && flags & DAI_CREAT)
		group = dai_group_alloc();

	if (group) {
		/* Group might've been previously unused */
		if (!group->group_id)
			group->group_id = group_id;

		group->num_dais++;
	} else {
		LOG_ERR("dai_group_get(): failed to get group_id %u",
		       group_id);
	}

	return group;
}

__cold void dai_group_put(struct dai_group *group)
{
	assert_can_be_cold();

	group->num_dais--;

	/* Mark as unused if there are no more DAIs in this group, and drop
	 * any trigger that was pending, so that the next group ID that reuses
	 * it starts from a clean state.
	 */
	if (!group->num_dais) {
		group->group_id = 0;
		group->trigger_counter = 0;
		group->trigger_cmd = 0;
	}
}
