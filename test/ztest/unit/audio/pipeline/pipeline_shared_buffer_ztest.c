// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <zephyr/ztest.h>

#include <sof/audio/buffer.h>
#include <sof/audio/component_ext.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/audio/pipeline.h>
#include <sof/audio/shared_buffer.h>
#include <zephyr/sys/dlist.h>
#include <rtos/alloc.h>

#include <string.h>

#define TEST_BUF_BYTES 256U

static const struct module_interface test_adapter_iface = { 0 };

static const struct comp_driver test_adapter_drv = {
	.type = SOF_COMP_MODULE_ADAPTER,
	.adapter_ops = &test_adapter_iface,
};

static const struct comp_driver test_kpb_drv = {
	.type = SOF_COMP_KPB,
};

struct test_edge_env {
	struct pipeline p;
	struct mod_alloc_ctx alloc;
	struct comp_dev comps[3];
	struct processing_module mods[3];
	struct comp_buffer *bufs[2];
};

static void test_init_adapter_comp(struct test_edge_env *env, unsigned int idx,
				   uint32_t max_sources, uint32_t max_sinks)
{
	struct comp_dev *dev = &env->comps[idx];
	struct processing_module *mod = &env->mods[idx];

	memset(dev, 0, sizeof(*dev));
	memset(mod, 0, sizeof(*mod));

	dev->drv = &test_adapter_drv;
	dev->ipc_config.type = SOF_COMP_NONE;
	dev->ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;
	dev->ipc_config.pipeline_id = env->p.pipeline_id;
	dev->ipc_config.core = env->p.core;
	dev->pipeline = &env->p;
	dev->mod = mod;
	mod->dev = dev;
	mod->max_sources = max_sources;
	mod->max_sinks = max_sinks;
	sys_dlist_init(&dev->bsource_list);
	sys_dlist_init(&dev->bsink_list);
}

static void test_init_kpb_comp(struct test_edge_env *env, unsigned int idx)
{
	struct comp_dev *dev = &env->comps[idx];

	memset(dev, 0, sizeof(*dev));

	dev->drv = &test_kpb_drv;
	dev->ipc_config.type = SOF_COMP_NONE;
	dev->ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;
	dev->ipc_config.pipeline_id = env->p.pipeline_id;
	dev->ipc_config.core = env->p.core;
	dev->pipeline = &env->p;
	sys_dlist_init(&dev->bsource_list);
	sys_dlist_init(&dev->bsink_list);
}

static struct comp_buffer *test_connect_edge(struct comp_dev *src, struct comp_dev *sink)
{
	struct comp_buffer *buf;

	buf = buffer_alloc(NULL, TEST_BUF_BYTES, 0, 64, false);
	zassert_not_null(buf, "buffer_alloc() failed");

	sink_set_min_free_space(audio_buffer_get_sink(&buf->audio_buffer), TEST_BUF_BYTES / 2U);
	source_set_min_available(audio_buffer_get_source(&buf->audio_buffer), TEST_BUF_BYTES / 2U);

	comp_buffer_set_source_component(buf, src);
	comp_buffer_set_sink_component(buf, sink);
	sys_dlist_append(&src->bsink_list, &buf->source_list);
	sys_dlist_append(&sink->bsource_list, &buf->sink_list);

	return buf;
}

static void test_env_init(struct test_edge_env *env)
{
	memset(env, 0, sizeof(*env));
	env->p.alloc = &env->alloc;
	env->p.pipeline_id = 1;
	env->p.core = 0;
	env->p.status = COMP_STATE_INIT;
}

static void test_env_cleanup(struct test_edge_env *env)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(env->bufs); i++) {
		if (env->bufs[i])
			buffer_free(env->bufs[i]);
	}
	shared_buffer_pool_free(env->p.shared_pool);
	env->p.shared_pool = NULL;
}

ZTEST(pipeline_shared_buffer_suite, test_ipc4_1to1_adapter_eligible)
{
	struct test_edge_env env;
	int ret;

	test_env_init(&env);
	test_init_adapter_comp(&env, 0, 1, 1);
	test_init_adapter_comp(&env, 1, 1, 1);
	env.bufs[0] = test_connect_edge(&env.comps[0], &env.comps[1]);

	ret = pipeline_complete(&env.p, &env.comps[0], &env.comps[1]);
	zassert_equal(ret, 0);
	zassert_true(env.bufs[0]->reset_on_drain,
		     "1:1 IPC4 adapter edge should enable reset_on_drain");
	zassert_is_null(env.p.shared_pool,
			"Single edge should not allocate a ping-pong pool");

	test_env_cleanup(&env);
}

ZTEST(pipeline_shared_buffer_suite, test_ipc4_native_kpb_excluded)
{
	struct test_edge_env env;
	int ret;

	test_env_init(&env);
	test_init_adapter_comp(&env, 0, 1, 1);
	test_init_kpb_comp(&env, 1);
	env.bufs[0] = test_connect_edge(&env.comps[0], &env.comps[1]);

	ret = pipeline_complete(&env.p, &env.comps[0], &env.comps[1]);
	zassert_equal(ret, 0);
	zassert_false(env.bufs[0]->reset_on_drain,
		      "Native SOF_COMP_KPB with ipc_config.type=0 must stay excluded");
	zassert_false(env.bufs[0]->uses_shared_pool);
	zassert_is_null(env.p.shared_pool);

	test_env_cleanup(&env);
}

ZTEST(pipeline_shared_buffer_suite, test_ipc4_multipin_adapters_excluded)
{
	struct test_edge_env env;
	int ret;

	/* Multi-source producer (e.g. mixout) -> 1:1 adapter */
	test_env_init(&env);
	test_init_adapter_comp(&env, 0, 4, 1);
	test_init_adapter_comp(&env, 1, 1, 1);
	env.bufs[0] = test_connect_edge(&env.comps[0], &env.comps[1]);

	ret = pipeline_complete(&env.p, &env.comps[0], &env.comps[1]);
	zassert_equal(ret, 0);
	zassert_false(env.bufs[0]->reset_on_drain,
		      "Multi-source adapter (max_sources > 1) must stay excluded");
	zassert_false(env.bufs[0]->uses_shared_pool);
	test_env_cleanup(&env);

	/* 1:1 adapter -> multi-sink consumer (e.g. mixin) */
	test_env_init(&env);
	test_init_adapter_comp(&env, 0, 1, 1);
	test_init_adapter_comp(&env, 1, 1, 4);
	env.bufs[0] = test_connect_edge(&env.comps[0], &env.comps[1]);

	ret = pipeline_complete(&env.p, &env.comps[0], &env.comps[1]);
	zassert_equal(ret, 0);
	zassert_false(env.bufs[0]->reset_on_drain,
		      "Multi-sink adapter (max_sinks > 1) must stay excluded");
	zassert_false(env.bufs[0]->uses_shared_pool);
	test_env_cleanup(&env);
}

ZTEST(pipeline_shared_buffer_suite, test_ipc4_opted_out_adapter_excluded)
{
	struct test_edge_env env;
	int ret;

	/* 1:1 adapter -> rate converter -> 1:1 adapter */
	test_env_init(&env);
	for (unsigned int i = 0; i < ARRAY_SIZE(env.comps); i++)
		test_init_adapter_comp(&env, i, 1, 1);
	env.mods[1].no_shared_buffer = true;
	env.bufs[0] = test_connect_edge(&env.comps[0], &env.comps[1]);
	env.bufs[1] = test_connect_edge(&env.comps[1], &env.comps[2]);

	ret = pipeline_complete(&env.p, &env.comps[0], &env.comps[2]);
	zassert_equal(ret, 0);
	zassert_false(env.bufs[0]->reset_on_drain,
		      "Input of a module with no_shared_buffer must stay excluded");
	zassert_false(env.bufs[1]->reset_on_drain,
		      "Output of a module with no_shared_buffer must stay excluded");
	zassert_is_null(env.p.shared_pool);

	test_env_cleanup(&env);
}

ZTEST_SUITE(pipeline_shared_buffer_suite, NULL, NULL, NULL, NULL, NULL);
