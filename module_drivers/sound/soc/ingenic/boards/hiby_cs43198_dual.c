// SPDX-License-Identifier: GPL-2.0
//
// hiby_cs43198_dual -- the two Cirrus Logic CS43198 DACs of the HiBy R3 Pro
// II as one ASoC codec, "cs43198-hifi": a port of the 4.4 kernel's
// codec_cs43198_dual, with its register sets.
//
//   compatible = "hiby,cs43198-dual";
//   reg = <0x30>;                  the right channel's DAC
//   hiby,left-reg = <0x33>;        the left channel's, on the same bus
//
// The DACs get their clocks from the HBC3000 and their power from the sound
// card (DAC_PWR_EN), which powers them up when it picks an output. Every
// prepare loads the whole register set again, for PCM or for DSD (DoP) as
// the card says with hiby_cs43198_dual_set_dsd(). Registers are written only
// while a stream is open; the controls are applied at the next prepare.
//
// Mixer controls:
//   Left/Right Playback Volume   0..255, the attenuation register (0: 0 dB)
//   Digital Filter   PCM filter 0..3 (fast/slow roll-off, low latency or
//                    phase compensated); 4 reads as 0
//   NOS_EN           1: PCM filter off (non-oversampling)
//   DRE_EN           dynamic range enhancement
//   Mute Output, Soft Mute   kept, no effect (as on 4.4)

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "hiby_cs43198_dual.h"

#define CS43198_ADDR_LEFT	0x33

// Registers, 24-bit addresses.
#define CS43198_DSD_VOL_B	0x070000
#define CS43198_DSD_VOL_A	0x070001
#define CS43198_PCM_FILTER	0x090000
#define CS43198_PCM_VOL_B	0x090001
#define CS43198_PCM_VOL_A	0x090002

#define CS43198_REG_END		0xffffff

#define CS43198_FILTER_DEFAULT	0x02
#define CS43198_FILTER_NOS	0x22

struct cs43198_reg {
	u32 reg;
	u8 val;
};

struct cs43198_dual {
	struct i2c_client *right;
	struct i2c_client *left;
	struct mutex lock;		// the registers and the settings below
	bool powered;			// a stream is open
	bool dsd;
	unsigned int rate;

	unsigned int vol_left, vol_right;
	unsigned int filter;		// 0..4, as written
	bool nos, dre;
	unsigned int mute, soft_mute;
};

// Loaded at every prepare, then patched by the PCM or DSD set below. The PCM
// filter entry follows the Digital Filter and NOS_EN controls.
static const struct cs43198_reg cs43198_default_regs[] = {
	{ 0x010006, 0x04 }, { 0x020052, 0x06 }, { 0x01000b, 0x01 },
	{ 0x01000c, 0x00 }, { 0x05000a, 0x07 }, { 0x05000b, 0x0f },
	{ 0x06000a, 0x07 }, { 0x06000b, 0x0f }, { 0x070000, 0xff },
	{ 0x070001, 0xff }, { 0x070004, 0x02 }, { 0x070006, 0x40 },
	{ 0x090000, 0x02 }, { 0x090001, 0xff }, { 0x090002, 0xff },
	{ 0x090003, 0x90 }, { 0x090004, 0x00 }, { 0x0b0000, 0x06 },
	{ 0x080000, 0x31 }, { 0x070002, 0xa0 }, { 0x020000, 0xae },
	{ 0x09000a, 0xf0 }, { 0x09000b, 0x0c },
	{ CS43198_REG_END, 0x00 },
};

static const struct cs43198_reg cs43198_dsd_regs[] = {
	{ 0x180009, 0xd1 }, { 0x18000a, 0x4b }, { 0x18000b, 0xda },
	{ 0x18000c, 0x7f }, { 0x18000f, 0xf7 }, { 0x180010, 0x04 },
	{ 0x180019, 0xd1 }, { 0x18001a, 0x4b }, { 0x18001b, 0xda },
	{ 0x18001c, 0x7f }, { 0x18001f, 0x6d }, { 0x180020, 0x02 },
	{ 0x180029, 0xd1 }, { 0x18002a, 0x4b }, { 0x18002b, 0xda },
	{ 0x18002c, 0x7f }, { 0x18002f, 0x84 }, { 0x180030, 0x02 },
	{ 0x180039, 0xd1 }, { 0x18003a, 0x4b }, { 0x18003b, 0xda },
	{ 0x18003c, 0x7f }, { 0x18003f, 0xbf }, { 0x180040, 0x01 },
	{ CS43198_REG_END, 0xff },
};

static const struct cs43198_reg cs43198_pcm_regs[] = {
	{ 0x180009, 0x2f }, { 0x18000a, 0xb4 }, { 0x18000b, 0x25 },
	{ 0x18000c, 0x80 }, { 0x18000f, 0x09 }, { 0x180010, 0xfb },
	{ 0x180019, 0x2f }, { 0x18001a, 0xb4 }, { 0x18001b, 0x25 },
	{ 0x18001c, 0x80 }, { 0x18001f, 0x93 }, { 0x180020, 0xfd },
	{ 0x180029, 0x2f }, { 0x18002a, 0xb4 }, { 0x18002b, 0x25 },
	{ 0x18002c, 0x80 }, { 0x18002f, 0x7c }, { 0x180030, 0xfd },
	{ 0x180039, 0x2f }, { 0x18003a, 0xb4 }, { 0x18003b, 0x25 },
	{ 0x18003c, 0x80 }, { 0x18003f, 0x41 }, { 0x180040, 0xfe },
	{ CS43198_REG_END, 0xff },
};

// One register write: the address MSB first, a zero byte, the value.
static int cs43198_write(struct cs43198_dual *cs, struct i2c_client *client, u32 reg, u8 val)
{
	u8 buf[5] = { reg >> 16, reg >> 8, reg, 0, val };
	int ret;

	lockdep_assert_held(&cs->lock);
	if (!cs->powered)
		return -ENODEV;
	ret = i2c_master_send(client, buf, sizeof(buf));
	if (ret == sizeof(buf))
		return 0;
	dev_dbg(&client->dev, "write %06x: %d\n", reg, ret);
	return ret < 0 ? ret : -EIO;
}

static int cs43198_write_both(struct cs43198_dual *cs, u32 reg, u8 val)
{
	cs43198_write(cs, cs->left, reg, val);
	return cs43198_write(cs, cs->right, reg, val);
}

static u8 cs43198_filter_reg(struct cs43198_dual *cs)
{
	if (cs->nos)
		return CS43198_FILTER_NOS;
	return (cs->filter < 4 ? cs->filter : 0) << 6 | CS43198_FILTER_DEFAULT;
}

static void cs43198_write_array(struct cs43198_dual *cs, const struct cs43198_reg *r)
{
	for (; r->reg != CS43198_REG_END; r++)
		cs43198_write_both(cs, r->reg,
				   r->reg == CS43198_PCM_FILTER ? cs43198_filter_reg(cs) : r->val);
}

static void cs43198_write_volume(struct cs43198_dual *cs, struct i2c_client *client, u8 vol)
{
	cs43198_write(cs, client, CS43198_PCM_VOL_A, vol);
	cs43198_write(cs, client, CS43198_PCM_VOL_B, vol);
	cs43198_write(cs, client, CS43198_DSD_VOL_A, vol);
	cs43198_write(cs, client, CS43198_DSD_VOL_B, vol);
}

static void cs43198_write_dre(struct cs43198_dual *cs)
{
	cs43198_write_both(cs, 0x010010, 0x99);
	if (cs->dre) {
		cs43198_write_both(cs, 0x0c0001, 1);
		cs43198_write_both(cs, 0x010010, 0);
		cs43198_write_both(cs, 0x010010, 0x99);
		cs43198_write_both(cs, 0x0c0056, 0x2f);
	} else {
		cs43198_write_both(cs, 0x0c0001, 0);
	}
	cs43198_write_both(cs, 0x010010, 0);
}

// --- mixer controls ---------------------------------------------------------

enum {
	CTL_VOL_LEFT,
	CTL_VOL_RIGHT,
	CTL_MUTE,
	CTL_FILTER,
	CTL_SOFT_MUTE,
	CTL_NOS,
	CTL_DRE,
};

static unsigned int *cs43198_ctl_val(struct cs43198_dual *cs, int ctl, unsigned int *tmp)
{
	switch (ctl) {
	case CTL_VOL_LEFT:
		return &cs->vol_left;
	case CTL_VOL_RIGHT:
		return &cs->vol_right;
	case CTL_MUTE:
		return &cs->mute;
	case CTL_FILTER:
		return &cs->filter;
	case CTL_SOFT_MUTE:
		return &cs->soft_mute;
	case CTL_NOS:
		*tmp = cs->nos;
		return tmp;
	default:
		*tmp = cs->dre;
		return tmp;
	}
}

static int cs43198_ctl_get(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *c = snd_soc_kcontrol_component(kcontrol);
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	struct cs43198_dual *cs = snd_soc_component_get_drvdata(c);
	unsigned int tmp;

	mutex_lock(&cs->lock);
	ucontrol->value.integer.value[0] = *cs43198_ctl_val(cs, mc->shift, &tmp);
	mutex_unlock(&cs->lock);
	return 0;
}

static int cs43198_ctl_put(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *c = snd_soc_kcontrol_component(kcontrol);
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	struct cs43198_dual *cs = snd_soc_component_get_drvdata(c);
	long v = ucontrol->value.integer.value[0];
	unsigned int old, tmp;

	if (v < 0 || v > mc->max)
		return -EINVAL;

	// As on 4.4: the filter changes 150 ms after NOS_EN is written.
	if (mc->shift == CTL_NOS)
		msleep(150);

	mutex_lock(&cs->lock);
	old = *cs43198_ctl_val(cs, mc->shift, &tmp);
	switch (mc->shift) {
	case CTL_VOL_LEFT:
		cs->vol_left = v;
		cs43198_write_volume(cs, cs->left, v);
		break;
	case CTL_VOL_RIGHT:
		cs->vol_right = v;
		cs43198_write_volume(cs, cs->right, v);
		break;
	case CTL_MUTE:
		cs->mute = v;
		break;
	case CTL_SOFT_MUTE:
		cs->soft_mute = v;
		break;
	case CTL_FILTER:
		cs->filter = v;
		cs43198_write_both(cs, CS43198_PCM_FILTER, cs43198_filter_reg(cs));
		break;
	case CTL_NOS:
		cs->nos = v;
		cs43198_write_both(cs, CS43198_PCM_FILTER, cs43198_filter_reg(cs));
		break;
	case CTL_DRE:
		cs->dre = v;
		cs43198_write_dre(cs);
		break;
	}
	mutex_unlock(&cs->lock);
	return old != v;
}

#define CS43198_CTL(name, ctl, max) \
	SOC_SINGLE_EXT(name, SND_SOC_NOPM, ctl, max, 0, cs43198_ctl_get, cs43198_ctl_put)

static const struct snd_kcontrol_new cs43198_controls[] = {
	CS43198_CTL("Left Playback Volume", CTL_VOL_LEFT, 255),
	CS43198_CTL("Right Playback Volume", CTL_VOL_RIGHT, 255),
	CS43198_CTL("Mute Output", CTL_MUTE, 1),
	CS43198_CTL("Digital Filter", CTL_FILTER, 4),
	CS43198_CTL("Soft Mute", CTL_SOFT_MUTE, 1),
	CS43198_CTL("NOS_EN", CTL_NOS, 1),
	CS43198_CTL("DRE_EN", CTL_DRE, 1),
};

// --- DAI --------------------------------------------------------------------

// The rates the HBC3000 makes clocks for; 705.6 and 768 kHz carry DSD256 over
// DoP.
static const unsigned int cs43198_rates[] = {
	32000, 44100, 48000, 64000, 88200, 96000, 176400, 192000,
	352800, 384000, 705600, 768000,
};

static const struct snd_pcm_hw_constraint_list cs43198_rate_list = {
	.count = ARRAY_SIZE(cs43198_rates),
	.list = cs43198_rates,
};

void hiby_cs43198_dual_set_dsd(struct snd_soc_component *component, bool dsd)
{
	struct cs43198_dual *cs = snd_soc_component_get_drvdata(component);

	mutex_lock(&cs->lock);
	cs->dsd = dsd;
	mutex_unlock(&cs->lock);
}
EXPORT_SYMBOL_GPL(hiby_cs43198_dual_set_dsd);

static int cs43198_startup(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	struct cs43198_dual *cs = snd_soc_component_get_drvdata(dai->component);

	mutex_lock(&cs->lock);
	cs->powered = true;
	mutex_unlock(&cs->lock);
	return snd_pcm_hw_constraint_list(substream->runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
					  &cs43198_rate_list);
}

static void cs43198_shutdown(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	struct cs43198_dual *cs = snd_soc_component_get_drvdata(dai->component);

	mutex_lock(&cs->lock);
	cs->powered = false;
	mutex_unlock(&cs->lock);
}

static int cs43198_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct cs43198_dual *cs = snd_soc_component_get_drvdata(dai->component);

	mutex_lock(&cs->lock);
	cs->rate = params_rate(params);
	mutex_unlock(&cs->lock);
	return 0;
}

// The speed setting for a PCM rate.
static u8 cs43198_pcm_speed(unsigned int rate)
{
	switch (rate) {
	case 32000:
		return 0;
	case 48000:
		return 2;
	case 88200:
		return 3;
	case 96000:
		return 4;
	case 176400:
		return 5;
	case 192000:
		return 6;
	case 352800:
		return 7;
	case 384000:
		return 8;
	default:
		return 1;
	}
}

// Loads the register set for the stream.
static int cs43198_prepare(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	struct cs43198_dual *cs = snd_soc_component_get_drvdata(dai->component);
	u8 speed;

	mutex_lock(&cs->lock);
	cs43198_write_array(cs, cs43198_default_regs);
	if (cs->dsd) {
		cs43198_write_array(cs, cs43198_dsd_regs);
		cs43198_write_dre(cs);
		cs43198_write_both(cs, 0x070006, 0x89);
		// The speed for the frame rate of the DoP stream.
		if (cs->rate == 352800)
			speed = 1;
		else if (cs->rate == 705600)
			speed = 2;
		else
			speed = 0;
		cs43198_write_both(cs, 0x010006, 0x04);
		cs43198_write_both(cs, 0x070004, speed << 2 | 0x12);
		cs43198_write_both(cs, 0x020000, 0xce);
	} else {
		cs43198_write_array(cs, cs43198_pcm_regs);
		cs43198_write_dre(cs);
		cs43198_write_both(cs, 0x090004, 0);
		cs43198_write_both(cs, 0x070004, 0x02);
		cs43198_write_both(cs, 0x01000b, cs43198_pcm_speed(cs->rate));
	}
	cs43198_write_volume(cs, cs->left, cs->vol_left);
	cs43198_write_volume(cs, cs->right, cs->vol_right);
	mutex_unlock(&cs->lock);
	return 0;
}

// The format and clocks are fixed by the HBC3000.
static int cs43198_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	return 0;
}

static const struct snd_soc_dai_ops cs43198_dai_ops = {
	.startup = cs43198_startup,
	.shutdown = cs43198_shutdown,
	.hw_params = cs43198_hw_params,
	.prepare = cs43198_prepare,
	.set_fmt = cs43198_set_fmt,
};

static struct snd_soc_dai_driver cs43198_dai = {
	.name = "cs43198-hifi",
	.ops = &cs43198_dai_ops,
	.playback = {
		.stream_name = "Playback",
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |
			   SNDRV_PCM_FMTBIT_S32_LE,
		// Only KNOT, so the range is not cut to the rates with a bit.
		.rates = SNDRV_PCM_RATE_KNOT,
		.rate_min = 32000,
		.rate_max = 768000,
		.channels_min = 1,
		.channels_max = 2,
	},
};

static const struct snd_soc_component_driver cs43198_component = {
	.controls = cs43198_controls,
	.num_controls = ARRAY_SIZE(cs43198_controls),
	.idle_bias_on = 1,
	.endianness = 1,
};

// --- I2C device -------------------------------------------------------------

static int cs43198_dual_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct cs43198_dual *cs;
	u32 left = CS43198_ADDR_LEFT;

	cs = devm_kzalloc(dev, sizeof(*cs), GFP_KERNEL);
	if (!cs)
		return -ENOMEM;
	mutex_init(&cs->lock);
	cs->right = client;
	cs->vol_left = 0xff;
	cs->vol_right = 0xff;
	cs->dre = true;
	cs->rate = 44100;

	of_property_read_u32(dev->of_node, "hiby,left-reg", &left);
	cs->left = devm_i2c_new_dummy_device(dev, client->adapter, left);
	if (IS_ERR(cs->left))
		return dev_err_probe(dev, PTR_ERR(cs->left), "no left DAC at 0x%02x\n", left);

	i2c_set_clientdata(client, cs);
	return devm_snd_soc_register_component(dev, &cs43198_component, &cs43198_dai, 1);
}

static const struct of_device_id cs43198_dual_of_match[] = {
	{ .compatible = "hiby,cs43198-dual" },
	{ }
};
MODULE_DEVICE_TABLE(of, cs43198_dual_of_match);

static const struct i2c_device_id cs43198_dual_id[] = {
	{ "cs43198-dual" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cs43198_dual_id);

static struct i2c_driver cs43198_dual_driver = {
	.driver = {
		.name = "hiby-cs43198-dual",
		.of_match_table = cs43198_dual_of_match,
	},
	.probe = cs43198_dual_probe,
	.id_table = cs43198_dual_id,
};
module_i2c_driver(cs43198_dual_driver);

MODULE_DESCRIPTION("The two CS43198 DACs of the HiBy R3 Pro II");
MODULE_LICENSE("GPL");
