#ifndef __ASOC_DMA_H__
#define __ASOC_DMA_H__

struct ingenic_pcm_runtime_data {
	struct snd_pcm_substream *substream;
	struct dma_chan *dma_chan;
	dma_cookie_t cookie;
	unsigned int pos;
	unsigned int act;

	/* some pdma can not be force stop, when a descriptor is transfering */
	struct delayed_work stopdma_delayed_work;
	unsigned long stopdma_delayed_jiffies;
	atomic_t wait_stopdma;

	/*
	 * The quiet stop (ingenic_pcm_set_playback_hooks): set from the STOP
	 * trigger until the work has muted the output and stopped the DMA and
	 * the DAI. quiet_pos is where the fade starts in the ring, quiet_len
	 * how far past it the DMA has to get (0: no fade, nothing to wait for).
	 */
	struct work_struct quiet_work;
	atomic_t quiet;
	unsigned int quiet_pos;
	unsigned int quiet_len;
	unsigned int quiet_wait_ms;
	bool quiet_faded;
	bool quiet_no_residue;
	ktime_t quiet_t0;

	/* debug interface just use in debug*/
	void *copy_start;
	unsigned int copy_length;
	struct file *file;
	loff_t file_offset;
	char *file_name;
	struct work_struct debug_work;
};

static inline struct ingenic_pcm_runtime_data *substream_to_prtd(
    const struct snd_pcm_substream *substream)
{
	return substream->runtime->private_data;
}

/*
 * The codec's side of a quiet stop and start, as soc_aic's quiet and wake
 * callbacks were on 4.4: a codec whose output is live when the I2S clocks
 * stop or start pops in the headphones.
 *
 * At a playback STOP the music still in the ring fades out over a few
 * milliseconds and silence follows, the DMA and the clocks still running;
 * then quiet() is called from a work (it may sleep) to mute the output and
 * power it down, and only then do the DMA and the DAI stop. fade() is asked
 * at the STOP (atomic): false leaves the ring as it is, for a stream whose
 * samples are not PCM (DoP), and the output is muted over the music.
 *
 * wake() is called from the START trigger (atomic), once the DMA runs.
 *
 * One set, for the one AIC; NULL clears it. Without it a STOP stops at once.
 */
struct ingenic_pcm_playback_hooks {
	void (*quiet)(void *data);
	void (*wake)(void *data);
	bool (*fade)(void *data);
	void *data;
};

void ingenic_pcm_set_playback_hooks(const struct ingenic_pcm_playback_hooks *hooks);

struct device;
struct snd_dmaengine_pcm_config;
struct ingenic_dma_pcm;

int ingenic_dma_pcm_register(struct device *dev, const struct snd_dmaengine_pcm_config *config,
			     struct ingenic_dma_pcm *ingenic_pcm);
void ingenic_dma_pcm_unregister(struct ingenic_dma_pcm *ingenic_pcm);

static inline bool ingenic_pcm_stopping(struct ingenic_pcm_runtime_data *prtd)
{
	return atomic_read(&prtd->wait_stopdma) || atomic_read(&prtd->quiet);
}

#endif
