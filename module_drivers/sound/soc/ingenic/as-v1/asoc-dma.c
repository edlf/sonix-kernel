/*
 *  sound/soc/ingenic/asoc-dma.c
 *  ALSA Soc Audio Layer -- ingenic audio dma platform driver
 *
 *  Copyright 2014 Ingenic Semiconductor Co.,Ltd
 *  cli <chen.li@ingenic.com>
 *
 *  This program is free software; you can redistribute  it and/or modify it
 *  under  the terms of  the GNU General  Public License as published by the
 *  Free Software Foundation;  either version 2 of the  License, or (at your
 *  option) any later version.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/spinlock.h>
#include <linux/platform_device.h>
#include <linux/interrupt.h>
#include <linux/mm.h>
#include <linux/io.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <sound/soc.h>
#include <sound/pcm.h>
#include <sound/soc-dai.h>
#include <sound/pcm_params.h>
#include <sound/dmaengine_pcm.h>
#include <linux/of.h>
#include <linux/of_dma.h>
#include <linux/delay.h>
#include "asoc-dma.h"
#include "asoc-aic.h"
#include "assert.h"

#ifndef CONFIG_SND_X1600_AIC_IF_SEND_INVALID_DATA
#define SEND_INVALID_DATA 0
#else
#define SEND_INVALID_DATA 1
#endif

#ifndef CONFIG_SND_X1600_AIC_IF_SEND_INVALID_DATA_EVERYTIME
#define SEND_INVALID_DATA_EVERYTIME 0
#else
#define SEND_INVALID_DATA_EVERYTIME 1
#endif

#ifndef CONFIG_SND_X1600_AIC_SEND_INVALID_DATA_TIME_MS
#define CONFIG_SND_X1600_AIC_SEND_INVALID_DATA_TIME_MS (0)
#endif

static int aic_if_send_invalid_data = SEND_INVALID_DATA;
static int aic_if_send_invalid_data_everytime = SEND_INVALID_DATA_EVERYTIME;
static int aic_send_invalid_data_time_ms =
	CONFIG_SND_X1600_AIC_SEND_INVALID_DATA_TIME_MS;

static int asoc_dma_debug = 0;
module_param(asoc_dma_debug, int, 0644);

#define DMA_DEBUG_MSG(msg...)                            \
	do {                                             \
		if (asoc_dma_debug)                      \
			printk(KERN_DEBUG "ADMA: " msg); \
	} while (0)
#define DMA_SUBSTREAM_MSG(substream, msg...)                               \
	do {                                                               \
		if (asoc_dma_debug) {                                      \
			printk(KERN_DEBUG "ADMA[%s][%s]:",                 \
			       substream->stream ==                        \
					       SNDRV_PCM_STREAM_PLAYBACK ? \
				       "replay" :                          \
				       "record",                           \
			       substream->pcm->id);                        \
			printk(KERN_DEBUG msg);                            \
		}                                                          \
	} while (0)

/*
 * One interrupt a period: 64 KiB is 186 ms at 24/44.1 and 43 ms at 24/192,
 * with the buffer still four of them. A descriptor counts up to 16 MiB.
 */
#define INGENIC_DMA_BUFFERSIZE_MAX	(256 * 1024)
#define INGENIC_DMA_PERIODSIZE_MAX	(64 * 1024)
/*
 * All of it from boot. ALSA holds the buffer to what is preallocated (32 KiB
 * here made that 21 ms at 24/192, 375 interrupts a second), and after a while
 * there is seldom 256 KiB in one piece left to allocate at an open.
 */
#define INGENIC_DMA_BUFFERSIZE_PREALLOC	INGENIC_DMA_BUFFERSIZE_MAX
struct ingenic_dma_pcm {
	struct dma_chan *chan[SNDRV_PCM_STREAM_LAST + 1];
	struct snd_soc_component_driver dai;
	const struct snd_pcm_hardware *hardware;
	unsigned int prealloc_buffersize;
	int no_residue;
};
#define soc_platform_to_ingenicpcm(x) \
	container_of(x, struct ingenic_dma_pcm, platform)

#define BUFFER_ALIGN 32

static inline void *pcm_alloc_coherent(struct device *dev, int size)
{
	dma_addr_t dma_handle;
	void *mem = dma_alloc_coherent(dev, size, &dma_handle, GFP_KERNEL);

	assert(mem);

	return (void *)CKSEG0ADDR(mem);
}

static void pcm_start_playback(struct snd_pcm_substream *substream,
			       struct device *aic)
{
	int i;
	int n;
	int timeout = 1000;

	__aic_enable(aic);
	__i2s_enable_replay(aic);

	for (i = 0; i < 32; i++) {
		n = __aic_read_tfl(aic);
		if (n > 32)
			break;
		__aic_write_txfifo(aic, 0);
	}

	__aic_clear_tur(aic);
	__aic_flush_txfifo(aic);
	while (__aic_read_tfl(aic)) {
		printk("__aic_read_tfl(aic) = %x\n", __aic_read_tfl(aic));
		if (--timeout < 0) {
			panic("AIC: failed to wait tx fifo empty: %x\n",
			      ingenic_aic_read_reg(aic, AICSR));
		}
	}

	__i2s_enable_transmit_dma(aic);
}

static void pcm_stop_playback(struct snd_pcm_substream *substream,
			      struct device *aic)
{
	int timeout = 15;

	__i2s_disable_transmit_dma(aic);
	__i2s_disable_replay(aic);
	__aic_flush_txfifo(aic);
	while (__aic_read_tfl(aic)) {
		mdelay(1);
		if (--timeout < 0) {
			panic("AIC: failed to wait tx fifo empty: %x\n",
			      ingenic_aic_read_reg(aic, AICSR));
		}
	}

	__aic_disable(aic);
	snd_pcm_period_elapsed(substream);
}

static int
ingenic_pcm_invalid_data_cyclic(struct ingenic_pcm_runtime_data *prtd,
				unsigned char *dma_buf, unsigned int size,
				struct snd_pcm_hw_params *params)
{
	struct dma_async_tx_descriptor *desc;

	desc = prtd->dma_chan->device->device_prep_dma_cyclic(
		prtd->dma_chan, (unsigned long)(void *)virt_to_phys(dma_buf),
		size, size, DMA_MEM_TO_DEV, DMA_CTRL_ACK);
	if (!desc) {
		printk(KERN_ERR "AIC: Failed to prepare dma desc\n");
		return -1;
	}

	desc->callback = NULL;
	desc->callback_param = NULL;

	dmaengine_submit(desc);
	dma_async_issue_pending(prtd->dma_chan);

	return 0;
}

static void ingenic_pcm_adapt_sequence(struct snd_soc_component *component,
				       struct snd_pcm_substream *substream,
				       struct snd_pcm_hw_params *params)
{
	void *dma_buf;
	dma_addr_t dma_handle;
	struct device *aic = component->dev;
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	int period_size = params_period_size(params);

	if (!aic_if_send_invalid_data)
		return;

	aic_clk_ctrl(aic, STREAM_PLAY, true);
	dma_buf = pcm_alloc_coherent(aic, period_size);
	memset(dma_buf, 0, period_size);
	/*
	 * Written through the cached alias: out to memory before the DMA reads
	 * it, and no dirty line left to land on the memory once it is freed.
	 */
	dma_cache_wback_inv((unsigned long)dma_buf, period_size);

	pcm_start_playback(substream, aic);
	ingenic_pcm_invalid_data_cyclic(prtd, dma_buf, period_size, params);

	usleep_range(1000 * aic_send_invalid_data_time_ms,
		     1000 * aic_send_invalid_data_time_ms);

	dmaengine_terminate_all(prtd->dma_chan);
	pcm_stop_playback(substream, aic);

	dma_handle = virt_to_phys(dma_buf);
	dma_free_coherent(aic, period_size, (void *)CKSEG1ADDR(dma_buf),
			  dma_handle);
	aic_clk_ctrl(aic, STREAM_PLAY, false);

	if (aic_if_send_invalid_data_everytime == 0)
		aic_if_send_invalid_data = 0;

	__aic_enable(aic);
}

/*
 * The quiet stop: see ingenic_pcm_set_playback_hooks() in asoc-dma.h. What
 * 4.4's soc_aic did (aic_quiet_stop), on the dmaengine ring.
 */
#define QUIET_LEAD_MS	1 /* ahead of the DMA, where the fade starts */
#define QUIET_FADE_MS	4
#define QUIET_ZERO_MS \
	200 /* silence after the fade, until the work zeroes the ring */
#define QUIET_WAIT_MS 30 /* at most, for the DMA to get past the fade */

// 1: each quiet stop is logged (dmesg), in /sys/module/asoc_dma/parameters/
static bool quiet_trace;
module_param(quiet_trace, bool, 0644);

static DEFINE_SPINLOCK(playback_hooks_lock);
static struct ingenic_pcm_playback_hooks playback_hooks;

void ingenic_pcm_set_playback_hooks(
	const struct ingenic_pcm_playback_hooks *hooks)
{
	unsigned long flags;

	spin_lock_irqsave(&playback_hooks_lock, flags);
	if (hooks)
		playback_hooks = *hooks;
	else
		memset(&playback_hooks, 0, sizeof(playback_hooks));
	spin_unlock_irqrestore(&playback_hooks_lock, flags);
}
EXPORT_SYMBOL_GPL(ingenic_pcm_set_playback_hooks);

static struct ingenic_pcm_playback_hooks ingenic_pcm_hooks(void)
{
	struct ingenic_pcm_playback_hooks hooks;
	unsigned long flags;

	spin_lock_irqsave(&playback_hooks_lock, flags);
	hooks = playback_hooks;
	spin_unlock_irqrestore(&playback_hooks_lock, flags);
	return hooks;
}

static void ingenic_pcm_wake(void)
{
	struct ingenic_pcm_playback_hooks hooks = ingenic_pcm_hooks();

	if (hooks.wake)
		hooks.wake(hooks.data);
}

/* Before the ring is used again: a STOP still being carried out is finished. */
static void ingenic_pcm_wait_stopped(struct ingenic_pcm_runtime_data *prtd)
{
	flush_work(&prtd->quiet_work);
	while (atomic_read(&prtd->wait_stopdma))
		msleep(10);
}

/* Out to memory, for a ring reached through a cached address. */
static void ingenic_pcm_ring_sync(void *addr, unsigned int len)
{
	unsigned long a = (unsigned long)addr;

	if (a < CKSEG1 || a >= CKSEG2)
		dma_cache_wback_inv(a, len);
}

/* Zeroes len bytes of the ring from off, across its end. */
static void ingenic_pcm_ring_zero(unsigned char *area, unsigned int size,
				  unsigned int off, unsigned int len)
{
	unsigned int first = min(len, size - off);

	memset(area + off, 0, first);
	if (len > first)
		memset(area, 0, len - first);
}

/* Where the DMA reads, in bytes into the ring; prtd->pos without a residue. */
static unsigned int ingenic_pcm_dma_pos(struct snd_pcm_substream *substream,
					bool no_residue)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	unsigned int size = snd_pcm_lib_buffer_bytes(substream);
	struct dma_tx_state state;
	enum dma_status status;

	if (no_residue)
		return prtd->pos % size;
	status = dmaengine_tx_status(prtd->dma_chan, prtd->cookie, &state);
	if ((status == DMA_IN_PROGRESS || status == DMA_PAUSED) &&
	    state.residue > 0 && state.residue <= size) {
		return size - state.residue;
	}
	return 0;
}

static void ingenic_pcm_fade_frame(unsigned char *p, unsigned int frame,
				   snd_pcm_format_t format, int gain)
{
	unsigned int b;

	for (b = 0; b < frame;) {
		if (format == SNDRV_PCM_FORMAT_S16_LE) {
			s16 *v = (s16 *)(p + b);

			*v = (s16)(((s32)*v * gain) >> 8);
			b += 2;
		} else {
			s32 *v = (s32 *)(p + b);
			s32 x = *v;

			if (format == SNDRV_PCM_FORMAT_S24_LE)
				x = (s32)((u32)x << 8) >> 8;
			*v = (s32)(((s64)x * gain) >> 8);
			b += 4;
		}
	}
}

/*
 * The STOP trigger, with the stream lock held: fades the ring out from just
 * ahead of the DMA, silences what follows, and leaves the DMA running for the
 * work. False when there are no hooks: the STOP is the usual one.
 */
static bool ingenic_pcm_quiet_begin(struct snd_soc_component *component,
				    struct snd_pcm_substream *substream)
{
	struct ingenic_dma_pcm *ingenic_pcm =
		snd_soc_component_get_drvdata(component);
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct ingenic_pcm_playback_hooks hooks = ingenic_pcm_hooks();
	unsigned int size = snd_pcm_lib_buffer_bytes(substream);
	unsigned int period = snd_pcm_lib_period_bytes(substream);
	unsigned int frame = frames_to_bytes(runtime, 1);
	unsigned int per_ms = runtime->rate * frame / 1000;
	unsigned int pos, lead, fade, zero, frames, i;
	bool pcm;

	if (!hooks.quiet || !runtime->dma_area || !frame || !per_ms || !size)
		return false;

	pcm = runtime->format == SNDRV_PCM_FORMAT_S16_LE ||
	      runtime->format == SNDRV_PCM_FORMAT_S24_LE ||
	      runtime->format == SNDRV_PCM_FORMAT_S32_LE;
	prtd->quiet_faded = pcm && (!hooks.fade || hooks.fade(hooks.data));
	prtd->quiet_len = 0;
	prtd->quiet_wait_ms = QUIET_WAIT_MS;
	prtd->quiet_no_residue = ingenic_pcm->no_residue;

	if (prtd->quiet_faded) {
		pos = rounddown(ingenic_pcm_dma_pos(substream,
						    ingenic_pcm->no_residue),
				frame);
		if (ingenic_pcm->no_residue) {
			/* prtd->pos is the period the DMA is in: the fade starts after it */
			lead = period;
			prtd->quiet_wait_ms += period / per_ms;
		} else {
			lead = roundup(QUIET_LEAD_MS * per_ms, frame);
		}
		fade = roundup(QUIET_FADE_MS * per_ms, frame);

		if (lead + fade < size / 2) {
			frames = fade / frame;
			for (i = 0; i < frames; i++) {
				ingenic_pcm_fade_frame(
					runtime->dma_area +
						(pos + lead + i * frame) % size,
					frame, runtime->format,
					(frames - i) * 256 / frames);
			}
			zero = min(QUIET_ZERO_MS * per_ms, size - lead - fade);
			ingenic_pcm_ring_zero(runtime->dma_area, size,
					      (pos + lead + fade) % size, zero);
			prtd->quiet_pos = pos;
			prtd->quiet_len = lead + fade;
		} else {
			/* a ring too short to fade in: all of it silent at once */
			memset(runtime->dma_area, 0, size);
		}
		ingenic_pcm_ring_sync(runtime->dma_area, size);
	}

	if (READ_ONCE(quiet_trace)) {
		pr_info("asoc-dma: quiet stop from %s: hw_ptr %lu appl_ptr %lu (%ld frames queued), DMA at byte %u of %u, %s\n",
			runtime->state == SNDRV_PCM_STATE_DRAINING ?
				"a drain" :
			runtime->state == SNDRV_PCM_STATE_RUNNING ?
				"a drop or an underrun" :
				"another state",
			runtime->status->hw_ptr, runtime->control->appl_ptr,
			(long)(runtime->control->appl_ptr -
			       runtime->status->hw_ptr),
			ingenic_pcm_dma_pos(substream, ingenic_pcm->no_residue),
			size,
			prtd->quiet_faded ?
				(prtd->quiet_len ? "faded" :
						   "silenced at once") :
				"not faded (not PCM or DoP)");
	}
	prtd->quiet_t0 = ktime_get();
	atomic_set(&prtd->quiet, 1);
	schedule_work(&prtd->quiet_work);
	return true;
}

/*
 * Waits for the DMA to get past the fade, silences the whole ring, has the
 * codec mute and power down with the clocks still running, then stops the
 * DMA and the DAI as a STOP would have.
 */
static void ingenic_pcm_quiet_work(struct work_struct *work)
{
	struct ingenic_pcm_runtime_data *prtd =
		container_of(work, struct ingenic_pcm_runtime_data, quiet_work);
	struct snd_pcm_substream *substream = prtd->substream;
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct snd_soc_pcm_runtime *rtd = snd_pcm_substream_chip(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct ingenic_pcm_playback_hooks hooks = ingenic_pcm_hooks();
	unsigned int size = snd_pcm_lib_buffer_bytes(substream);
	unsigned long deadline =
		jiffies + msecs_to_jiffies(prtd->quiet_wait_ms);
	unsigned int done;
	int ret, i;

	if (prtd->quiet_len) {
		for (;;) {
			if (prtd->quiet_no_residue) {
				/* nothing to read the position from: the whole wait */
				msleep(prtd->quiet_wait_ms);
				break;
			}
			done = (ingenic_pcm_dma_pos(substream, false) + size -
				prtd->quiet_pos) %
			       size;
			/* more than half a ring is the DMA still short of quiet_pos */
			if (done >= prtd->quiet_len && done < size / 2)
				break;
			if (time_after(jiffies, deadline))
				break;
			usleep_range(1000, 1100);
		}
	}
	if (READ_ONCE(quiet_trace)) {
		pr_info("asoc-dma: quiet: the DMA %s the fade after %lld us\n",
			prtd->quiet_len ? "got past" : "had no",
			ktime_us_delta(ktime_get(), prtd->quiet_t0));
	}
	if (prtd->quiet_faded) {
		/* past the fade: the rest of the ring silent too, before the DMA wraps */
		memset(runtime->dma_area, 0, size);
		ingenic_pcm_ring_sync(runtime->dma_area, size);
	}

	if (hooks.quiet)
		hooks.quiet(hooks.data);

	/* as the STOP trigger: a PDMA in the middle of a descriptor may say busy */
	ret = dmaengine_terminate_all(prtd->dma_chan);
	for (i = 0; ret == -EBUSY && i < 20; i++) {
		msleep(5);
		ret = dmaengine_terminate_all(prtd->dma_chan);
	}
	if (ret == -EBUSY) {
		atomic_set(&prtd->wait_stopdma, 1);
		atomic_set(&prtd->quiet, 0);
		schedule_delayed_work(&prtd->stopdma_delayed_work,
				      prtd->stopdma_delayed_jiffies);
		return;
	}
	atomic_set(&prtd->quiet, 0);
	if (cpu_dai->driver->ops->trigger) {
		cpu_dai->driver->ops->trigger(substream, SNDRV_PCM_TRIGGER_STOP,
					      cpu_dai);
	}
	if (READ_ONCE(quiet_trace)) {
		pr_info("asoc-dma: quiet: DMA and I2S stopped %lld us after the STOP\n",
			ktime_us_delta(ktime_get(), prtd->quiet_t0));
	}
}

static int ingenic_pcm_hw_params(struct snd_soc_component *component,
				 struct snd_pcm_substream *substream,
				 struct snd_pcm_hw_params *params)
{
	struct snd_pcm_substream *pcm_substream = substream;
	struct snd_soc_pcm_runtime *rtd = snd_pcm_substream_chip(substream);
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_dmaengine_dai_dma_data *dma_data =
		snd_soc_dai_get_dma_data(cpu_dai, substream);
	struct dma_slave_config slave_config;
	int ret;

	DMA_SUBSTREAM_MSG(substream, "%s enter\n", __func__);

	memset(&slave_config, 0, sizeof(slave_config));

	ret = snd_hwparams_to_dma_slave_config(substream, params,
					       &slave_config);
	if (ret)
		return ret;
	snd_dmaengine_pcm_set_config_from_dai_data(substream, dma_data,
						   &slave_config);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		slave_config.dst_maxburst =
			slave_config.dst_maxburst / slave_config.dst_addr_width;
	} else {
		slave_config.src_maxburst =
			slave_config.src_maxburst / slave_config.src_addr_width;
	}

	ret = dmaengine_slave_config(prtd->dma_chan, &slave_config);
	if (ret)
		return ret;

	ingenic_pcm_wait_stopped(prtd);

	prtd->stopdma_delayed_jiffies =
		2 * (params_period_size(params) * HZ / params_rate(params));
	ret = snd_pcm_lib_malloc_pages(substream, params_buffer_bytes(params));
	if (ret < 0)
		return ret;

	if ((substream->stream == SNDRV_PCM_STREAM_PLAYBACK) &&
	    SEND_INVALID_DATA) {
		ingenic_pcm_adapt_sequence(component, pcm_substream, params);
	}
	return 0;
}

static int ingenic_pcm_hw_free(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);

	DMA_SUBSTREAM_MSG(substream, "%s enter\n", __func__);

	ingenic_pcm_wait_stopped(prtd);

	return snd_pcm_lib_free_pages(substream);
}

static int ingenic_pcm_prepare(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);

	DMA_SUBSTREAM_MSG(substream, "%s enter\n", __func__);

	ingenic_pcm_wait_stopped(prtd);

	return 0;
}

static void ingenic_pcm_dma_complete(void *data)
{
	struct snd_pcm_substream *substream = data;
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);

	if (!prtd->act)
		return;
	/* the stream is stopped; the quiet work stops the DMA */
	if (atomic_read(&prtd->quiet))
		return;

	DMA_SUBSTREAM_MSG(substream, "%s enter period interrupt %d\n", __func__,
			  atomic_read(&prtd->wait_stopdma));

	if (!atomic_dec_if_positive(&prtd->wait_stopdma)) {
		struct snd_soc_pcm_runtime *rtd =
			snd_pcm_substream_chip(substream);
		struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

		dmaengine_terminate_all(prtd->dma_chan);
		if (cpu_dai->driver->ops->trigger) {
			cpu_dai->driver->ops->trigger(
				substream, SNDRV_PCM_TRIGGER_STOP, cpu_dai);
		}
		cancel_delayed_work(&prtd->stopdma_delayed_work);
		return;
	}

	if (prtd->file) {
		prtd->copy_start = substream->runtime->dma_area + prtd->pos;
		prtd->copy_length = snd_pcm_lib_period_bytes(substream);
		if (work_pending(&prtd->debug_work)) {
			printk(KERN_WARNING "debug file %s may loss data\n",
			       prtd->file_name);
		}
		schedule_work(&prtd->debug_work);
	}

	prtd->pos += snd_pcm_lib_period_bytes(substream);
	if (prtd->pos >= snd_pcm_lib_buffer_bytes(substream))
		prtd->pos = 0;
	snd_pcm_period_elapsed(substream);
}

static int ingenic_pcm_prepare_and_submit(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_pcm_substream_chip(substream);
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	enum dma_transfer_direction direction;
	struct dma_async_tx_descriptor *desc;
	unsigned long flags = DMA_CTRL_ACK;

	direction = snd_pcm_substream_to_dma_direction(substream);

	if (!substream->runtime->no_period_wakeup)
		flags |= DMA_PREP_INTERRUPT;

	prtd->pos = 0;
	desc = dmaengine_prep_dma_cyclic(prtd->dma_chan,
					 substream->runtime->dma_addr,
					 snd_pcm_lib_buffer_bytes(substream),
					 snd_pcm_lib_period_bytes(substream),
					 direction, flags);
	if (!desc) {
		dev_err(rtd->dev, "cannot prepare slave dma\n");
		return -ENOMEM;
	}

	desc->callback = ingenic_pcm_dma_complete;
	desc->callback_param = substream;
	prtd->cookie = dmaengine_submit(desc);
	return 0;
}

static int ingenic_pcm_trigger(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream, int cmd)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	int ret;

	DMA_SUBSTREAM_MSG(substream, "%s enter cmd %d\n", __func__, cmd);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		if (ingenic_pcm_stopping(prtd))
			return -EPIPE;

		ret = ingenic_pcm_prepare_and_submit(substream);
		if (ret)
			return ret;
		dma_async_issue_pending(prtd->dma_chan);
		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			ingenic_pcm_wake();
		break;
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		dmaengine_resume(prtd->dma_chan);
		break;
	case SNDRV_PCM_TRIGGER_SUSPEND:
		if (runtime->info & SNDRV_PCM_INFO_PAUSE)
			dmaengine_pause(prtd->dma_chan);
		else
			dmaengine_terminate_all(prtd->dma_chan);
		break;
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		dmaengine_pause(prtd->dma_chan);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK &&
		    ingenic_pcm_quiet_begin(component, substream)) {
			break;
		}
		ret = dmaengine_terminate_all(prtd->dma_chan);
		if (ret == -EBUSY) {
			schedule_delayed_work(&prtd->stopdma_delayed_work,
					      prtd->stopdma_delayed_jiffies);
			atomic_set(&prtd->wait_stopdma, 1);
		}
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static snd_pcm_uframes_t
ingenic_pcm_pointer_no_residue(struct snd_pcm_substream *substream)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);

	return bytes_to_frames(substream->runtime, prtd->pos);
}

static snd_pcm_uframes_t
ingenic_pcm_pointer_residue(struct snd_pcm_substream *substream)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	struct dma_tx_state state;
	enum dma_status status;
	size_t buf_size;
	ssize_t pos = 0;

	status = dmaengine_tx_status(prtd->dma_chan, prtd->cookie, &state);

	if (status == DMA_IN_PROGRESS || status == DMA_PAUSED) {
		buf_size = snd_pcm_lib_buffer_bytes(substream);
		if (state.residue > 0 && state.residue <= buf_size)
			pos = buf_size - state.residue;
	}

	DMA_SUBSTREAM_MSG(substream, "prtd->pos %x really pos %x\n", prtd->pos,
			  pos);
	return bytes_to_frames(substream->runtime, pos);
}

static snd_pcm_uframes_t
ingenic_pcm_pointer(struct snd_soc_component *component,
		    struct snd_pcm_substream *substream)
{
	struct ingenic_dma_pcm *ingenic_pcm =
		snd_soc_component_get_drvdata(component);

	if (ingenic_pcm->no_residue)
		return ingenic_pcm_pointer_no_residue(substream);

	return ingenic_pcm_pointer_residue(substream);
}

#if 0
static void debug_work(struct work_struct *debug_work)
{
	struct ingenic_pcm_runtime_data *prtd =
	    container_of(debug_work, struct ingenic_pcm_runtime_data, debug_work);
	if (!IS_ERR_OR_NULL(prtd->file)) {
		kernel_write(prtd->file, prtd->copy_start,
			     prtd->copy_length,
			     &prtd->file_offset);
		prtd->file_offset = prtd->file->f_pos;
	}
}

static void ingenic_pcm_open_debug_file(struct snd_pcm_substream *substream)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
#ifdef CONFIG_ANDROID
	char *file_dir = "/data";
#else
	char *file_dir = "/tmp";
#endif
	prtd->file_name = kzalloc(40 * sizeof(char), GFP_KERNEL);
	if (prtd->file_name) {
		sprintf(prtd->file_name, "%s/%sd%is%i.pcm",
			file_dir,
			substream->stream == SNDRV_PCM_STREAM_PLAYBACK ?
			"replay" : "record",
			substream->pcm->device,
			substream->number);
		pr_info("open debug file %s \n", prtd->file_name);
		prtd->file = filp_open(prtd->file_name,
				       O_RDWR | O_APPEND /*| O_CREAT*/, S_IRUSR | S_IWUSR);
		if (IS_ERR(prtd->file)) {
			kfree(prtd->file_name);
			prtd->file_name = NULL;
			prtd->file = NULL;
			return;
		}
		pr_info("open debug %s success (Poor performance)\n",
			prtd->file_name);
		prtd->file_offset = prtd->file->f_pos;
		INIT_WORK(&prtd->debug_work, debug_work);
	}
}
#endif

static void ingenic_pcm_close_debug_file(struct snd_pcm_substream *substream)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);

	if (!prtd || !prtd->file)
		return;

	flush_work(&prtd->debug_work);
	filp_close(prtd->file, NULL);
	kfree(prtd->file_name);
}

static void stopdma_delayed_work(struct work_struct *work)
{
	struct ingenic_pcm_runtime_data *prtd =
		container_of(work, struct ingenic_pcm_runtime_data,
			     stopdma_delayed_work.work);

	DMA_SUBSTREAM_MSG(prtd->substream, "%s delayed work stop dma %d\n",
			  __func__, atomic_read(&prtd->wait_stopdma));
	if (!atomic_dec_if_positive(&prtd->wait_stopdma)) {
		struct snd_soc_pcm_runtime *rtd =
			snd_pcm_substream_chip(prtd->substream);
		struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

		dmaengine_terminate_all(prtd->dma_chan);
		if (cpu_dai->driver->ops->trigger) {
			cpu_dai->driver->ops->trigger(prtd->substream,
						      SNDRV_PCM_TRIGGER_STOP,
						      cpu_dai);
		}
	}
}

static int ingenic_pcm_open(struct snd_soc_component *component,
			    struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_pcm_substream_chip(substream);
	struct snd_soc_component_driver *dai =
		(struct snd_soc_component_driver *)component->driver;
	struct ingenic_dma_pcm *ingenic_pcm =
		container_of(dai, struct ingenic_dma_pcm, dai);
	struct dma_chan *chan = ingenic_pcm->chan[substream->stream];
	struct dma_slave_caps dma_caps;
	struct snd_pcm_hardware hw;
	struct snd_dmaengine_dai_dma_data *dma_data;
	struct ingenic_pcm_runtime_data *prtd = NULL;
	u32 addr_widths = BIT(DMA_SLAVE_BUSWIDTH_1_BYTE) |
			  BIT(DMA_SLAVE_BUSWIDTH_2_BYTES) |
			  BIT(DMA_SLAVE_BUSWIDTH_4_BYTES);
	int ret;
	int size = 4096;

	DMA_DEBUG_MSG("%s enter\n", __func__);
	if (ingenic_pcm->hardware) {
		ret = snd_soc_set_runtime_hwparams(substream,
						   ingenic_pcm->hardware);
		if (ret)
			return ret;
	} else {
		int i;
		struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

		dma_data = snd_soc_dai_get_dma_data(cpu_dai, substream);
		memset(&hw, 0, sizeof(hw));
		hw.buffer_bytes_max = INGENIC_DMA_BUFFERSIZE_MAX;
		hw.period_bytes_max = INGENIC_DMA_PERIODSIZE_MAX;
		hw.period_bytes_min = 1024;
		hw.periods_max = 64; /*INGENIC PDMA LIMITE*/
		hw.periods_min = 4;
		hw.fifo_size = dma_data->fifo_size;
		hw.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
			  SNDRV_PCM_INFO_INTERLEAVED;
		ret = dma_get_slave_caps(chan, &dma_caps);
		if (ret == 0) {
			if (dma_caps.residue_granularity <=
			    DMA_RESIDUE_GRANULARITY_SEGMENT) {
				hw.info |= SNDRV_PCM_INFO_BATCH;
			}
			if (dma_caps.residue_granularity ==
			    DMA_RESIDUE_GRANULARITY_DESCRIPTOR) {
				ingenic_pcm->no_residue = 1;
			}
			if (dma_caps.cmd_pause) {
				hw.info |= SNDRV_PCM_INFO_PAUSE |
					   SNDRV_PCM_INFO_RESUME;
			}
			if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
				addr_widths = dma_caps.dst_addr_widths;
			else
				addr_widths = dma_caps.src_addr_widths;
		}

		for (i = 0; i <= SNDRV_PCM_FORMAT_LAST; i++) {
			int bits = snd_pcm_format_physical_width(i);

			switch (bits) {
			case 8:
			case 16:
			case 24:
			case 32:
			case 64:
				if (addr_widths & (1 << (bits / 8)))
					hw.formats |= (1LL << i);
				break;
			default:
				/* Unsupported types */
				break;
			}
		}

		ret = snd_soc_set_runtime_hwparams(substream, &hw);
		if (ret)
			return ret;
	}

	ret = snd_pcm_hw_constraint_integer(substream->runtime,
					    SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	size = size >= sizeof(*prtd) ? size : sizeof(*prtd);
	prtd = kzalloc(size, GFP_KERNEL);
	if (!prtd)
		return -ENOMEM;

	prtd->act = 1;
	prtd->dma_chan = chan;
	prtd->substream = substream;
	INIT_DELAYED_WORK(&prtd->stopdma_delayed_work, stopdma_delayed_work);
	prtd->stopdma_delayed_jiffies = 0;
	atomic_set(&prtd->wait_stopdma, 0);
	INIT_WORK(&prtd->quiet_work, ingenic_pcm_quiet_work);
	atomic_set(&prtd->quiet, 0);
	substream->runtime->private_data = prtd;

	//  ingenic_pcm_open_debug_file(substream);
	return 0;
}

static int ingenic_pcm_close(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);

	DMA_DEBUG_MSG("%s enter\n", __func__);

	flush_work(&prtd->quiet_work);
	BUG_ON(atomic_read(&prtd->wait_stopdma));
	flush_delayed_work(&prtd->stopdma_delayed_work);

	ingenic_pcm_close_debug_file(substream);

	prtd->act = 0;
	substream->private_data = NULL;

	kfree(prtd);
	return 0;
}

/* struct snd_pcm_ops ingenic_pcm_ops = { */
/*  .open       = ingenic_pcm_open, */
/*  .close      = ingenic_pcm_close, */
/*  .ioctl      = snd_pcm_lib_ioctl, */
/*  .hw_params  = ingenic_pcm_hw_params, */
/*  .hw_free    = ingenic_pcm_hw_free, */
/*  .prepare    = ingenic_pcm_prepare, */
/*  .trigger    = ingenic_pcm_trigger, */
/*  .pointer    = ingenic_pcm_pointer, */
/* }; */

static void ingenic_pcm_free(struct snd_soc_component *component,
			     struct snd_pcm *pcm)
{
	snd_pcm_lib_preallocate_free_for_all(pcm);
}

static int ingenic_pcm_new(struct snd_soc_component *component,
			   struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_component_driver *dai =
		(struct snd_soc_component_driver *)component->driver;
	struct ingenic_dma_pcm *ingenic_pcm =
		container_of(dai, struct ingenic_dma_pcm, dai);
	struct snd_pcm_substream *substream;
	struct snd_pcm *pcm = rtd->pcm;
	int ret = -EINVAL;
	int i;

	pcm->nonatomic = false;

	DMA_DEBUG_MSG("%s enter\n", __func__);
	for (i = SNDRV_PCM_STREAM_PLAYBACK; i <= SNDRV_PCM_STREAM_CAPTURE;
	     i++) {
		substream = rtd->pcm->streams[i].substream;
		if (!substream)
			continue;

		if (!ingenic_pcm->chan[i]) {
			dev_err(component->dev,
				"Missing dma channel for stream: %d\n", i);
			ret = -EINVAL;
			goto err_free;
		}

		snd_pcm_lib_preallocate_pages(
			substream, SNDRV_DMA_TYPE_DEV_IRAM,
			ingenic_pcm->chan[i]->device->dev,
			ingenic_pcm->prealloc_buffersize,
			ingenic_pcm->hardware ?
				ingenic_pcm->hardware->buffer_bytes_max :
				INGENIC_DMA_BUFFERSIZE_MAX);
	}
	return 0;

err_free:
	dev_err(rtd->dev, "Failed to alloc dma buffer %d\n", ret);
	ingenic_pcm_free(component, rtd->pcm);
	return ret;
}

static struct snd_soc_component_driver ingenic_pcm_platform_component = {
	.open = ingenic_pcm_open,
	.close = ingenic_pcm_close,
	.hw_params = ingenic_pcm_hw_params,
	.hw_free = ingenic_pcm_hw_free,
	.prepare = ingenic_pcm_prepare,
	.trigger = ingenic_pcm_trigger,
	.pointer = ingenic_pcm_pointer,
	.pcm_new = ingenic_pcm_new,
	.pcm_free = ingenic_pcm_free,
};

static void ingenic_pcm_release_dma_channel(struct ingenic_dma_pcm *ingenic_pcm)
{
	int i;

	for (i = SNDRV_PCM_STREAM_PLAYBACK; i <= SNDRV_PCM_STREAM_CAPTURE;
	     i++) {
		if (!ingenic_pcm->chan[i])
			continue;
		dma_release_channel(ingenic_pcm->chan[i]);
	}
}

int ingenic_dma_pcm_register(struct device *dev,
			     const struct snd_dmaengine_pcm_config *config,
			     struct ingenic_dma_pcm *ingenic_pcm)
{
	struct dma_chan *chan;
	const char *name;
	int ret, i;
	const char *const ingenic_pcm_dma_channel_names[] = {
		[SNDRV_PCM_STREAM_PLAYBACK] = "tx",
		[SNDRV_PCM_STREAM_CAPTURE] = "rx",
	};

	ingenic_pcm =
		devm_kzalloc(dev, sizeof(struct ingenic_dma_pcm), GFP_KERNEL);
	if (!ingenic_pcm)
		return -ENOMEM;

	if (config && config->pcm_hardware)
		ingenic_pcm->hardware = config->pcm_hardware;

	if (config && config->prealloc_buffer_size) {
		ingenic_pcm->prealloc_buffersize = config->prealloc_buffer_size;
	} else {
		ingenic_pcm->prealloc_buffersize =
			INGENIC_DMA_BUFFERSIZE_PREALLOC;
	}

	for (i = SNDRV_PCM_STREAM_PLAYBACK; i <= SNDRV_PCM_STREAM_CAPTURE;
	     i++) {
		if (config && config->chan_names[i])
			name = config->chan_names[i];
		else
			name = ingenic_pcm_dma_channel_names[i];
		chan = dma_request_slave_channel(dev, name);
		if (IS_ERR(chan)) {
			if (PTR_ERR(chan) == -EPROBE_DEFER)
				return -EPROBE_DEFER;
			ingenic_pcm->chan[i] = NULL;
			dev_info(dev, "%s channel request failed\n", name);
		} else {
			ingenic_pcm->chan[i] = chan;
		}
	}

	memcpy(&ingenic_pcm->dai, &ingenic_pcm_platform_component,
	       sizeof(struct snd_soc_component_driver));

	ret = devm_snd_soc_register_component(dev, &ingenic_pcm->dai, NULL, 0);
	if (ret) {
		ingenic_pcm_release_dma_channel(ingenic_pcm);
		dev_err(dev, "Failed to register platfrom\n");
		return ret;
	}
	dev_info(dev, "Audio dma platfrom probe success\n");
	return 0;
}
EXPORT_SYMBOL_GPL(ingenic_dma_pcm_register);

void ingenic_dma_pcm_unregister(struct ingenic_dma_pcm *ingenic_pcm)
{
	ingenic_pcm_release_dma_channel(ingenic_pcm);
	kfree(ingenic_pcm);
}
EXPORT_SYMBOL_GPL(ingenic_dma_pcm_unregister);

MODULE_DESCRIPTION("INGENIC ASOC Platform driver");
MODULE_AUTHOR("cli<chen.li@ingenic.com>");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:ingenic-asoc-dma");
