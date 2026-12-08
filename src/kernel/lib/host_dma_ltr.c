// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

/*
 * Latency tolerance of idle capture host DMA
 *
 * ACE calculates the latency tolerance (LTR) of each running host DMA from
 * its buffering. A capture host DMA that is running but has nothing to send,
 * such as a wake-on-voice capture waiting for a detection, still makes the
 * audio controller report a tolerance of about 1 ms for as long as the
 * stream is open. That keeps the platform out of the deeper S0ix substates.
 *
 * The sof_dma start and stop calls count the running host DMA channels, and
 * the host copier marks a capture channel idle with sof_dma_idle() while it
 * has nothing to send. While every running host DMA channel is marked idle,
 * the firmware takes over the host DMA LTR (SVCFG.DHDLD) and reports no
 * latency requirement. The host copier clears the mark before it writes data
 * for the DMA, which hands the LTR back to the hardware calculation.
 * Channels that are never marked idle, such as playback, chain DMA, probes
 * or library loading, keep the hardware LTR. They are registered before
 * their DMA starts, so they never transfer under the relaxed LTR.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <adsp_shim.h>
#include <sof/lib/dma.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

LOG_MODULE_REGISTER(host_dma_ltr, CONFIG_SOF_LOG_LEVEL);

/* SVCFG.DHDLD: the FW sets the LTR of host DMA in de-coupled mode */
#define HOST_DMA_LTR_SVCFG_DHDLD	BIT(0)
/* DfLTRC: non-snoop and snoop requirement, scale and value fields */
#define HOST_DMA_LTR_LTRC_FIELDS	(GENMASK(29, 16) | GENMASK(13, 0))

#define HOST_DMA_LTR_MAX_CHANNELS	32

struct host_dma_ltr_chan {
	const struct sof_dma *dma;	/**< NULL when the slot is free */
	uint32_t channel;
	bool idle;
};

static struct k_spinlock host_dma_ltr_lock;
static struct host_dma_ltr_chan host_dma_ltr_chans[HOST_DMA_LTR_MAX_CHANNELS];
static unsigned int host_dma_ltr_running;
static unsigned int host_dma_ltr_idle;
/* running channels without a slot, they are never idle */
static unsigned int host_dma_ltr_untracked;
static bool host_dma_ltr_relaxed;

/* the directions of @dma if it is a host DMA controller, otherwise 0 */
static uint32_t host_dma_ltr_dir(const struct sof_dma *dma)
{
#ifdef CONFIG_SOF_USERSPACE_INTERFACE_DMA
	const struct sof_dma_kinfo *kinfo = sof_dma_kinfo_get(dma);
	uint32_t dir = kinfo ? kinfo->dir : 0;
#else
	uint32_t dir = dma->plat_data.dir;
#endif

	return dir & (SOF_DMA_DIR_HMEM_TO_LMEM | SOF_DMA_DIR_LMEM_TO_HMEM);
}

static struct host_dma_ltr_chan *host_dma_ltr_find(const struct sof_dma *dma,
						   uint32_t channel)
{
	for (size_t i = 0; i < ARRAY_SIZE(host_dma_ltr_chans); i++)
		if (host_dma_ltr_chans[i].dma == dma &&
		    host_dma_ltr_chans[i].channel == channel)
			return &host_dma_ltr_chans[i];

	return NULL;
}

static struct host_dma_ltr_chan *host_dma_ltr_free_slot(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(host_dma_ltr_chans); i++)
		if (!host_dma_ltr_chans[i].dma)
			return &host_dma_ltr_chans[i];

	return NULL;
}

/*
 * The Zephyr HDA DMA driver changes other SVCFG bits (the L1 exit forcing)
 * from any core without a lock that is shared with this file. Until Zephyr
 * offers a serialized SVCFG update, keep the read-modify-write as short as
 * possible.
 */
static void host_dma_ltr_svcfg_update(uint32_t clear, uint32_t set)
{
	ACE_DfPMCCH.svcfg = (ACE_DfPMCCH.svcfg & ~clear) | set;
}

/* Called with the lock held. Returns true if the LTR mode changed. */
static bool host_dma_ltr_update(void)
{
	bool relax = host_dma_ltr_running && !host_dma_ltr_untracked &&
		     host_dma_ltr_idle == host_dma_ltr_running;

	if (relax == host_dma_ltr_relaxed)
		return false;

	host_dma_ltr_relaxed = relax;
	if (relax)
		host_dma_ltr_svcfg_update(0, HOST_DMA_LTR_SVCFG_DHDLD);
	else
		host_dma_ltr_svcfg_update(HOST_DMA_LTR_SVCFG_DHDLD, 0);
	/* no FW requirement in either mode: when the HW calculates the LTR,
	 * the host DMA value is the one reported
	 */
	ACE_DfPMCCH.dfltrc &= ~HOST_DMA_LTR_LTRC_FIELDS;

	return true;
}

static void host_dma_ltr_log(bool changed, bool relaxed)
{
	if (changed)
		LOG_INF("host DMA LTR %s", relaxed ? "relaxed, all host DMA idle" : "HW");
}

bool sof_dma_ltr_start(const struct sof_dma *dma, uint32_t channel)
{
	struct host_dma_ltr_chan *chan;
	k_spinlock_key_t key;
	bool changed, relaxed;

	if (!host_dma_ltr_dir(dma))
		return false;

	key = k_spin_lock(&host_dma_ltr_lock);

	if (host_dma_ltr_find(dma, channel)) {
		/* already running */
		k_spin_unlock(&host_dma_ltr_lock, key);
		return false;
	}

	chan = host_dma_ltr_free_slot();
	if (chan) {
		chan->dma = dma;
		chan->channel = channel;
		chan->idle = false;
	} else {
		host_dma_ltr_untracked++;
	}
	host_dma_ltr_running++;

	changed = host_dma_ltr_update();
	relaxed = host_dma_ltr_relaxed;
	k_spin_unlock(&host_dma_ltr_lock, key);

	if (!chan)
		LOG_WRN("host DMA LTR: no slot for channel %u, keeping the HW LTR", channel);
	host_dma_ltr_log(changed, relaxed);

	return true;
}

void sof_dma_ltr_stop(const struct sof_dma *dma, uint32_t channel)
{
	struct host_dma_ltr_chan *chan;
	k_spinlock_key_t key;
	bool changed, relaxed;

	if (!host_dma_ltr_dir(dma))
		return;

	key = k_spin_lock(&host_dma_ltr_lock);

	chan = host_dma_ltr_find(dma, channel);
	if (chan) {
		if (chan->idle)
			host_dma_ltr_idle--;
		chan->dma = NULL;
		host_dma_ltr_running--;
	} else if (host_dma_ltr_untracked) {
		host_dma_ltr_untracked--;
		host_dma_ltr_running--;
	}

	changed = host_dma_ltr_update();
	relaxed = host_dma_ltr_relaxed;
	k_spin_unlock(&host_dma_ltr_lock, key);

	host_dma_ltr_log(changed, relaxed);
}

int sof_dma_ltr_idle(const struct sof_dma *dma, uint32_t channel, bool idle)
{
	struct host_dma_ltr_chan *chan;
	k_spinlock_key_t key;
	bool changed, relaxed;

	/* only capture host DMA can be idle: playback needs the LTR to refill */
	if (host_dma_ltr_dir(dma) != SOF_DMA_DIR_LMEM_TO_HMEM)
		return -EINVAL;

	key = k_spin_lock(&host_dma_ltr_lock);

	chan = host_dma_ltr_find(dma, channel);
	if (!chan) {
		k_spin_unlock(&host_dma_ltr_lock, key);
		return -ENOENT;
	}

	if (chan->idle != idle) {
		chan->idle = idle;
		if (idle)
			host_dma_ltr_idle++;
		else
			host_dma_ltr_idle--;
	}

	changed = host_dma_ltr_update();
	relaxed = host_dma_ltr_relaxed;
	k_spin_unlock(&host_dma_ltr_lock, key);

	host_dma_ltr_log(changed, relaxed);

	return 0;
}
