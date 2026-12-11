// SPDX-License-Identifier: GPL-2.0
//
// hiby_r1 -- the sound card of the HiBy R1: the X1600 I2S controller as clock
// and frame master, driving MCLK, and a CS43131 DAC (the upstream cs43130
// codec driver) as slave.
//
//   compatible = "hiby,r1-sound";
//   hiby,cpu-dai = <&i2s>;
//   hiby,platform = <&aic>;
//   hiby,codec = <&dac>;
//
// As on the 4.4 kernel's x1600_hiby_r1_sound_card, the card is
// "hiby-sound-card", its link "x1600-i2s", and it has the control "Output
// Port Switch" (0..5) the HiBy player sets. Here it is only kept: the codec
// powers itself up and down with the streams.
//
// The card also has the controls of the 4.4 codec_cs43131 that the player
// sets, which the upstream codec driver does not have (or has under other
// names and ranges). They write the codec's registers through its regmap:
//
//   Left Playback Volume,   0..255, the raw attenuation in 0.5 dB steps (0 is
//   Right Playback Volume   0 dB), into the PCM and the DSD volume of channel
//                           A (left) or B (right), as on 4.4
//   Digital Filter          0..3, the PCM filter: bit 7 slow roll-off, bit 6
//                           phase compensated; 4 means 0, as on 4.4
//   NOS_EN                  1: non-oversampling emulation, over the filter
//   DOP_EN                  1: the next stream is DoP. At its prepare the DSD
//                           path is switched on, fed from the serial port, at
//                           the DSD speed of the DoP rate (176.4 kHz DSD64,
//                           352.8 kHz DSD128), and the port reads 24 bits;
//                           what upstream's ASP DoP DAI does, on the PCM DAI
//                           the link uses. A PCM stream's prepare turns it
//                           off again. The player sets it before opening
//                           the stream.
//
//   Mute Output, Soft Mute  accepted and kept, no effect, as on 4.4
//
// The 4.4 R1 driver set DSD128 for a 176.4 kHz DoP stream; DSD64 is what the
// DoP standard, the upstream driver and HiBy's own R3 Pro II driver (the same
// codec family) set for it, and what is kept here.
//
// The 4.4 driver's register table also set the PCM path's ramp (zero-cross,
// not soft ramp), the class H mode, the headphone output bit 0 and two
// undocumented PCM registers. Those are left at the codec's reset values
// here: with them the R1 clicked at every track change. The DSD path is
// muted whenever it does not play DoP.
//
// "Output Port Switch" only keeps its value: the codec powers itself down
// 6 s after the last stream closes (runtime PM), which covers what 4.4
// did on ports other than 2 and 3. The DAPM power-down at close keeps ASoC's
// 5 s delay: the player closes and reopens the PCM on some track changes,
// and powering the output down and up for each of those was audible.
//
// Every stop and start of a stream is quiet, as the 4.4 driver made it with
// soc_aic's quiet and wake callbacks (ingenic_pcm_set_playback_hooks()). The
// I2S clocks stop at every track change, seek, pause and stop, and a DAC
// whose output is live when they stop or start pops in the headphones. At a
// STOP the DMA fades the music out and plays silence, the clocks running;
// hiby_r1_quiet() mutes both paths and powers the headphone amplifier down
// under them, and only then do the DMA and the I2S stop. Once the next
// stream runs, hiby_r1_wake_fn() brings the amplifier up with the pop-free
// setting held around it and lets the paths go. Nothing of that goes
// through DAPM, which still powers the output down pmdown_time after the
// last stream (and finds it so already).
//
// MCLK is 22.5792 MHz for the 44.1 kHz rates and 24.576 MHz for the others,
// the two the CS43131 takes without its PLL (which needs its interrupt, not
// wired here). The bit clock is 64 fs.

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "../as-v1/asoc-aic.h"
#include "../as-v1/asoc-dma.h"

#define MCLK_44K1		22579200
#define MCLK_48K		24576000
#define BCLK_FS			64

// CS43130_MCLK_SRC_EXT of the cs43130 driver.
#define CS43130_MCLK_SRC_EXT	0

// Registers and fields of the CS43131 (as in the cs43130 driver's cs43130.h).
#define CS43131_SP_BITSIZE	0x01000c
#define CS43131_ASP_BITSIZE	0x03	// bits 1:0; 1 = 24 bits
#define CS43131_ASP_CH_1_SZ_EN	0x05000a
#define CS43131_ASP_CH_2_SZ_EN	0x05000b
#define CS43131_CH_BITSIZE	0x03	// bits 1:0; 2 = 24 bits
#define CS43131_DSD_VOL_B	0x070000
#define CS43131_DSD_VOL_A	0x070001
#define CS43131_DSD_PATH_CTL_1	0x070002
#define CS43131_DSD_MUTE	0x03
#define CS43131_DSD_PATH_CTL_2	0x070004
#define CS43131_DSD_SRC		0x60	// bits 6:5; 2 = the ASP
#define CS43131_DSD_SRC_ASP	0x40
#define CS43131_DSD_EN		0x10
#define CS43131_DSD_SPEED	0x04	// 0 DSD64, 1 DSD128
#define CS43131_PCM_FILT_OPT	0x090000
#define CS43131_PCM_VOL_B	0x090001
#define CS43131_PCM_VOL_A	0x090002
#define CS43131_FILTER_HPF	0x02
#define CS43131_FILTER_NOS	0x20
#define CS43131_PWDN_CTL	0x020000
#define CS43131_PDN_HP		0x10	// the headphone amplifier
#define CS43131_PCM_PATH_CTL_1	0x090003
#define CS43131_PCM_MUTE	0x03
#define CS43131_PCM_RAMP	0xfc	// all but the two mute bits
#define CS43131_HP_OUT_CTL_1	0x080000
#define CS43131_PCM_UNDOC_A	0x09000a
#define CS43131_PCM_UNDOC_B	0x09000b
#define CS43131_CLASS_H_CTL	0x0b0000

// /sys/module/snd_hiby_r1/parameters/trace, 1: the quiet stops and wakes and
// the prepares are logged (dmesg)
static bool trace;
module_param(trace, bool, 0644);
#define CS43131_DXD1		0x010010	// 0x99 opens the DXD registers
#define CS43131_DXD13		0x080032	// 0x20: the pop-free setting

struct hiby_r1 {
	struct snd_soc_card card;
	struct snd_soc_component *codec;	// from late_probe on
	struct mutex lock;
	int output_port;
	int volume[2];		// left, right; -1 until the player sets them
	unsigned int filter;	// 0..3
	bool nos;
	bool dop;
	bool dop_running;	// the current stream is DoP
	bool mute, soft_mute;	// kept only
	bool quieted;		// muted and the amplifier off by hiby_r1_quiet()
	struct work_struct wake_work;
	struct ingenic_pcm_playback_hooks hooks;
};

enum {
	HIBY_R1_LEFT, HIBY_R1_RIGHT, HIBY_R1_FILTER, HIBY_R1_NOS, HIBY_R1_DOP, HIBY_R1_PORT,
	HIBY_R1_MUTE, HIBY_R1_SOFT_MUTE,
};

static struct hiby_r1 *hiby_r1_from_kcontrol(struct snd_kcontrol *kcontrol)
{
	return snd_soc_card_get_drvdata(snd_kcontrol_chip(kcontrol));
}

// Which control: its "shift" (HIBY_R1_CTL below).
static int hiby_r1_ctl_id(struct snd_kcontrol *kcontrol)
{
	return ((struct soc_mixer_control *)kcontrol->private_value)->shift;
}

// With the lock held, and only once the codec is there.
static void hiby_r1_write_volume(struct hiby_r1 *r1, int ch)
{
	if (!r1->codec || r1->volume[ch] < 0)
		return;
	snd_soc_component_write(r1->codec, ch == HIBY_R1_LEFT ? CS43131_PCM_VOL_A : CS43131_PCM_VOL_B,
				r1->volume[ch]);
	snd_soc_component_write(r1->codec, ch == HIBY_R1_LEFT ? CS43131_DSD_VOL_A : CS43131_DSD_VOL_B,
				r1->volume[ch]);
}

static void hiby_r1_write_filter(struct hiby_r1 *r1)
{
	if (!r1->codec)
		return;
	snd_soc_component_write(r1->codec, CS43131_PCM_FILT_OPT,
				r1->nos ? CS43131_FILTER_NOS | CS43131_FILTER_HPF :
					  r1->filter << 6 | CS43131_FILTER_HPF);
}

static int hiby_r1_ctl_get(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct hiby_r1 *r1 = hiby_r1_from_kcontrol(kcontrol);
	long *v = &ucontrol->value.integer.value[0];

	int id = hiby_r1_ctl_id(kcontrol);

	mutex_lock(&r1->lock);
	switch (id) {
	case HIBY_R1_LEFT:
	case HIBY_R1_RIGHT:
		*v = max(r1->volume[id], 0);
		break;
	case HIBY_R1_FILTER:
		*v = r1->filter;
		break;
	case HIBY_R1_NOS:
		*v = r1->nos;
		break;
	case HIBY_R1_DOP:
		*v = r1->dop;
		break;
	case HIBY_R1_PORT:
		*v = r1->output_port;
		break;
	case HIBY_R1_MUTE:
		*v = r1->mute;
		break;
	case HIBY_R1_SOFT_MUTE:
		*v = r1->soft_mute;
		break;
	}
	mutex_unlock(&r1->lock);
	return 0;
}

static int hiby_r1_ctl_put(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct hiby_r1 *r1 = hiby_r1_from_kcontrol(kcontrol);
	long v = ucontrol->value.integer.value[0];
	int ch, changed = 0, id = hiby_r1_ctl_id(kcontrol);

	mutex_lock(&r1->lock);
	switch (id) {
	case HIBY_R1_LEFT:
	case HIBY_R1_RIGHT:
		ch = id;
		v = clamp(v, 0L, 255L);
		if (v != r1->volume[ch]) {
			r1->volume[ch] = v;
			hiby_r1_write_volume(r1, ch);
			changed = 1;
		}
		break;
	case HIBY_R1_FILTER:
		if (v < 0 || v > 3)	// 4 is 0, as on 4.4
			v = 0;
		if (v != r1->filter) {
			r1->filter = v;
			hiby_r1_write_filter(r1);
			changed = 1;
		}
		break;
	case HIBY_R1_NOS:
		if (!!v != r1->nos) {
			r1->nos = !!v;
			hiby_r1_write_filter(r1);
			changed = 1;
		}
		break;
	case HIBY_R1_DOP:
		// applied at the next prepare
		changed = !!v != r1->dop;
		r1->dop = !!v;
		break;
	case HIBY_R1_PORT:
		if (v < 0 || v > 5) {
			mutex_unlock(&r1->lock);
			return -EINVAL;
		}
		changed = v != r1->output_port;
		r1->output_port = v;
		break;
	case HIBY_R1_MUTE:
		changed = !!v != r1->mute;
		r1->mute = !!v;
		break;
	case HIBY_R1_SOFT_MUTE:
		changed = !!v != r1->soft_mute;
		r1->soft_mute = !!v;
		break;
	}
	mutex_unlock(&r1->lock);
	return changed;
}

// The id goes in as the shift: the control has no register of its own.
#define HIBY_R1_CTL(xname, id, max) \
	SOC_SINGLE_EXT(xname, SND_SOC_NOPM, id, max, 0, hiby_r1_ctl_get, hiby_r1_ctl_put)

static const struct snd_kcontrol_new hiby_r1_controls[] = {
	HIBY_R1_CTL("Output Port Switch", HIBY_R1_PORT, 5),
	HIBY_R1_CTL("Left Playback Volume", HIBY_R1_LEFT, 255),
	HIBY_R1_CTL("Right Playback Volume", HIBY_R1_RIGHT, 255),
	HIBY_R1_CTL("Digital Filter", HIBY_R1_FILTER, 4),
	HIBY_R1_CTL("NOS_EN", HIBY_R1_NOS, 1),
	HIBY_R1_CTL("DOP_EN", HIBY_R1_DOP, 1),
	HIBY_R1_CTL("Mute Output", HIBY_R1_MUTE, 1),
	HIBY_R1_CTL("Soft Mute", HIBY_R1_SOFT_MUTE, 1),
};


// After the codec's hw_params, which set the port up for PCM: for DoP the
// DSD path takes the port's data instead, as upstream's DoP DAI sets it.
static int hiby_r1_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct hiby_r1 *r1 = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_component *codec = snd_soc_rtd_to_codec(rtd, 0)->component;
	unsigned int rate = substream->runtime->rate;
	unsigned int speed;
	bool dop;

	mutex_lock(&r1->lock);
	dop = r1->dop;
	r1->dop_running = false;
	mutex_unlock(&r1->lock);

	// What the 4.4 driver's register table set and upstream leaves at
	// reset: the PCM ramp, class H, headphone output bit 0 and two
	// undocumented PCM registers. Without them the output clicks between
	// tracks, even with the quiet stop and the pop-free amp-up (which 4.4
	// only ever ran with these set). The regmap is cached, so after the
	// first prepare these write nothing.
	snd_soc_component_update_bits(codec, CS43131_PCM_PATH_CTL_1, CS43131_PCM_RAMP, 0x90);
	snd_soc_component_write(codec, CS43131_CLASS_H_CTL, 0x06);
	snd_soc_component_update_bits(codec, CS43131_HP_OUT_CTL_1, 0x01, 0x01);
	snd_soc_component_write(codec, CS43131_PCM_UNDOC_A, 0xf0);
	snd_soc_component_write(codec, CS43131_PCM_UNDOC_B, 0x0c);
	if (READ_ONCE(trace))
		dev_info(rtd->dev, "trace: prepare %u Hz%s, PCM path 0x%02x, power 0x%02x\n", rate,
			 dop ? " DoP" : "",
			 snd_soc_component_read(codec, CS43131_PCM_PATH_CTL_1),
			 snd_soc_component_read(codec, CS43131_PWDN_CTL));

	if (!dop) {
		snd_soc_component_update_bits(codec, CS43131_DSD_PATH_CTL_1, CS43131_DSD_MUTE,
					      CS43131_DSD_MUTE);
		snd_soc_component_update_bits(codec, CS43131_DSD_PATH_CTL_2,
					      CS43131_DSD_SRC | CS43131_DSD_EN | CS43131_DSD_SPEED, 0);
		return 0;
	}

	switch (rate) {
	case 176400:
		speed = 0;
		break;
	case 352800:
		speed = CS43131_DSD_SPEED;
		break;
	default:
		dev_err(rtd->dev, "DoP at %u Hz: only 176.4 and 352.8 kHz\n", rate);
		return -EINVAL;
	}
	// 24 bits of each 32-bit slot: the marker byte and the DSD payload
	snd_soc_component_update_bits(codec, CS43131_ASP_CH_1_SZ_EN, CS43131_CH_BITSIZE, 2);
	snd_soc_component_update_bits(codec, CS43131_ASP_CH_2_SZ_EN, CS43131_CH_BITSIZE, 2);
	snd_soc_component_update_bits(codec, CS43131_SP_BITSIZE, CS43131_ASP_BITSIZE, 1);
	snd_soc_component_update_bits(codec, CS43131_DSD_PATH_CTL_1, CS43131_DSD_MUTE, 0);
	snd_soc_component_update_bits(codec, CS43131_DSD_PATH_CTL_2,
				      CS43131_DSD_SRC | CS43131_DSD_EN | CS43131_DSD_SPEED,
				      CS43131_DSD_SRC_ASP | CS43131_DSD_EN | speed);
	mutex_lock(&r1->lock);
	r1->dop_running = true;
	mutex_unlock(&r1->lock);
	return 0;
}

// Before the codec's hw_free and the clocks stopping: the DSD path has no
// DAPM mute of its own, so a DoP stream is muted here.
static int hiby_r1_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct hiby_r1 *r1 = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_component *codec = snd_soc_rtd_to_codec(rtd, 0)->component;
	bool dop;

	mutex_lock(&r1->lock);
	dop = r1->dop_running;
	r1->dop_running = false;
	mutex_unlock(&r1->lock);
	if (dop)
		snd_soc_component_update_bits(codec, CS43131_DSD_PATH_CTL_1, CS43131_DSD_MUTE,
					      CS43131_DSD_MUTE);
	return 0;
}

// The X1600 I2S lists rates up to 192 kHz; the CS43131 takes 352.8 and
// 384 kHz too (64 fs from the two MCLKs, divider 1), as on 4.4. The codec's
// own constraint keeps the list.
static int hiby_r1_link_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai_driver *drv = snd_soc_rtd_to_cpu(rtd, 0)->driver;

	drv->playback.rates = SNDRV_PCM_RATE_CONTINUOUS;
	drv->playback.rate_min = 8000;
	drv->playback.rate_max = 384000;
	return 0;
}

// The quiet hook, from the DMA's work: playback is stopping, silence (or,
// for DoP, the music) is going out and the clocks still run. What the 4.4
// driver's cs43131_quiet() did: both paths muted, then the amplifier powered
// down while the DAC is still clocked.
static void hiby_r1_quiet(void *data)
{
	struct hiby_r1 *r1 = data;
	struct snd_soc_component *codec = r1->codec;
	unsigned int pwdn;

	if (!codec)
		return;
	cancel_work_sync(&r1->wake_work);
	mutex_lock(&r1->lock);
	snd_soc_component_update_bits(codec, CS43131_PCM_PATH_CTL_1, CS43131_PCM_MUTE,
				      CS43131_PCM_MUTE);
	snd_soc_component_update_bits(codec, CS43131_DSD_PATH_CTL_1, CS43131_DSD_MUTE,
				      CS43131_DSD_MUTE);
	r1->quieted = true;
	mutex_unlock(&r1->lock);
	msleep(10);

	mutex_lock(&r1->lock);
	pwdn = snd_soc_component_read(codec, CS43131_PWDN_CTL);
	if (!(pwdn & CS43131_PDN_HP))
		snd_soc_component_update_bits(codec, CS43131_PWDN_CTL, CS43131_PDN_HP,
					      CS43131_PDN_HP);
	mutex_unlock(&r1->lock);
	if (!(pwdn & CS43131_PDN_HP))
		msleep(50);
	if (READ_ONCE(trace))
		dev_info(codec->dev, "trace: quiet, amplifier %s\n",
			 pwdn & CS43131_PDN_HP ? "already off" : "off");
}

// The next stream runs. The amplifier comes up as the cs43130 driver's DAPM
// brings up the CS43131's (and as 4.4's cs43131_wake_fn() did), if it is
// still down: a DAPM power-down and up since the quiet has done it already.
// Then the paths are let go: PCM always, DSD for DoP.
static void hiby_r1_wake_fn(struct work_struct *work)
{
	struct hiby_r1 *r1 = container_of(work, struct hiby_r1, wake_work);
	struct snd_soc_component *codec = r1->codec;
	ktime_t t0 = ktime_get();
	bool amp;

	if (!codec)
		return;

	mutex_lock(&r1->lock);
	if (!r1->quieted) {
		if (READ_ONCE(trace))
			dev_info(codec->dev, "trace: wake, nothing to do\n");
		goto out;
	}
	amp = snd_soc_component_read(codec, CS43131_PWDN_CTL) & CS43131_PDN_HP;
	if (amp) {
		snd_soc_component_write(codec, CS43131_DXD1, 0x99);
		snd_soc_component_write(codec, CS43131_DXD13, 0x20);
		snd_soc_component_write(codec, CS43131_DXD1, 0);
		snd_soc_component_update_bits(codec, CS43131_PWDN_CTL, CS43131_PDN_HP, 0);
		usleep_range(10000, 10050);
		snd_soc_component_write(codec, CS43131_DXD1, 0x99);
		usleep_range(12000, 12010);
		snd_soc_component_write(codec, CS43131_DXD13, 0);
		snd_soc_component_write(codec, CS43131_DXD1, 0);
	}
	snd_soc_component_update_bits(codec, CS43131_PCM_PATH_CTL_1, CS43131_PCM_MUTE, 0);
	if (r1->dop_running)
		snd_soc_component_update_bits(codec, CS43131_DSD_PATH_CTL_1, CS43131_DSD_MUTE, 0);
	r1->quieted = false;
	if (READ_ONCE(trace))
		dev_info(codec->dev, "trace: wake, %s, unmuted after %lld us\n",
			 amp ? "amplifier up" : "amplifier was on", ktime_us_delta(ktime_get(), t0));
out:
	mutex_unlock(&r1->lock);
}

// The wake hook, from the START trigger: may not sleep.
static void hiby_r1_wake(void *data)
{
	struct hiby_r1 *r1 = data;

	schedule_work(&r1->wake_work);
}

// Asked at the STOP: a DoP stream is not faded into zeros, which on the DSD
// path are not silence; it is muted over the music instead. Atomic: read
// without the lock.
static bool hiby_r1_fade(void *data)
{
	struct hiby_r1 *r1 = data;

	return !READ_ONCE(r1->dop_running);
}

static int hiby_r1_card_remove(struct snd_soc_card *card)
{
	struct hiby_r1 *r1 = snd_soc_card_get_drvdata(card);

	ingenic_pcm_set_playback_hooks(NULL);
	cancel_work_sync(&r1->wake_work);
	return 0;
}

// The codec is known once the card is up: what the player set before that
// is written now.
//
// ASoC drops the codec's runtime PM reference as soon as a stream closes, and
// the cs43130 driver powers the chip off (reset low, supplies off) 100 ms
// later. The DAPM power-down that mutes the output waits pmdown_time (5 s),
// so the output was cut while still live: a click at every track change
// where the player closes and reopens the PCM. The autosuspend delay is set
// past pmdown_time, so the codec stays on across a track change and goes off
// only after DAPM has muted and powered the output down.
static int hiby_r1_late_probe(struct snd_soc_card *card)
{
	struct hiby_r1 *r1 = snd_soc_card_get_drvdata(card);
	struct snd_soc_pcm_runtime *rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[0]);

	if (!rtd)
		return -EINVAL;
	mutex_lock(&r1->lock);
	r1->codec = snd_soc_rtd_to_codec(rtd, 0)->component;
	pm_runtime_set_autosuspend_delay(r1->codec->dev, rtd->pmdown_time + 1000);
	hiby_r1_write_volume(r1, HIBY_R1_LEFT);
	hiby_r1_write_volume(r1, HIBY_R1_RIGHT);
	hiby_r1_write_filter(r1);
	mutex_unlock(&r1->lock);

	r1->hooks.quiet = hiby_r1_quiet;
	r1->hooks.wake = hiby_r1_wake;
	r1->hooks.fade = hiby_r1_fade;
	r1->hooks.data = r1;
	ingenic_pcm_set_playback_hooks(&r1->hooks);
	return 0;
}

static int hiby_r1_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	unsigned int rate = params_rate(params);
	unsigned int mclk = MCLK_44K1 % rate ? MCLK_48K : MCLK_44K1;
	unsigned int div;
	int ret;

	if (mclk % (rate * BCLK_FS))
		return -EINVAL;

	// The X1600's I2S: master (its driver takes CBS_CFM for that).
	ret = snd_soc_dai_set_fmt(cpu_dai, SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				  SND_SOC_DAIFMT_CBC_CFP);
	if (ret)
		return ret;
	ret = snd_soc_dai_set_sysclk(cpu_dai, INGENIC_I2S_PLAYBACK, mclk, SND_SOC_CLOCK_OUT);
	if (ret)
		return ret;
	// As the 4.4 AIC driver: MCLK / 64 fs, rounded down to even, so that
	// 352.8 and 384 kHz (a ratio of 1) write 0.
	div = mclk / rate / BCLK_FS;
	if (div & 1)
		div--;
	ret = snd_soc_dai_set_clkdiv(cpu_dai, INGENIC_I2S_PLAYBACK, div);
	if (ret)
		return ret;

	// The CS43131: slave, MCLK straight in, the bit clock it is given.
	ret = snd_soc_component_set_sysclk(codec_dai->component, 0, CS43130_MCLK_SRC_EXT, mclk,
					   SND_SOC_CLOCK_IN);
	if (ret)
		return ret;
	ret = snd_soc_dai_set_sysclk(codec_dai, 0, rate * BCLK_FS, SND_SOC_CLOCK_IN);
	if (ret)
		return ret;
	return snd_soc_dai_set_fmt(codec_dai, SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				   SND_SOC_DAIFMT_CBC_CFC);
}

static const struct snd_soc_ops hiby_r1_ops = {
	.hw_params = hiby_r1_hw_params,
	.prepare = hiby_r1_prepare,
	.hw_free = hiby_r1_hw_free,
};

static int hiby_r1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct snd_soc_dai_link_component *comps;
	struct snd_soc_dai_link *link;
	struct snd_soc_card *card;
	struct hiby_r1 *r1;
	int ret;

	r1 = devm_kzalloc(dev, sizeof(*r1), GFP_KERNEL);
	link = devm_kzalloc(dev, sizeof(*link), GFP_KERNEL);
	comps = devm_kcalloc(dev, 3, sizeof(*comps), GFP_KERNEL);
	if (!r1 || !link || !comps)
		return -ENOMEM;
	mutex_init(&r1->lock);
	INIT_WORK(&r1->wake_work, hiby_r1_wake_fn);
	r1->volume[HIBY_R1_LEFT] = -1;
	r1->volume[HIBY_R1_RIGHT] = -1;
	card = &r1->card;

	link->cpus = &comps[0];
	link->num_cpus = 1;
	link->codecs = &comps[1];
	link->num_codecs = 1;
	link->platforms = &comps[2];
	link->num_platforms = 1;

	link->cpus->of_node = of_parse_phandle(np, "hiby,cpu-dai", 0);
	link->platforms->of_node = of_parse_phandle(np, "hiby,platform", 0);
	link->codecs->of_node = of_parse_phandle(np, "hiby,codec", 0);
	if (!link->cpus->of_node || !link->platforms->of_node || !link->codecs->of_node) {
		ret = dev_err_probe(dev, -EINVAL, "hiby,cpu-dai, platform or codec missing\n");
		goto put;
	}
	link->codecs->dai_name = "cs43130-asp-pcm";
	link->name = "x1600-i2s";
	link->stream_name = "x1600-i2s-pcm";
	link->playback_only = 1;
	link->ops = &hiby_r1_ops;
	link->init = hiby_r1_link_init;
	// At a STOP the DMA first (its quiet stop keeps the I2S running), then
	// the I2S, which then leaves the stopping to the DMA's work.
	link->trigger_stop = SND_SOC_TRIGGER_ORDER_LDC;

	card->dev = dev;
	card->owner = THIS_MODULE;
	card->name = "hiby-sound-card";
	card->dai_link = link;
	card->num_links = 1;
	card->controls = hiby_r1_controls;
	card->num_controls = ARRAY_SIZE(hiby_r1_controls);
	card->late_probe = hiby_r1_late_probe;
	card->remove = hiby_r1_card_remove;
	snd_soc_card_set_drvdata(card, r1);

	ret = devm_snd_soc_register_card(dev, card);
	if (ret)
		dev_err_probe(dev, ret, "card not registered\n");
	if (!ret)
		return 0;
put:
	of_node_put(link->cpus->of_node);
	of_node_put(link->platforms->of_node);
	of_node_put(link->codecs->of_node);
	return ret;
}

static const struct of_device_id hiby_r1_of_match[] = {
	{ .compatible = "hiby,r1-sound" },
	{ }
};
MODULE_DEVICE_TABLE(of, hiby_r1_of_match);

static struct platform_driver hiby_r1_driver = {
	.probe = hiby_r1_probe,
	.driver = {
		.name = "hiby-r1-sound",
		.of_match_table = hiby_r1_of_match,
		.pm = &snd_soc_pm_ops,
	},
};
module_platform_driver(hiby_r1_driver);

MODULE_DESCRIPTION("HiBy R1 sound card (X1600 I2S + CS43131)");
MODULE_LICENSE("GPL");
