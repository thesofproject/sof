/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright(c) 2026 Intel Corporation. All rights reserved.
 *
 * Stub for <zephyr/sys/__assert.h> used by the non-Zephyr host builds (the host
 * library and the testbench), which compile the shared code against
 * posix/include. Zephyr builds, native_sim included, use the Zephyr header.
 *
 * The host checks its assertions in every build, as assert() does: a failed
 * assertion prints the condition and any message, then panics with
 * SOF_IPC_PANIC_ASSERT.
 */

#ifndef __POSIX_ZEPHYR_SYS___ASSERT_H__
#define __POSIX_ZEPHYR_SYS___ASSERT_H__

#include <rtos/panic.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

/*
 * Print a failed assertion. The variable arguments are the optional message
 * format and its arguments, then NULL: NULL alone means there is no message.
 */
static inline void posix_assert_print(const char *test, const char *file, int line, ...)
{
	const char *fmt;
	va_list ap;

	fprintf(stderr, "ASSERTION FAIL [%s] @ %s:%d\n", test, file, line);
	va_start(ap, line);
	fmt = va_arg(ap, const char *);
	if (fmt) {
		fprintf(stderr, "\t");
		vfprintf(stderr, fmt, ap);
		fprintf(stderr, "\n");
	}
	va_end(ap);
}

/* as in Zephyr, the message format and its arguments are optional */
#define __ASSERT(test, ...)							\
	do {									\
		if (!(test)) {							\
			posix_assert_print(#test, RELATIVE_FILE, __LINE__,	\
					   ##__VA_ARGS__, NULL);		\
			sof_panic(SOF_IPC_PANIC_ASSERT);			\
		}								\
	} while (0)

#define __ASSERT_NO_MSG(test) __ASSERT(test)

#endif /* __POSIX_ZEPHYR_SYS___ASSERT_H__ */
