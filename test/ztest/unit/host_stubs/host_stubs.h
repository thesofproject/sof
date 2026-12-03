/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation.
 *
 * Interface between the ztest code and host_stubs.c, which is compiled with
 * the host headers. Only plain C types cross it.
 */

#ifndef __TEST_HOST_STUBS_H__
#define __TEST_HOST_STUBS_H__

#include <stdint.h>

/* values returned by one sequence of atomic operations */
struct stub_atomic_seq {
	int32_t read_after_init;
	int32_t set_ret;
	int32_t add_ret;
	int32_t sub_ret;
	int32_t get_final;
};

#define STUB_ATOMIC_INIT	5
#define STUB_ATOMIC_SET		10
#define STUB_ATOMIC_ADD		3
#define STUB_ATOMIC_SUB		4

/* number of sys_cache_*() functions in the stub */
#define STUB_CACHE_FUNCS	4

void host_stub_atomic_seq(struct stub_atomic_seq *seq);
void host_stub_cache(int ret[STUB_CACHE_FUNCS]);

/* return 0 if nothing panicked, else the panic code */
uint32_t host_stub_assert_no_msg(int cond);
uint32_t host_stub_assert_msg(int cond);
/* __ASSERT() without a message, and with a format that is not a literal */
uint32_t host_stub_assert_no_fmt(int cond);
uint32_t host_stub_assert_var_fmt(int cond);
uint32_t host_stub_k_panic(void);

/* number of times __ASSERT() evaluates its condition */
int host_stub_assert_eval_count(void);

#endif /* __TEST_HOST_STUBS_H__ */
