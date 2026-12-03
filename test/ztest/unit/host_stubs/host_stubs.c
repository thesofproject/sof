// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// Uses the posix/include stubs of the Zephyr APIs, as the non-Zephyr host
// builds do. Built with the host include paths only, see CMakeLists.txt.

#include <rtos/atomic.h>
#include <rtos/panic.h>
#include <zephyr/cache.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>

#include <setjmp.h>
#include <stdint.h>

#include "host_stubs.h"

static jmp_buf panic_env;
/* volatile: written between setjmp() and longjmp() */
static volatile uint32_t panic_code;

/* the host __panic() aborts, return to the caller of the stub instead */
void __panic(uint32_t p, const char *filename, uint32_t linenum)
{
	(void)filename;
	(void)linenum;
	panic_code = p;
	longjmp(panic_env, 1);
}

void host_stub_atomic_seq(struct stub_atomic_seq *seq)
{
	atomic_t a;

	atomic_init(&a, STUB_ATOMIC_INIT);
	seq->read_after_init = atomic_read(&a);
	seq->set_ret = atomic_set(&a, STUB_ATOMIC_SET);
	seq->add_ret = atomic_add(&a, STUB_ATOMIC_ADD);
	seq->sub_ret = atomic_sub(&a, STUB_ATOMIC_SUB);
	seq->get_final = atomic_get(&a);
}

void host_stub_cache(int ret[STUB_CACHE_FUNCS])
{
	static char buf[64];

	ret[0] = sys_cache_data_flush_range(buf, sizeof(buf));
	ret[1] = sys_cache_data_invd_range(buf, sizeof(buf));
	ret[2] = sys_cache_data_flush_and_invd_range(buf, sizeof(buf));
	ret[3] = sys_cache_instr_invd_range(buf, sizeof(buf));
}

uint32_t host_stub_assert_no_msg(int cond)
{
	panic_code = 0;
	if (!setjmp(panic_env)) {
		__ASSERT_NO_MSG(cond);
	}
	return panic_code;
}

uint32_t host_stub_assert_msg(int cond)
{
	panic_code = 0;
	if (!setjmp(panic_env)) {
		__ASSERT(cond, "condition is %d", cond);
	}
	return panic_code;
}

uint32_t host_stub_assert_no_fmt(int cond)
{
	panic_code = 0;
	if (!setjmp(panic_env)) {
		__ASSERT(cond);
	}
	return panic_code;
}

uint32_t host_stub_assert_var_fmt(int cond)
{
	const char *fmt = "condition is %d";

	panic_code = 0;
	if (!setjmp(panic_env)) {
		__ASSERT(cond, fmt, cond);
	}
	return panic_code;
}

uint32_t host_stub_k_panic(void)
{
	panic_code = 0;
	if (!setjmp(panic_env)) {
		k_panic();
	}
	return panic_code;
}

int host_stub_assert_eval_count(void)
{
	/* volatile: written between setjmp() and longjmp() */
	volatile int count = 0;

	panic_code = 0;
	if (!setjmp(panic_env)) {
		__ASSERT(++count > 0, "count %d", count);
	}
	return count;
}
