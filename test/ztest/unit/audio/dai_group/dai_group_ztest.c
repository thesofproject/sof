// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.
//
// These contents may have been developed with support from one or more
// Intel-operated generative artificial intelligence solutions.
//
// DAI group trigger tests.
//
// The DAIs are real DAI component devices, created and freed by the DAI
// component driver of src/audio/dai-zephyr.c, and the groups are managed by
// the real code of dai-zephyr.c and src/lib/dai.c. The tests assign and
// trigger the DAIs with dai_assign_group() and dai_common_trigger(), which the
// DAI component and the IPC4 DAI copier share. The hardware is modelled by
// fake Zephyr DAI and DMA devices, defined below, which record every call in a
// log, so that the tests can check which DAIs a trigger reaches, in which
// order, and the order of the DMA and DAI operations of each DAI. A failure
// can be injected into any recorded operation of any DAI.

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dai.h>
#include <zephyr/drivers/dma.h>

#include <rtos/sof.h>
#include <sof/audio/component_ext.h>
#include <sof/lib/dai.h>
#include <sof/lib/dma.h>
#include <zephyr/sys/dlist.h>
#include <ipc/dai.h>
#include <ipc/stream.h>
#include <copier/dai_copier.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>

/* DAIs available to the tests, the DMA channel of a DAI is its index */
#define TEST_NUM_DAIS	4

/* Hardware operations recorded by the fake devices */
enum hw_op {
	HW_NONE,
	HW_DMA_CONFIG,
	HW_DMA_START,
	HW_DMA_STOP,
	HW_DMA_SUSPEND,
	HW_DMA_RELEASE,
	HW_DAI_TRIGGER,
};

struct hw_call {
	enum hw_op op;
	int dai;	/* DAI index */
	int cmd;	/* enum dai_trigger_cmd for HW_DAI_TRIGGER, else 0 */
};

#define HW_LOG_SIZE	64

static struct hw_call hw_log[HW_LOG_SIZE];
static size_t hw_log_len;

/* Failure injected into one operation of one DAI */
static struct {
	enum hw_op op;
	int dai;
	int ret;
} hw_fail;

static int hw_record(enum hw_op op, int dai, int cmd)
{
	zassert_true(hw_log_len < HW_LOG_SIZE, "hardware call log overflow");
	hw_log[hw_log_len++] = (struct hw_call){ .op = op, .dai = dai, .cmd = cmd };

	return hw_fail.op == op && hw_fail.dai == dai ? hw_fail.ret : 0;
}

static void hw_inject_failure(enum hw_op op, int dai, int ret)
{
	hw_fail.op = op;
	hw_fail.dai = dai;
	hw_fail.ret = ret;
}

static void hw_log_clear(void)
{
	hw_log_len = 0;
}

/*
 * Fake Zephyr DAI devices, one per DAI. Only the trigger is used by the code
 * under test.
 */
struct fake_dai_config {
	int index;
};

static int fake_dai_trigger(const struct device *dev, enum dai_dir dir,
			    enum dai_trigger_cmd cmd)
{
	const struct fake_dai_config *cfg = dev->config;

	/* all the test DAIs are playback DAIs, SOF_IPC_STREAM_PLAYBACK is DAI_DIR_TX */
	zassert_equal(dir, DAI_DIR_TX);

	return hw_record(HW_DAI_TRIGGER, cfg->index, cmd);
}

static DEVICE_API(dai, fake_dai_api) = {
	.trigger = fake_dai_trigger,
};

#define FAKE_DAI_DEFINE(n)							\
	static const struct fake_dai_config fake_dai_config##n = { .index = n };\
	DEVICE_DEFINE(fake_dai##n, "fake_dai" #n, NULL, NULL, NULL,		\
		      &fake_dai_config##n, POST_KERNEL, 0, &fake_dai_api)

FAKE_DAI_DEFINE(0);
FAKE_DAI_DEFINE(1);
FAKE_DAI_DEFINE(2);
FAKE_DAI_DEFINE(3);

/* Fake Zephyr DMA device, shared by all DAIs, channel N belongs to DAI N */
static int fake_dma_config(const struct device *dev, uint32_t channel,
			   struct dma_config *config)
{
	return hw_record(HW_DMA_CONFIG, channel, 0);
}

static int fake_dma_start(const struct device *dev, uint32_t channel)
{
	return hw_record(HW_DMA_START, channel, 0);
}

static int fake_dma_stop(const struct device *dev, uint32_t channel)
{
	return hw_record(HW_DMA_STOP, channel, 0);
}

static int fake_dma_suspend(const struct device *dev, uint32_t channel)
{
	return hw_record(HW_DMA_SUSPEND, channel, 0);
}

static void fake_dma_chan_release(const struct device *dev, uint32_t channel)
{
	hw_record(HW_DMA_RELEASE, channel, 0);
}

static DEVICE_API(dma, fake_dma_api) = {
	.config = fake_dma_config,
	.start = fake_dma_start,
	.stop = fake_dma_stop,
	.suspend = fake_dma_suspend,
	.chan_release = fake_dma_chan_release,
};

/* dma_release_channel() needs the generic DMA context */
static ATOMIC_DEFINE(fake_dma_channels, TEST_NUM_DAIS);

static struct dma_context fake_dma_context = {
	.magic = DMA_MAGIC,
	.dma_channels = TEST_NUM_DAIS,
	.atomic = fake_dma_channels,
};

DEVICE_DEFINE(fake_dma, "fake_dma", NULL, NULL, &fake_dma_context, NULL, POST_KERNEL, 0,
	      &fake_dma_api);

/* SOF DAI objects of the fake DAIs */
static struct dai test_dais[TEST_NUM_DAIS] = {
	/*
	 * HDA DMA: RELEASE does not reset the DMA buffer, which these tests do
	 * not allocate (and, as playback DAIs, they do not zero it either).
	 */
	{ .index = 0, .type = SOF_DAI_INTEL_HDA, .dma_caps = SOF_DMA_CAP_HDA,
	  .dev = DEVICE_GET(fake_dai0) },
	{ .index = 1, .type = SOF_DAI_INTEL_HDA, .dma_caps = SOF_DMA_CAP_HDA,
	  .dev = DEVICE_GET(fake_dai1) },
	{ .index = 2, .type = SOF_DAI_INTEL_HDA, .dma_caps = SOF_DMA_CAP_HDA,
	  .dev = DEVICE_GET(fake_dai2) },
	{ .index = 3, .type = SOF_DAI_INTEL_HDA, .dma_caps = SOF_DMA_CAP_HDA,
	  .dev = DEVICE_GET(fake_dai3) },
};

/* SOF DMA object of the fake DMA */
static struct sof_dma test_dma = {
	.z_dev = DEVICE_GET(fake_dma),
};

/*
 * DAI and DMA lookup, in place of src/kernel/lib/dai-kernel.c and
 * src/kernel/lib/dma-kernel.c, called by dai_common_new() and
 * dai_common_free()
 */
/*
 * The native_sim models: two virtual DAIs (app.overlay, dai_virtual.c) on the
 * POSIX DMA model (dma.c), whose channels assert their state transitions.
 * They are DAI indices SIM_DAI_FIRST and up, on DMA device SIM_DMA_DEV.
 */
#define SIM_NUM_DAIS	2
#define SIM_DAI_FIRST	8
#define SIM_DMA_DEV	1

static struct dai sim_dais[SIM_NUM_DAIS] = {
	{ .index = SIM_DAI_FIRST, .type = SOF_DAI_INTEL_HDA, .dma_caps = SOF_DMA_CAP_HDA,
	  .dma_dev = SIM_DMA_DEV, .dev = DEVICE_DT_GET(DT_NODELABEL(sim_dai0)) },
	{ .index = SIM_DAI_FIRST + 1, .type = SOF_DAI_INTEL_HDA, .dma_caps = SOF_DMA_CAP_HDA,
	  .dma_dev = SIM_DMA_DEV, .dev = DEVICE_DT_GET(DT_NODELABEL(sim_dai1)) },
};

/* z_dev is looked up by name: the DMA model's devices are not in the devicetree */
static struct sof_dma sim_dma;

struct dai *dai_get(uint32_t type, uint32_t index, uint32_t flags)
{
	zassert_equal(type, SOF_DAI_INTEL_HDA);
	if (index >= SIM_DAI_FIRST && index < SIM_DAI_FIRST + SIM_NUM_DAIS)
		return &sim_dais[index - SIM_DAI_FIRST];
	zassert_true(index < TEST_NUM_DAIS, "no DAI %u", index);

	return &test_dais[index];
}

void dai_put(struct dai *dai)
{
}

struct sof_dma *z_impl_sof_dma_get(uint32_t dir, uint32_t cap, uint32_t dev, uint32_t flags)
{
	return dev == SIM_DMA_DEV ? &sim_dma : &test_dma;
}

void z_impl_sof_dma_put(struct sof_dma *dma)
{
	zassert_true(dma == &test_dma || dma == &sim_dma);
}

/* DAI component devices of the current test, freed by the after() hook */
static struct comp_dev *test_devs[TEST_NUM_DAIS];

static const struct comp_driver *dai_driver_get(void)
{
	struct comp_driver_list *drivers = comp_drivers_get();
	sys_dnode_t *item;

	SYS_DLIST_FOR_EACH_NODE(&drivers->list, item) {
		struct comp_driver_info *info = container_of(item, struct comp_driver_info,
							     list);

		if (info->drv->type == SOF_COMP_DAI)
			return info->drv;
	}

	return NULL;
}

/* Create the DAI component of DAI @index, ready to be triggered */
static void test_dai_new(int index)
{
	const struct comp_driver *drv = dai_driver_get();
	struct comp_ipc_config config = {
		.id = index,
		.type = SOF_COMP_DAI,
	};
	struct ipc_config_dai dai_cfg = {
		.direction = SOF_IPC_STREAM_PLAYBACK,
		.dai_index = index,
		.type = SOF_DAI_INTEL_HDA,
	};
	struct comp_dev *dev;
	struct dai_data *dd;

	zassert_not_null(drv, "DAI component driver not registered");
	zassert_is_null(test_devs[index], "DAI %d already created", index);

	dev = drv->ops.create(drv, &config, &dai_cfg);
	zassert_not_null(dev, "cannot create DAI %d", index);
	dev->direction = SOF_IPC_STREAM_PLAYBACK;
	test_devs[index] = dev;

	dd = comp_get_drvdata(dev);
	zassert_equal(dd->dai, &test_dais[index]);
	zassert_equal(dd->dma, &test_dma);
	zassert_is_null(dd->group);

	/* the DMA channel is normally assigned by dai_config_dma_channel() */
	dd->chan_index = index;
}

/* Free the DAI component of DAI @index, as the IPC does */
static void test_dai_free(int index)
{
	struct comp_dev *dev = test_devs[index];

	test_devs[index] = NULL;
	comp_free(dev);
}

static struct dai_data *dd_of(int index)
{
	return comp_get_drvdata(test_devs[index]);
}

static int test_assign(int index, uint32_t group_id)
{
	return dai_assign_group(dd_of(index), test_devs[index], group_id);
}

static int test_trigger(int index, int cmd)
{
	return dai_common_trigger(dd_of(index), test_devs[index], cmd);
}

static const char *hw_op_name(enum hw_op op)
{
	static const char * const names[] = {
		[HW_NONE] = "none",
		[HW_DMA_CONFIG] = "dma_config",
		[HW_DMA_START] = "dma_start",
		[HW_DMA_STOP] = "dma_stop",
		[HW_DMA_SUSPEND] = "dma_suspend",
		[HW_DMA_RELEASE] = "dma_release",
		[HW_DAI_TRIGGER] = "dai_trigger",
	};

	return op < ARRAY_SIZE(names) ? names[op] : "?";
}

/* Expected hardware call log */
static struct hw_call hw_exp[HW_LOG_SIZE];
static size_t hw_exp_len;

static void expect_hw(enum hw_op op, int dai, int cmd)
{
	zassert_true(hw_exp_len < HW_LOG_SIZE, "expected call log overflow");
	hw_exp[hw_exp_len++] = (struct hw_call){ .op = op, .dai = dai, .cmd = cmd };
}

/*
 * Expect the hardware operations of DAI @dai for trigger command @cmd, in the
 * order of dai_comp_trigger_internal() with the default
 * CONFIG_COMP_DAI_STOP_TRIGGER_ORDER_REVERSE=n
 */
static void expect_triggered(int cmd, int dai)
{
	switch (cmd) {
	case COMP_TRIGGER_START:
		expect_hw(HW_DMA_START, dai, 0);
		expect_hw(HW_DAI_TRIGGER, dai, DAI_TRIGGER_START);
		break;
	case COMP_TRIGGER_RELEASE:
		expect_hw(HW_DMA_STOP, dai, 0);
		expect_hw(HW_DMA_CONFIG, dai, 0);
		expect_hw(HW_DMA_START, dai, 0);
		expect_hw(HW_DAI_TRIGGER, dai, DAI_TRIGGER_START);
		break;
	case COMP_TRIGGER_STOP:
		expect_hw(HW_DAI_TRIGGER, dai, DAI_TRIGGER_STOP);
		expect_hw(HW_DMA_STOP, dai, 0);
		break;
	case COMP_TRIGGER_PAUSE:
		expect_hw(HW_DAI_TRIGGER, dai, DAI_TRIGGER_PAUSE);
		expect_hw(HW_DMA_SUSPEND, dai, 0);
		break;
	default:
		zassert_unreachable("command %d not modelled", cmd);
	}
}

static void expect_triggered_dais(int cmd, const int *dais, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		expect_triggered(cmd, dais[i]);
}

/* Expect the DAIs of the arguments to be triggered with @cmd, in this order */
#define EXPECT_TRIGGERED(cmd, ...)						\
	expect_triggered_dais(cmd, (const int[]){ __VA_ARGS__ },		\
			      sizeof((const int[]){ __VA_ARGS__ }) / sizeof(int))

/* Check the hardware call log against the expected one, and clear both */
static void check_hw_log(void)
{
	size_t n = hw_exp_len;
	size_t i;

	for (i = 0; i < MIN(n, hw_log_len); i++)
		zassert_true(hw_log[i].op == hw_exp[i].op && hw_log[i].dai == hw_exp[i].dai &&
			     hw_log[i].cmd == hw_exp[i].cmd,
			     "call %zu: got %s dai %d cmd %d, expected %s dai %d cmd %d", i,
			     hw_op_name(hw_log[i].op), hw_log[i].dai, hw_log[i].cmd,
			     hw_op_name(hw_exp[i].op), hw_exp[i].dai, hw_exp[i].cmd);

	if (hw_log_len > n)
		zassert_unreachable("unexpected call %zu: %s dai %d cmd %d", n,
				    hw_op_name(hw_log[n].op), hw_log[n].dai, hw_log[n].cmd);

	zassert_equal(hw_log_len, n, "%zu hardware calls, expected %zu", hw_log_len, n);
	hw_log_clear();
	hw_exp_len = 0;
}

/* Create DAIs 0, 1 and 2 and assign them to group @group_id in this order */
static struct dai_group *test_group_of_3(uint32_t group_id)
{
	struct dai_group *group;
	int i;

	for (i = 0; i < 3; i++) {
		test_dai_new(i);
		zassert_equal(test_assign(i, group_id), 0);
	}

	group = dd_of(0)->group;
	zassert_not_null(group);
	zassert_equal(dd_of(1)->group, group);
	zassert_equal(dd_of(2)->group, group);
	zassert_equal(group->group_id, group_id);
	zassert_equal(group->num_dais, 3);

	return group;
}

/*
 * dai_group_get() and dai_group_put(): one group per ID, with a DAI count, and
 * a group that loses its last DAI is marked unused and reused for the next new
 * ID.
 */
ZTEST(dai_group, test_group_get_put)
{
	struct dai_group *g1, *g2, *g3;

	g1 = dai_group_get(11, DAI_CREAT);
	zassert_not_null(g1);
	zassert_equal(g1->group_id, 11);
	zassert_equal(g1->num_dais, 1);

	/* the same ID gives the same group, with or without DAI_CREAT */
	zassert_equal(dai_group_get(11, DAI_CREAT), g1);
	zassert_equal(g1->num_dais, 2);
	zassert_equal(dai_group_get(11, 0), g1);
	zassert_equal(g1->num_dais, 3);

	/* another ID gives another group */
	g2 = dai_group_get(12, DAI_CREAT);
	zassert_not_null(g2);
	zassert_not_equal(g2, g1);
	zassert_equal(g2->group_id, 12);
	zassert_equal(g2->num_dais, 1);

	/* group ID 0 means no group, it cannot be requested */
	zassert_is_null(dai_group_get(0, DAI_CREAT));

	dai_group_put(g1);
	dai_group_put(g1);
	zassert_equal(g1->num_dais, 1);
	zassert_equal(g1->group_id, 11);

	/* the last DAI marks the group unused, with ID 0 */
	dai_group_put(g1);
	zassert_equal(g1->num_dais, 0);
	zassert_equal(g1->group_id, 0);

	/* and it is reused for a new ID */
	g3 = dai_group_get(13, DAI_CREAT);
	zassert_equal(g3, g1);
	zassert_equal(g3->group_id, 13);
	zassert_equal(g3->num_dais, 1);

	/* the other group is not affected */
	zassert_equal(g2->group_id, 12);
	zassert_equal(g2->num_dais, 1);

	dai_group_put(g3);
	dai_group_put(g2);
	zassert_equal(g3->group_id, 0);
	zassert_equal(g2->group_id, 0);
}

/*
 * dai_assign_group(): a DAI joins a group once, assigning it to the same group
 * again does nothing and assigning it to another group fails.
 */
ZTEST(dai_group, test_assign_group)
{
	struct dai_group *group;

	test_dai_new(0);
	test_dai_new(1);

	zassert_equal(test_assign(0, 21), 0);
	group = dd_of(0)->group;
	zassert_not_null(group);
	zassert_equal(group->group_id, 21);
	zassert_equal(group->num_dais, 1);

	/* the same group again is a no-op */
	zassert_equal(test_assign(0, 21), 0);
	zassert_equal(dd_of(0)->group, group);
	zassert_equal(group->num_dais, 1);

	/* another group is rejected, and the DAI stays in its group */
	zassert_equal(test_assign(0, 22), -EINVAL);
	zassert_equal(dd_of(0)->group, group);
	zassert_equal(group->group_id, 21);
	zassert_equal(group->num_dais, 1);

	zassert_equal(test_assign(1, 21), 0);
	zassert_equal(dd_of(1)->group, group);
	zassert_equal(group->num_dais, 2);

	/* DAI 0 joined the group once, so the group trigger reaches it once */
	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	check_hw_log();
	zassert_equal(test_trigger(1, COMP_TRIGGER_START), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 1, 0);
	check_hw_log();
}

/*
 * Atomic group trigger: the DAIs that receive a command first trigger no
 * hardware, the last one triggers every DAI of the group, once each, in the
 * group order, which is the most recently assigned DAI first, whatever the
 * order in which the DAIs receive the command.
 */
ZTEST(dai_group, test_group_trigger)
{
	struct dai_group *group = test_group_of_3(31);

	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	zassert_equal(group->trigger_counter, 2);
	zassert_equal(test_trigger(1, COMP_TRIGGER_START), 0);
	zassert_equal(group->trigger_counter, 1);
	check_hw_log();
	zassert_equal(test_trigger(2, COMP_TRIGGER_START), 0);
	zassert_equal(group->trigger_counter, 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 2, 1, 0);
	check_hw_log();

	zassert_equal(test_trigger(2, COMP_TRIGGER_PAUSE), 0);
	zassert_equal(test_trigger(0, COMP_TRIGGER_PAUSE), 0);
	check_hw_log();
	zassert_equal(test_trigger(1, COMP_TRIGGER_PAUSE), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_PAUSE, 2, 1, 0);
	check_hw_log();

	zassert_equal(test_trigger(1, COMP_TRIGGER_RELEASE), 0);
	zassert_equal(test_trigger(2, COMP_TRIGGER_RELEASE), 0);
	check_hw_log();
	zassert_equal(test_trigger(0, COMP_TRIGGER_RELEASE), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_RELEASE, 2, 1, 0);
	check_hw_log();

	zassert_equal(test_trigger(1, COMP_TRIGGER_STOP), 0);
	zassert_equal(test_trigger(0, COMP_TRIGGER_STOP), 0);
	check_hw_log();
	zassert_equal(test_trigger(2, COMP_TRIGGER_STOP), 0);
	zassert_equal(group->trigger_counter, 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_STOP, 2, 1, 0);
	check_hw_log();
}

/*
 * Result of a group trigger: every DAI of the group is triggered, even if one
 * fails, and the group trigger returns the result of the last DAI triggered,
 * the first one assigned, so the error of any other DAI is lost. A DAI whose
 * DMA fails to start does not trigger its DAI. dai_comp_trigger_internal()
 * ignores the result of the DAI hardware trigger.
 */
ZTEST(dai_group, test_group_trigger_error)
{
	test_group_of_3(41);

	/* the DMA of the first DAI triggered fails to start: the error is lost */
	hw_inject_failure(HW_DMA_START, 2, -EIO);
	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	zassert_equal(test_trigger(1, COMP_TRIGGER_START), 0);
	zassert_equal(test_trigger(2, COMP_TRIGGER_START), 0);
	expect_hw(HW_DMA_START, 2, 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 1, 0);
	check_hw_log();

	/* the DMA of the last DAI triggered fails: the group returns its error */
	hw_inject_failure(HW_DMA_START, 0, -EBUSY);
	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	zassert_equal(test_trigger(1, COMP_TRIGGER_START), 0);
	zassert_equal(test_trigger(2, COMP_TRIGGER_START), -EBUSY);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 2, 1);
	expect_hw(HW_DMA_START, 0, 0);
	check_hw_log();

	/* same for the DMA suspend on PAUSE */
	hw_inject_failure(HW_DMA_SUSPEND, 0, -ENODEV);
	zassert_equal(test_trigger(0, COMP_TRIGGER_PAUSE), 0);
	zassert_equal(test_trigger(1, COMP_TRIGGER_PAUSE), 0);
	zassert_equal(test_trigger(2, COMP_TRIGGER_PAUSE), -ENODEV);
	EXPECT_TRIGGERED(COMP_TRIGGER_PAUSE, 2, 1, 0);
	check_hw_log();

	/* a DAI hardware trigger failure is not reported */
	hw_inject_failure(HW_DAI_TRIGGER, 0, -EIO);
	zassert_equal(test_trigger(0, COMP_TRIGGER_RELEASE), 0);
	zassert_equal(test_trigger(1, COMP_TRIGGER_RELEASE), 0);
	zassert_equal(test_trigger(2, COMP_TRIGGER_RELEASE), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_RELEASE, 2, 1, 0);
	check_hw_log();
}

/*
 * A DAI that receives another command while a group trigger is pending gets
 * -EAGAIN and does not count for the pending trigger, which still happens when
 * the remaining DAIs receive the original command.
 */
ZTEST(dai_group, test_group_trigger_busy)
{
	struct dai_group *group = test_group_of_3(51);

	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	zassert_equal(test_trigger(1, COMP_TRIGGER_STOP), -EAGAIN);
	zassert_equal(test_trigger(2, COMP_TRIGGER_PAUSE), -EAGAIN);
	zassert_equal(group->trigger_cmd, COMP_TRIGGER_START);
	zassert_equal(group->trigger_counter, 2);
	check_hw_log();

	zassert_equal(test_trigger(1, COMP_TRIGGER_START), 0);
	check_hw_log();
	zassert_equal(test_trigger(2, COMP_TRIGGER_START), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 2, 1, 0);
	check_hw_log();

	/* the group takes another command once the trigger is done */
	zassert_equal(test_trigger(1, COMP_TRIGGER_STOP), 0);
	zassert_equal(group->trigger_cmd, COMP_TRIGGER_STOP);
	zassert_equal(test_trigger(0, COMP_TRIGGER_STOP), 0);
	check_hw_log();
	zassert_equal(test_trigger(2, COMP_TRIGGER_STOP), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_STOP, 2, 1, 0);
	check_hw_log();
}

/* A DAI that is not in a group triggers its own hardware immediately */
ZTEST(dai_group, test_no_group_trigger)
{
	test_group_of_3(61);
	test_dai_new(3);

	zassert_equal(test_trigger(3, COMP_TRIGGER_START), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 3);
	check_hw_log();

	/* also while a group trigger is pending */
	zassert_equal(test_trigger(0, COMP_TRIGGER_STOP), 0);
	check_hw_log();
	zassert_equal(test_trigger(3, COMP_TRIGGER_STOP), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_STOP, 3);
	check_hw_log();

	/* and it returns its own error */
	hw_inject_failure(HW_DMA_START, 3, -EIO);
	zassert_equal(test_trigger(3, COMP_TRIGGER_START), -EIO);
	expect_hw(HW_DMA_START, 3, 0);
	check_hw_log();

	/* the pending group trigger is not affected */
	zassert_equal(test_trigger(1, COMP_TRIGGER_STOP), 0);
	zassert_equal(test_trigger(2, COMP_TRIGGER_STOP), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_STOP, 2, 1, 0);
	check_hw_log();
}

/*
 * A DAI that is freed leaves its group: the group trigger then waits only for
 * the remaining DAIs, and reaches only them.
 */
ZTEST(dai_group, test_free_leaves_group)
{
	struct dai_group *group = test_group_of_3(71);

	test_dai_free(1);
	zassert_equal(group->num_dais, 2);
	zassert_equal(group->group_id, 71);
	expect_hw(HW_DMA_RELEASE, 1, 0);
	check_hw_log();

	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	check_hw_log();
	zassert_equal(test_trigger(2, COMP_TRIGGER_START), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 2, 0);
	check_hw_log();

	/* a DAI that joins later is triggered first */
	test_dai_new(3);
	zassert_equal(test_assign(3, 71), 0);
	zassert_equal(dd_of(3)->group, group);
	zassert_equal(group->num_dais, 3);
	zassert_equal(test_trigger(0, COMP_TRIGGER_STOP), 0);
	zassert_equal(test_trigger(3, COMP_TRIGGER_STOP), 0);
	check_hw_log();
	zassert_equal(test_trigger(2, COMP_TRIGGER_STOP), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_STOP, 3, 2, 0);
	check_hw_log();

	/* the last DAI to leave releases the group */
	test_dai_free(0);
	test_dai_free(2);
	zassert_equal(group->num_dais, 1);
	test_dai_free(3);
	zassert_equal(group->num_dais, 0);
	zassert_equal(group->group_id, 0);
	expect_hw(HW_DMA_RELEASE, 0, 0);
	expect_hw(HW_DMA_RELEASE, 2, 0);
	expect_hw(HW_DMA_RELEASE, 3, 0);
	check_hw_log();
}

/* A group of one DAI triggers at once, also when the others have left it */
ZTEST(dai_group, test_single_dai_group)
{
	struct dai_group *group;

	test_dai_new(0);
	zassert_equal(test_assign(0, 81), 0);
	group = dd_of(0)->group;
	zassert_equal(group->num_dais, 1);

	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	zassert_equal(group->trigger_counter, 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 0);
	check_hw_log();

	zassert_equal(test_trigger(0, COMP_TRIGGER_STOP), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_STOP, 0);
	check_hw_log();

	test_dai_free(0);
	expect_hw(HW_DMA_RELEASE, 0, 0);
	check_hw_log();

	group = test_group_of_3(82);
	test_dai_free(0);
	test_dai_free(1);
	zassert_equal(group->num_dais, 1);
	expect_hw(HW_DMA_RELEASE, 0, 0);
	expect_hw(HW_DMA_RELEASE, 1, 0);
	check_hw_log();

	zassert_equal(test_trigger(2, COMP_TRIGGER_START), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_START, 2);
	check_hw_log();
}

/*
 * A group released while a trigger was pending starts from a clean state when
 * it is reused for another group ID.
 */
ZTEST(dai_group, test_released_group_reset)
{
	struct dai_group *group = test_group_of_3(91);
	struct dai_group *reused;
	int i;

	zassert_equal(test_trigger(0, COMP_TRIGGER_START), 0);
	zassert_equal(test_trigger(1, COMP_TRIGGER_START), 0);
	zassert_equal(group->trigger_counter, 1);
	check_hw_log();

	for (i = 0; i < 3; i++) {
		test_dai_free(i);
		expect_hw(HW_DMA_RELEASE, i, 0);
	}
	check_hw_log();
	zassert_equal(group->group_id, 0);
	zassert_equal(group->trigger_counter, 0);

	test_dai_new(0);
	test_dai_new(1);
	zassert_equal(test_assign(0, 92), 0);
	zassert_equal(test_assign(1, 92), 0);
	reused = dd_of(0)->group;
	zassert_equal(reused, group);
	zassert_equal(reused->num_dais, 2);

	zassert_equal(test_trigger(0, COMP_TRIGGER_STOP), 0);
	check_hw_log();
	zassert_equal(test_trigger(1, COMP_TRIGGER_STOP), 0);
	EXPECT_TRIGGERED(COMP_TRIGGER_STOP, 1, 0);
	check_hw_log();
}

static void dai_group_before(void *fixture)
{
	hw_log_clear();
	hw_exp_len = 0;
	hw_inject_failure(HW_NONE, 0, 0);
}

static void dai_group_after(void *fixture)
{
	int i;

	for (i = 0; i < TEST_NUM_DAIS; i++)
		if (test_devs[i])
			test_dai_free(i);
}

ZTEST_SUITE(dai_group, NULL, NULL, dai_group_before, dai_group_after, NULL);

/*
 * The group trigger on the native_sim virtual DAI and POSIX DMA models. The DMA
 * model asserts that each channel is configured and started only when stopped,
 * and suspended or stopped only when started, so a wrong sequence of DMA
 * operations in any step fails the test.
 */
static struct comp_dev *sim_devs[SIM_NUM_DAIS];
static struct dma_config sim_dma_config[SIM_NUM_DAIS];

static void sim_dai_new(int i)
{
	const struct comp_driver *drv = dai_driver_get();
	struct comp_ipc_config config = {
		.id = SIM_DAI_FIRST + i,
		.type = SOF_COMP_DAI,
	};
	struct ipc_config_dai dai_cfg = {
		.direction = SOF_IPC_STREAM_PLAYBACK,
		.dai_index = SIM_DAI_FIRST + i,
		.type = SOF_DAI_INTEL_HDA,
	};
	struct dai_data *dd;

	sim_devs[i] = drv->ops.create(drv, &config, &dai_cfg);
	zassert_not_null(sim_devs[i]);
	sim_devs[i]->direction = SOF_IPC_STREAM_PLAYBACK;

	dd = comp_get_drvdata(sim_devs[i]);
	zassert_equal(dd->dma, &sim_dma);
	/* normally set up by dai_config_dma_channel() and dai_params() */
	dd->chan_index = i;
	dd->z_config = &sim_dma_config[i];
}

ZTEST(dai_group_sim, test_sim_group_trigger)
{
	static const int cmds[] = {
		COMP_TRIGGER_START, COMP_TRIGGER_PAUSE, COMP_TRIGGER_RELEASE, COMP_TRIGGER_STOP,
	};
	struct dai_data *dd[SIM_NUM_DAIS];
	size_t c;
	int i;

	sim_dma.z_dev = device_get_binding("pzdma0");
	zassert_not_null(sim_dma.z_dev);
	for (i = 0; i < SIM_NUM_DAIS; i++) {
		zassert_true(device_is_ready(sim_dais[i].dev));
		sim_dai_new(i);
		dd[i] = comp_get_drvdata(sim_devs[i]);
		zassert_equal(dai_assign_group(dd[i], sim_devs[i], 101), 0);
	}

	for (c = 0; c < ARRAY_SIZE(cmds); c++)
		for (i = 0; i < SIM_NUM_DAIS; i++)
			zassert_equal(dai_common_trigger(dd[i], sim_devs[i], cmds[c]), 0,
				      "command %d on DAI %d", cmds[c], i);

	/* both channels are stopped: the DMA model only configures those */
	for (i = 0; i < SIM_NUM_DAIS; i++)
		zassert_equal(sof_dma_config(&sim_dma, i, &sim_dma_config[i]), 0);
}

static void dai_group_sim_after(void *fixture)
{
	int i;

	for (i = 0; i < SIM_NUM_DAIS; i++) {
		if (!sim_devs[i])
			continue;
		((struct dai_data *)comp_get_drvdata(sim_devs[i]))->z_config = NULL;
		comp_free(sim_devs[i]);
		sim_devs[i] = NULL;
	}
}

ZTEST_SUITE(dai_group_sim, NULL, NULL, NULL, dai_group_sim_after, NULL);
