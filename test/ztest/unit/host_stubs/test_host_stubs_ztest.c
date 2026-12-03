// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// The non-Zephyr host builds (the host library and the testbench) compile
// the shared code against the posix/include stubs of the Zephyr APIs. Check
// that the stubs behave like the Zephyr implementations, which this test is
// linked with.

#include <zephyr/ztest.h>
#include <zephyr/cache.h>
#include <zephyr/sys/atomic.h>
#include <ipc/trace.h>

#include <errno.h>

#include "host_stubs.h"

/* the same sequence as host_stub_atomic_seq(), with the Zephyr atomics */
static void zephyr_atomic_seq(struct stub_atomic_seq *seq)
{
	atomic_t a;

	atomic_set(&a, STUB_ATOMIC_INIT);
	seq->read_after_init = atomic_get(&a);
	seq->set_ret = atomic_set(&a, STUB_ATOMIC_SET);
	seq->add_ret = atomic_add(&a, STUB_ATOMIC_ADD);
	seq->sub_ret = atomic_sub(&a, STUB_ATOMIC_SUB);
	seq->get_final = atomic_get(&a);
}

ZTEST(host_stubs, test_atomic_like_zephyr)
{
	struct stub_atomic_seq host, zephyr;

	host_stub_atomic_seq(&host);
	zephyr_atomic_seq(&zephyr);

	/* set, add and sub return the previous value */
	zassert_equal(host.read_after_init, STUB_ATOMIC_INIT);
	zassert_equal(host.set_ret, STUB_ATOMIC_INIT);
	zassert_equal(host.add_ret, STUB_ATOMIC_SET);
	zassert_equal(host.sub_ret, STUB_ATOMIC_SET + STUB_ATOMIC_ADD);
	zassert_equal(host.get_final, STUB_ATOMIC_SET + STUB_ATOMIC_ADD - STUB_ATOMIC_SUB);

	zassert_equal(host.read_after_init, zephyr.read_after_init);
	zassert_equal(host.set_ret, zephyr.set_ret);
	zassert_equal(host.add_ret, zephyr.add_ret);
	zassert_equal(host.sub_ret, zephyr.sub_ret);
	zassert_equal(host.get_final, zephyr.get_final);
}

ZTEST(host_stubs, test_cache_like_zephyr)
{
	static char buf[64];
	int host[STUB_CACHE_FUNCS];
	int zephyr[STUB_CACHE_FUNCS] = {
		sys_cache_data_flush_range(buf, sizeof(buf)),
		sys_cache_data_invd_range(buf, sizeof(buf)),
		sys_cache_data_flush_and_invd_range(buf, sizeof(buf)),
		sys_cache_instr_invd_range(buf, sizeof(buf)),
	};

	host_stub_cache(host);

	for (int i = 0; i < STUB_CACHE_FUNCS; i++) {
		/* native_sim has no cache management, like the host */
		zassert_equal(host[i], -ENOTSUP, "function %d", i);
		zassert_equal(host[i], zephyr[i], "function %d", i);
	}
}

ZTEST(host_stubs, test_assert_pass)
{
	zassert_equal(host_stub_assert_no_msg(1), 0);
	zassert_equal(host_stub_assert_msg(1), 0);
	zassert_equal(host_stub_assert_no_fmt(1), 0);
	zassert_equal(host_stub_assert_var_fmt(1), 0);
}

ZTEST(host_stubs, test_assert_fail_panics)
{
	zassert_equal(host_stub_assert_no_msg(0), SOF_IPC_PANIC_ASSERT);
	zassert_equal(host_stub_assert_msg(0), SOF_IPC_PANIC_ASSERT);
	zassert_equal(host_stub_assert_no_fmt(0), SOF_IPC_PANIC_ASSERT);
	zassert_equal(host_stub_assert_var_fmt(0), SOF_IPC_PANIC_ASSERT);
}

ZTEST(host_stubs, test_assert_evaluates_once)
{
	zassert_equal(host_stub_assert_eval_count(), 1);
}

ZTEST(host_stubs, test_k_panic)
{
	zassert_equal(host_stub_k_panic(), SOF_IPC_PANIC_ASSERT);
}

ZTEST_SUITE(host_stubs, NULL, NULL, NULL, NULL, NULL);
