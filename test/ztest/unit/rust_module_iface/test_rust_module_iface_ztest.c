// SPDX-License-Identifier: BSD-3-Clause
//
// Verify that a Rust `ProcessingModule` impl can be invoked via the C
// `struct module_interface` function pointers.

#include <errno.h>
#include <stdlib.h>
#include <zephyr/ztest.h>
#include <module/module/base.h>
#include "rust_module_iface_demo.h"

/* Stand-ins for sof_rust_mod_alloc.c, which needs the module adapter */
struct processing_module *sof_rust_current_module;
static int allocs;
static bool alloc_fails;

void *sof_rust_mod_alloc(struct processing_module *mod, size_t size, size_t align)
{
	if (alloc_fails)
		return NULL;
	allocs++;
	return malloc(size);
}

int sof_rust_mod_free(struct processing_module *mod, const void *ptr)
{
	allocs--;
	free((void *)ptr);
	return 0;
}

void *sof_rust_get_private_data(struct processing_module *mod)
{
	return module_get_private_data(mod);
}

void sof_rust_set_private_data(struct processing_module *mod, void *data)
{
	module_set_private_data(mod, data);
}

static const struct module_interface *const demo = &rust_demo_module_interface;
static struct processing_module mod_a, mod_b;

static void before(void *fixture)
{
	zassert_ok(demo->init(&mod_a));
	zassert_ok(demo->init(&mod_b));
}

static void after(void *fixture)
{
	demo->free(&mod_a);
	demo->free(&mod_b);
}

ZTEST(sof_rust_module_iface, test_required_slots_set)
{
	zassert_not_null(rust_demo_module_interface.init,
			 "init must always be wired up");
	zassert_not_null(rust_demo_module_interface.process,
			 "process must be wired (HAS_PROCESS=true)");
	zassert_not_null(rust_demo_module_interface.reset,        "reset");
	zassert_not_null(rust_demo_module_interface.free,         "free");
	zassert_not_null(rust_demo_module_interface.trigger,      "trigger");
	zassert_not_null(rust_demo_module_interface.set_config_param,
			 "set_config_param");

	/* Slots the demo did NOT opt into must be NULL. */
	zassert_is_null(rust_demo_module_interface.prepare,
			"prepare must be NULL when HAS_PREPARE=false");
	zassert_is_null(rust_demo_module_interface.bind,
			"bind not implemented");
	zassert_is_null(rust_demo_module_interface.unbind,
			"unbind not implemented");
}

ZTEST(sof_rust_module_iface, test_state_is_per_instance)
{
	zassert_not_equal(module_get_private_data(&mod_a), module_get_private_data(&mod_b));

	/* process() returns its call count plus the config param */
	zassert_ok(demo->set_config_param(&mod_a, 0xCAFE0000 | 100));
	zassert_equal(demo->process(&mod_a, NULL, 0, NULL, 0), 101);
	zassert_equal(demo->process(&mod_a, NULL, 0, NULL, 0), 102);
	zassert_equal(demo->process(&mod_b, NULL, 0, NULL, 0), 1);

	/* reset() clears the processing state, not the configuration */
	zassert_ok(demo->reset(&mod_a));
	zassert_equal(demo->process(&mod_a, NULL, 0, NULL, 0), 101);
	zassert_equal(demo->process(&mod_b, NULL, 0, NULL, 0), 2);
}

ZTEST(sof_rust_module_iface, test_free_drops_state)
{
	zassert_equal(rust_demo_live, 2);
	zassert_equal(allocs, 2);

	zassert_ok(demo->free(&mod_a));
	zassert_equal(rust_demo_live, 1);
	zassert_equal(allocs, 1);
	zassert_is_null(module_get_private_data(&mod_a));

	/* without state, free() does nothing and the others fail */
	zassert_ok(demo->free(&mod_a));
	zassert_equal(demo->process(&mod_a, NULL, 0, NULL, 0), -EINVAL);
	zassert_equal(demo->process(&mod_b, NULL, 0, NULL, 0), 1);
}

ZTEST(sof_rust_module_iface, test_init_without_memory)
{
	struct processing_module mod = {0};
	int ret;

	alloc_fails = true;
	ret = demo->init(&mod);
	alloc_fails = false;

	zassert_equal(ret, -ENOMEM);
	zassert_is_null(module_get_private_data(&mod));
	zassert_equal(rust_demo_live, 2);
}

ZTEST(sof_rust_module_iface, test_trigger_dispatches_arg)
{
	zassert_equal(rust_demo_module_interface.trigger(&mod_a, 0),    0,    "cmd=0 -> 0");
	zassert_equal(rust_demo_module_interface.trigger(&mod_a, 7),   -7,    "cmd=7 -> -7");
	zassert_equal(rust_demo_module_interface.trigger(&mod_a, 42),  -42,   "cmd=42 -> -42");
}

ZTEST(sof_rust_module_iface, test_set_config_param)
{
	zassert_equal(rust_demo_module_interface.set_config_param(&mod_a,
				0xCAFE0000), 0,
			"matching id is accepted");
	zassert_equal(rust_demo_module_interface.set_config_param(&mod_a,
				0xDEAD0000), -22,
			"non-matching id returns -EINVAL");
}

ZTEST(sof_rust_module_iface, test_default_methods_via_macro_left_null)
{
	/* `bind` / `unbind` were never opted into; their C slots stay NULL. */
	zassert_is_null(rust_demo_module_interface.bind, NULL);
	zassert_is_null(rust_demo_module_interface.unbind, NULL);
}

ZTEST_SUITE(sof_rust_module_iface, NULL, NULL, before, after, NULL);
