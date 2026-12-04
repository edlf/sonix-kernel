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
// MCLK is 22.5792 MHz for the 44.1 kHz rates and 24.576 MHz for the others,
// the two the CS43131 takes without its PLL (which needs its interrupt, not
// wired here). The bit clock is 64 fs.

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "../as-v1/asoc-aic.h"

#define MCLK_44K1		22579200
#define MCLK_48K		24576000
#define BCLK_FS			64

// CS43130_MCLK_SRC_EXT of the cs43130 driver.
#define CS43130_MCLK_SRC_EXT	0

static int output_port;

static int output_port_get(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = output_port;
	return 0;
}

static int output_port_put(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	int val = ucontrol->value.integer.value[0];

	if (val < 0 || val > 5)
		return -EINVAL;
	if (val == output_port)
		return 0;
	output_port = val;
	return 1;
}

static const struct snd_kcontrol_new hiby_r1_controls[] = {
	SOC_SINGLE_EXT("Output Port Switch", SND_SOC_NOPM, 0, 5, 0,
		       output_port_get, output_port_put),
};

static int hiby_r1_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = asoc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = asoc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = asoc_rtd_to_codec(rtd, 0);
	unsigned int rate = params_rate(params);
	unsigned int mclk = MCLK_44K1 % rate ? MCLK_48K : MCLK_44K1;
	int ret;

	if (mclk % (rate * BCLK_FS))
		return -EINVAL;

	// The X1600's I2S: master (its driver takes CBS_CFM for that).
	ret = snd_soc_dai_set_fmt(cpu_dai, SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				  SND_SOC_DAIFMT_CBS_CFM);
	if (ret)
		return ret;
	ret = snd_soc_dai_set_sysclk(cpu_dai, INGENIC_I2S_PLAYBACK, mclk, SND_SOC_CLOCK_OUT);
	if (ret)
		return ret;
	ret = snd_soc_dai_set_clkdiv(cpu_dai, INGENIC_I2S_PLAYBACK, mclk / rate / BCLK_FS);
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
				   SND_SOC_DAIFMT_CBS_CFS);
}

static const struct snd_soc_ops hiby_r1_ops = {
	.hw_params = hiby_r1_hw_params,
};

static int hiby_r1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct snd_soc_dai_link_component *comps;
	struct snd_soc_dai_link *link;
	struct snd_soc_card *card;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	link = devm_kzalloc(dev, sizeof(*link), GFP_KERNEL);
	comps = devm_kcalloc(dev, 3, sizeof(*comps), GFP_KERNEL);
	if (!card || !link || !comps)
		return -ENOMEM;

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

	card->dev = dev;
	card->owner = THIS_MODULE;
	card->name = "hiby-sound-card";
	card->dai_link = link;
	card->num_links = 1;
	card->controls = hiby_r1_controls;
	card->num_controls = ARRAY_SIZE(hiby_r1_controls);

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
