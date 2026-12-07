// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2020 Intel Corporation. All rights reserved.
 *
 * Author: Liam Girdwood <liam.r.girdwood@linux.intel.com>
 */

#include <sof/init.h>
#include <sof/boot_test.h>
#include <sof/kernel/llext_manager.h>
#include <rtos/idc.h>
#include <rtos/interrupt.h>
#include <sof/kernel/drivers/interrupt-map.h>
#include <sof/lib/dma.h>
#include <sof/schedule/schedule.h>
#include <sof/schedule/dp_schedule.h>
#include <sof/lib/io.h>
#include <sof/lib/memory.h>
#include <sof/kernel/platform.h>
#include <sof/lib/notifier.h>
#include <sof/lib/pm_runtime.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/component_ext.h>
#include <sof/trace/trace.h>
#include <rtos/timer.h>
#include <rtos/wait.h>
#include <rtos/clk.h>
#if CONFIG_IPC_MAJOR_4
#include <ipc4/notification.h>
#endif
#include <zephyr/arch/cpu.h>
#if defined(CONFIG_XTENSA) && defined(CONFIG_USERSPACE)
/* Zephyr arch-internal header, from zephyr/arch/xtensa/include */
#include <xtensa_internal.h>
/* DEBUG: for the xtensa_exception_is_user() inputs logged below */
#include <xtensa_stack.h>
#include <xtensa/corebits.h>
#endif
/* Zephyr includes */
#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/fatal.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/policy.h>
#include <zephyr/version.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(zephyr, CONFIG_SOF_LOG_LEVEL);

extern K_KERNEL_STACK_ARRAY_DEFINE(z_interrupt_stacks, CONFIG_MP_MAX_NUM_CPUS,
				   CONFIG_ISR_STACK_SIZE);

SOF_DEFINE_REG_UUID(zephyr);

DECLARE_TR_CTX(zephyr_tr, SOF_UUID(zephyr_uuid), LOG_LEVEL_INFO);

/*
 * Interrupts.
 *
 * Mostly mapped. Still needs some linkage symbols that can be removed later.
 */

/* needed for linkage only */
const char irq_name_level2[] = "level2";
const char irq_name_level5[] = "level5";

/* AMD platforms without native drivers use the legacy SOF interrupt API */
#if defined(CONFIG_AMD) && !defined(CONFIG_ZEPHYR_NATIVE_DRIVERS)
int interrupt_register(uint32_t irq, void(*handler)(void *arg), void *arg)
{
#ifdef CONFIG_DYNAMIC_INTERRUPTS
	return arch_irq_connect_dynamic(irq, 0, (void (*)(const void *))handler,
					arg, 0);
#else
	tr_err(&zephyr_tr, "Cannot register handler for IRQ %u: dynamic IRQs are disabled",
		irq);
	return -EOPNOTSUPP;
#endif
}

/* unregister an IRQ handler - matches on IRQ number and data ptr */
void interrupt_unregister(uint32_t irq, const void *arg)
{
	/*
	 * There is no "unregister" (or "disconnect") for
	 * interrupts in Zephyr.
	 */
	irq_disable(irq);
}

/* enable an interrupt source - IRQ needs mapped to Zephyr,
 * arg is used to match.
 */
uint32_t interrupt_enable(uint32_t irq, void *arg)
{
	irq_enable(irq);

	return 0;
}

/* disable interrupt */
uint32_t interrupt_disable(uint32_t irq, void *arg)
{
	irq_disable(irq);

	return 0;
}
#endif

/*
 * i.MX uses the IRQ_STEER
 */
#if !CONFIG_IMX && !CONFIG_AMD

void interrupt_mask(uint32_t irq, unsigned int cpu)
{
	/* TODO: how do we mask on other cores with Zephyr APIs */
}

void interrupt_unmask(uint32_t irq, unsigned int cpu)
{
	/* TODO: how do we unmask on other cores with Zephyr APIs */
}
#endif

void platform_interrupt_set(uint32_t irq)
{
	/* handled by zephyr - needed for linkage */
}

void platform_interrupt_clear(uint32_t irq, uint32_t mask)
{
	/* handled by zephyr - needed for linkage */
}

/*
 * Asynchronous Messaging Service
 *
 * Use SOF async messaging service.
 */

static struct async_message_service *host_ams[CONFIG_CORE_COUNT];

struct async_message_service **arch_ams_get(void)
{
	return host_ams + cpu_get_id();
}

/*
 * Notifier.
 *
 * Use SOF inter component messaging today. Zephyr has similar APIs that will
 * need some minor feature updates prior to merge. i.e. FW to host messages.
 * TODO: align with Zephyr API when ready.
 */

static struct notify *host_notify[CONFIG_CORE_COUNT];

struct notify **arch_notify_get(void)
{
	return host_notify + cpu_get_id();
}

/*
 * Debug
 */
void arch_dump_regs_a(void *dump_buf)
{
	/* needed for linkage only */
}

/*
 * Xtensa. TODO: this needs removed and fixed in SOF.
 */
unsigned int _xtos_ints_off(unsigned int mask)
{
	/* turn all local IRQs OFF */
	irq_lock();
	return 0;
}

int task_main_start(struct sof *sof)
{
	/* init default audio components */
	sys_comp_init(sof);

	return 0;
}

static int boot_complete(void)
{
#ifdef CONFIG_IMX93_A55
	/* in the case of i.MX93, SOF_IPC_FW_READY
	 * sequence will be initiated by the host
	 * so we shouldn't do anything here.
	 */
	return 0;
#else
	unsigned int status;
	int ret = llext_manager_restore_from_dram();

	switch (ret) {
#if CONFIG_IPC_MAJOR_4
	case 0:
		status = SOF_IPC4_FW_READY_LIB_RESTORED;
		break;
#endif
	case -ENOSYS:
		status = 0;
		break;
	default:
		status = 0;
		LOG_ERR("LLEXT restore failed: %d", ret);
	}

	/* let host know DSP boot is complete */
	return platform_boot_complete(status);
#endif /* CONFIG_IMX93_A55 */
}

int start_complete(void)
{
	/*
	 * called from primary_core_init(), track state here
	 * (only called from single core, no RMW lock)
	 */
	__ASSERT_NO_MSG(cpu_get_id() == PLATFORM_PRIMARY_CORE_ID);
#if defined(CONFIG_PM)
	pm_policy_state_lock_get(PM_STATE_RUNTIME_IDLE, PM_ALL_SUBSTATES);
	pm_policy_state_lock_get(PM_STATE_SOFT_OFF, PM_ALL_SUBSTATES);
#endif
	return boot_complete();
}

/*
 * Timestamps.
 *
 * TODO: move to generic code in SOF, currently platform code.
 */

/* get timestamp for host stream DMA position */
void platform_host_timestamp(struct comp_dev *host,
			     struct sof_ipc_stream_posn *posn)
{
	int err;

	/* get host position */
	err = comp_position(host, posn);
	if (err == 0)
		posn->flags |= SOF_TIME_HOST_VALID;
}

/* get timestamp for DAI stream DMA position */
void platform_dai_timestamp(struct comp_dev *dai,
			    struct sof_ipc_stream_posn *posn)
{
	int err;

	/* get DAI position */
	err = comp_position(dai, posn);
	if (err == 0)
		posn->flags |= SOF_TIME_DAI_VALID;

	/* get SSP wallclock - DAI sets this to stream start value */
#ifndef CONFIG_SOF_USERSPACE_LL
	posn->wallclock = sof_cycle_get_64() - posn->wallclock;
	posn->wallclock_hz = sys_cycle_get_64_rate();
#else
	posn->wallclock = k_uptime_ticks() - posn->wallclock;
	posn->wallclock_hz = CONFIG_SYS_CLOCK_TICKS_PER_SEC;
#endif
	posn->flags |= SOF_TIME_WALL_VALID;
}

/* get current wallclock for componnent */
void platform_dai_wallclock(struct comp_dev *dai, uint64_t *wallclock)
{
#ifndef CONFIG_SOF_USERSPACE_LL
	*wallclock = sof_cycle_get_64();
#else
	*wallclock = k_uptime_ticks();
#endif
}

/*
 * Multicore
 *
 * Mostly empty today waiting pending Zephyr CAVS SMP integration.
 */
#if CONFIG_MULTICORE && CONFIG_SMP

static struct idc idc[CONFIG_MP_MAX_NUM_CPUS];
static struct idc *p_idc[CONFIG_MP_MAX_NUM_CPUS];

struct idc **idc_get(void)
{
	int cpu = cpu_get_id();

	p_idc[cpu] = idc + cpu;

	return p_idc + cpu;
}
#endif

#define DEFAULT_TRY_TIMES 8

int poll_for_register_delay(uint32_t reg, uint32_t mask,
			    uint32_t val, uint64_t us)
{
	uint64_t tick = k_us_to_cyc_ceil64(us);
	uint32_t tries = DEFAULT_TRY_TIMES;
	uint64_t delta = tick / tries;

	if (!delta) {
		/*
		 * If we want to wait for less than DEFAULT_TRY_TIMES ticks then
		 * delta has to be set to 1 and number of tries to that of number
		 * of ticks.
		 */
		delta = 1;
		tries = tick;
	}

	while ((io_reg_read(reg) & mask) != val) {
		if (!tries--) {
			LOG_DBG("poll timeout reg %u mask %u val %u us %u",
			       reg, mask, val, (uint32_t)us);
			return -EIO;
		}
		wait_delay(delta);
	}
	return 0;
}

/* Mutable, volatile and not static to escape optimizers and static
 * analyzers.
 */
volatile int *_sof_fatal_null = NULL;

struct arch_esf;

#if CONFIG_SOF_BOOT_TEST
static struct k_thread *sof_boot_test_fault_thread;

void sof_boot_test_set_fault_valid(struct k_thread *thread)
{
	sof_boot_test_fault_thread = thread;
}

static bool sof_boot_test_fault_expected(void)
{
	if (sof_boot_test_fault_thread != k_current_get())
		return false;

	sof_boot_test_fault_thread = NULL;
	return true;
}
#endif

/* Recover from faults of DP threads, see scheduler_dp_thread_faulted() */
#if defined(CONFIG_XTENSA) && defined(CONFIG_USERSPACE) && \
	defined(CONFIG_ZEPHYR_DP_SCHEDULER) && defined(CONFIG_SOF_USERSPACE_APPLICATION)
#define SOF_DP_FAULT_HOOK 1

/*
 * Whether the fatal error is a CPU exception of the current user thread in user
 * mode. Like xtensa_exception_is_user(), but only checks the RING and EXCM bits
 * of the saved PS, not INTLEVEL: a Zephyr system call returns to user mode with
 * the INTLEVEL 15 it raised on entry (zephyr arch/xtensa/core/userspace.S), so
 * user code that faults right after a system call still has it set.
 */
static bool fault_from_user_mode(const struct arch_esf *esf)
{
	const _xtensa_irq_stack_frame_raw_t *frame = (const void *)esf;
#if defined(CONFIG_XTENSA_MMU)
	const uint32_t user_ring = PS_RING(2);
#else
	const uint32_t user_ring = PS_RING(1);
#endif

	if (!esf || !_current || arch_curr_cpu()->nested != 1U ||
	    !k_thread_is_user_thread(_current) ||
	    !xtensa_is_frame_pointer_valid((_xtensa_irq_stack_frame_raw_t *)frame))
		return false;

	return (frame->ptr_to_bsa->ps & (PS_RING_MASK | PS_EXCM_MASK)) == user_ring;
}
#endif

void k_sys_fatal_error_handler(unsigned int reason,
			       const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

#if CONFIG_SOF_BOOT_TEST
	if (sof_boot_test_fault_expected()) {
		LOG_ERR("Expected fatal error as part of boot test");
		return;
	}
#endif

#ifdef SOF_DP_FAULT_HOOK
		/*
		 * A kernel oops raised from a syscall verifier (K_OOPS) or
		 * k_oops() arrives with a syscall stack frame, not an exception
		 * frame, so xtensa_exception_is_user() cannot validate it and
		 * would wrongly halt the system. If the faulting thread is a DP
		 * thread, the oops is its own fault: the DP fault recovery frees
		 * its DP task, and z_fatal_error() aborts only that thread once
		 * we return. Faults of other user threads, like the LL and IPC
		 * ones, can't be recovered from: halt. Check that it's a DP
		 * thread last, scheduler_dp_thread_faulted() starts the recovery.
		 */
		if (reason == K_ERR_KERNEL_OOPS && _current &&
		    k_thread_is_user_thread(_current) &&
		    scheduler_dp_thread_faulted(_current)) {
			LOG_ERR("kernel oops in DP thread %p, aborting only that thread",
				(void *)_current);
			return;
		}

		/*
		 * DEBUG: what xtensa_exception_is_user() returns, and its inputs.
		 * It is false unless all of: esf and _current set, a user thread,
		 * nested == 1, a valid frame pointer, and the saved PS masked to
		 * RING|EXCM|INTLEVEL equal to PS_RING(2), i.e. ring 2, EXCM 0,
		 * INTLEVEL 0. PS is only read from a valid frame, as it does.
		 */
		{
			const _xtensa_irq_stack_frame_raw_t *dbg_frame = (const void *)esf;
			bool dbg_frame_ok = esf &&
				xtensa_is_frame_pointer_valid((_xtensa_irq_stack_frame_raw_t *)dbg_frame);
			uint32_t dbg_ps = dbg_frame_ok ? dbg_frame->ptr_to_bsa->ps : 0;

			LOG_ERR("DEBUG is_user: %d reason %u esf %p current %p user %d nested %u frame_ok %d ps %#x masked %#x want %#x",
				xtensa_exception_is_user(esf), reason, (const void *)esf, (void *)_current,
				_current ? k_thread_is_user_thread(_current) : -1,
				arch_curr_cpu()->nested, dbg_frame_ok, dbg_ps,
				dbg_ps & (PS_RING_MASK | PS_EXCM_MASK | PS_INTLEVEL_MASK),
				PS_RING(2));
		}

		/* A CPU exception of a DP thread in user mode: the same */
		if (reason != K_ERR_KERNEL_PANIC && fault_from_user_mode(esf) &&
		    scheduler_dp_thread_faulted(_current)) {
			LOG_ERR("fatal error %u of DP thread %p in user mode, aborting only that thread",
				reason, (void *)_current);
			return;
		}
#endif

	/* flush and switch to immediate mode */
	LOG_PANIC();

	/* IPC not set up in standalone test mode */
#ifndef CONFIG_SOF_BOOT_TEST_STANDALONE
	ipc_send_panic_notification();
#endif

#if defined(CONFIG_ARCH_POSIX) || defined(CONFIG_ZEPHYR_POSIX)
	LOG_ERR("Halting emulation");

	/* In emulation we want to stop _immediately_ and print a useful stack
	 * trace; not a useless pointer to some signal handler or Zephyr
	 * cleanup routine. See Zephyr POSIX limitations discussed in:
	 * https://github.com/zephyrproject-rtos/zephyr/pull/68494
	 */
	*_sof_fatal_null = 42;
#else
	LOG_ERR("Halting system");
#endif
	k_fatal_halt(reason);
}
