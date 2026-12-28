# SPDX-License-Identifier: BSD-3-Clause

is_zephyr(zephyr)
if(zephyr) ###  Zephyr ###

zephyr_library_sources(
	schedule.c
	zephyr_domain.c
	zephyr_ll.c
)

zephyr_library_sources_ifdef(CONFIG_SOF_USERSPACE_LL
	zephyr_ll_user_heap.c
)

if (CONFIG_SOF_USERSPACE_APPLICATION)
	zephyr_library_sources_ifdef(CONFIG_ZEPHYR_DP_SCHEDULER
		zephyr_dp_schedule.c
		zephyr_dp_schedule_application.c
	)
else()
	zephyr_library_sources_ifdef(CONFIG_ZEPHYR_DP_SCHEDULER
		zephyr_dp_schedule.c
		zephyr_dp_schedule_thread.c
	)
endif()

endif()
