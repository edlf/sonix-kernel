// SPDX-License-Identifier: GPL-2.0
//
// hiby_r3proii -- the sound card of the HiBy R3 Pro II: the X1600 I2S
// controller as clock and frame slave, the HBC3000 FPGA as master making the
// clocks from its crystals and switching the outputs, and two CS43198 DACs.
// A port of the 4.4 kernel's x1600_hiby_r3proii_sound_card.
//
//   compatible = "hiby,r3proii-sound";
//   hiby,cpu-dai = <&i2s>;
//   hiby,platform = <&aic>;
//   hiby,codec = <&dac>;            the hiby,cs43198-dual codec
//   hiby,hbc3000 = <&hbc3000>;
//   dac-power-gpios = <...>;        DAC_PWR_EN, high: on
//   mute-gpios = <...>, ...;        the analog stages' mutes, high: muted
//
// As on 4.4 the card is "hiby-sound-card" with two PCMs on the one I2S,
// "x1600-i2s" (the DACs) and "x1600-spdif" (S/PDIF out of the HBC3000, no
// codec), and the controls the HiBy player sets:
//
//   Output Port Switch   1, 2  the 3.5 mm jack (line out, headphones): one
//                              path, so moving between them does nothing
//                        3     the 4.4 mm jack; mute, routing and unmute run
//                              on every write of 3, so a change of "Balance
//                              Lineout En" applies on the next one
//                        4     S/PDIF: the HBC3000 on, the DACs off, muted
//                        0, 5-7  everything off
//   Balance Lineout En   the 4.4 mm jack as line out (1) or headphones (0)
//   DOP_EN               1: rates from 176.4 kHz up carry DoP
//
// A stream opened before anything wrote Output Port Switch picks route 2, so
// a player that knows nothing of it still gets sound.
//
// The quiet stop and start (ingenic_pcm_set_playback_hooks): at a STOP the
// music fades out and silence goes on with the HBC3000's clocks running;
// then the analog stages are muted, and only then are the clocks stopped.
// The stages stay muted until the clocks run again at the next START, and
// DAC_WAKE_MS after: a DAC whose output is live when its clocks stop or
// start pops in the headphones. A route switch while quiet leaves them
// muted too. (The 4.4 card stopped the clocks with the outputs live.)

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "../as-v1/asoc-aic.h"
#include "../as-v1/asoc-dma.h"
#include "hiby_cs43198_dual.h"
#include "hiby_hbc3000.h"

#define MCLK_44K1		22579200
#define MCLK_48K		24576000

#define DOP_MIN_RATE		176400
// How long the outputs stay muted after the DACs are powered up.
#define DAC_SETTLE_MS		50
// How long the outputs stay muted after the clocks start again, for the DACs
// to lock to them.
#define DAC_WAKE_MS		30
// How long hw_params waits for a quiet stop still under way.
#define QUIET_WAIT_MS		1000

#define ROUTE_OFF		0
#define ROUTE_LINEOUT		1
#define ROUTE_HP		2
#define ROUTE_BALANCED		3
#define ROUTE_SPDIF		4
#define ROUTE_DEFAULT		ROUTE_HP

struct gpo_setting {
	u8 gpo;
	u8 value;
};

// HBC3000 output lines for each route, written in this order.
static const struct gpo_setting gpo_balanced_lineout[] = {
	{ 0x0d, 0 }, { 0x10, 0 }, { 0x0e, 0 }, { 0x0f, 0 }, { 0x1d, 1 },
	{ 0x1e, 0 }, { 0x20, 0 }, { 0x23, 1 }, { 0x21, 1 }, { 0x22, 1 },
};

static const struct gpo_setting gpo_balanced_hp[] = {
	{ 0x0d, 1 }, { 0x10, 0 }, { 0x0e, 1 }, { 0x0f, 1 }, { 0x1d, 0 },
	{ 0x1e, 1 }, { 0x20, 1 }, { 0x23, 0 }, { 0x21, 1 }, { 0x22, 0 },
};

static const struct gpo_setting gpo_single_ended[] = {
	{ 0x0d, 1 }, { 0x10, 1 }, { 0x0e, 1 }, { 0x0f, 0 }, { 0x1d, 0 },
	{ 0x1e, 1 }, { 0x20, 0 }, { 0x1b, 1 }, { 0x1c, 1 }, { 0x23, 0 },
	{ 0x21, 0 }, { 0x22, 0 },
};

static const struct gpo_setting gpo_balanced_dac[] = {
	{ 0x1b, 1 }, { 0x1c, 1 },
};

static const struct gpo_setting gpo_analog_off[] = {
	{ 0x0d, 0 }, { 0x10, 0 }, { 0x0e, 0 }, { 0x0f, 0 }, { 0x1d, 0 },
	{ 0x1e, 0 }, { 0x20, 0 }, { 0x1b, 0 }, { 0x1c, 0 },
};

struct hiby_r3 {
	struct snd_soc_card card;
	struct snd_soc_dai_link links[2];
	struct hbc3000 *hbc;
	struct gpio_desc *dac_power;
	struct gpio_descs *mutes;

	struct mutex lock;		// the route and the settings below
	int route;
	bool route_set;			// written by user space
	int balance_lineout;
	int dop_en;

	// Read in trigger, set in hw_params.
	unsigned int rate;
	bool dop;
	struct delayed_work xtal_work;

	// The quiet stop and start. quieted (under lock): the analog stages are
	// muted for one, and unmuted by the wake. stopped: no quiet stop is
	// under way, so the HBC3000 may be touched.
	bool quieted;
	struct work_struct wake_work;
	struct completion stopped;
	struct ingenic_pcm_playback_hooks hooks;
};

// /sys/module/snd_hiby_r3proii/parameters/trace, 1: the quiet stops and
// wakes are logged (dmesg)
static bool trace;
module_param(trace, bool, 0644);

static bool route_is_analog(int route)
{
	return route == ROUTE_LINEOUT || route == ROUTE_HP || route == ROUTE_BALANCED;
}

static void set_gpos(struct hiby_r3 *r3, const struct gpo_setting *s, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		hbc3000_set_gpo(r3->hbc, s[i].gpo, s[i].value);
}

#define SET_GPOS(r3, table) set_gpos(r3, table, ARRAY_SIZE(table))

static void analog_mute(struct hiby_r3 *r3, bool mute)
{
	unsigned int i;

	for (i = 0; i < r3->mutes->ndescs; i++)
		gpiod_set_value_cansleep(r3->mutes->desc[i], mute);
}

// Powers the DACs up from off: DAC_PWR_EN low for 2 ms, then high.
static void dac_power_up(struct hiby_r3 *r3)
{
	gpiod_set_value_cansleep(r3->dac_power, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(r3->dac_power, 1);
}

// Switches to a route. The analog stages stay muted while the HBC3000 is
// powered and loaded, the DACs powered up and the output switches set, and
// DAC_SETTLE_MS after. Returns 1 if the route changed.
static int hiby_r3_set_route(struct hiby_r3 *r3, int val)
{
	bool change = val != r3->route;
	int ret = 0;

	lockdep_assert_held(&r3->lock);
	if ((val == ROUTE_LINEOUT && r3->route == ROUTE_HP) ||
	    (val == ROUTE_HP && r3->route == ROUTE_LINEOUT))
		return 0;
	if (!change && val != ROUTE_BALANCED)
		return 0;

	switch (val) {
	case ROUTE_LINEOUT:
	case ROUTE_HP:
		analog_mute(r3, true);
		usleep_range(5000, 6000);
		hbc3000_set_spdif(r3->hbc, false);
		ret = hbc3000_enable(r3->hbc);
		if (ret)
			break;
		dac_power_up(r3);
		SET_GPOS(r3, gpo_single_ended);
		msleep(DAC_SETTLE_MS);
		if (!r3->quieted)
			analog_mute(r3, false);
		break;
	case ROUTE_BALANCED:
		analog_mute(r3, true);
		usleep_range(5000, 6000);
		if (change) {
			hbc3000_set_spdif(r3->hbc, false);
			ret = hbc3000_enable(r3->hbc);
			if (ret)
				break;
			dac_power_up(r3);
		}
		if (r3->balance_lineout)
			SET_GPOS(r3, gpo_balanced_lineout);
		else
			SET_GPOS(r3, gpo_balanced_hp);
		if (change) {
			SET_GPOS(r3, gpo_balanced_dac);
			msleep(DAC_SETTLE_MS);
		}
		if (!r3->quieted)
			analog_mute(r3, false);
		if (!change)
			return 0;
		break;
	case ROUTE_SPDIF:
		hbc3000_set_spdif(r3->hbc, true);
		ret = hbc3000_enable(r3->hbc);
		gpiod_set_value_cansleep(r3->dac_power, 0);
		SET_GPOS(r3, gpo_analog_off);
		analog_mute(r3, true);
		break;
	default:
		hbc3000_set_spdif(r3->hbc, true);
		hbc3000_disable(r3->hbc);
		gpiod_set_value_cansleep(r3->dac_power, 0);
		// Kept for the next enable.
		SET_GPOS(r3, gpo_analog_off);
		analog_mute(r3, true);
		break;
	}
	if (ret) {
		// The HBC3000 did not come up: everything off.
		gpiod_set_value_cansleep(r3->dac_power, 0);
		analog_mute(r3, true);
		hbc3000_disable(r3->hbc);
		r3->route = ROUTE_OFF;
		return ret;
	}
	r3->route = val;
	hbc3000_run(r3->hbc, true);
	return 1;
}

// --- controls ---------------------------------------------------------------

enum {
	CTL_ROUTE,
	CTL_BALANCE_LINEOUT,
	CTL_DOP,
};

static int hiby_r3_ctl_get(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct hiby_r3 *r3 = snd_soc_card_get_drvdata(snd_kcontrol_chip(kcontrol));
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;

	mutex_lock(&r3->lock);
	switch (mc->shift) {
	case CTL_ROUTE:
		ucontrol->value.integer.value[0] = r3->route;
		break;
	case CTL_BALANCE_LINEOUT:
		ucontrol->value.integer.value[0] = r3->balance_lineout;
		break;
	default:
		ucontrol->value.integer.value[0] = r3->dop_en;
		break;
	}
	mutex_unlock(&r3->lock);
	return 0;
}

static int hiby_r3_ctl_put(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct hiby_r3 *r3 = snd_soc_card_get_drvdata(snd_kcontrol_chip(kcontrol));
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	long v = ucontrol->value.integer.value[0];
	int ret;

	if (v < 0 || v > mc->max)
		return -EINVAL;

	mutex_lock(&r3->lock);
	switch (mc->shift) {
	case CTL_ROUTE:
		r3->route_set = true;
		ret = hiby_r3_set_route(r3, v);
		break;
	case CTL_BALANCE_LINEOUT:
		ret = r3->balance_lineout != v;
		r3->balance_lineout = v;
		break;
	default:
		ret = r3->dop_en != v;
		r3->dop_en = v;
		break;
	}
	mutex_unlock(&r3->lock);
	return ret;
}

#define R3_CTL(name, ctl, max) \
	SOC_SINGLE_EXT(name, SND_SOC_NOPM, ctl, max, 0, hiby_r3_ctl_get, hiby_r3_ctl_put)

static const struct snd_kcontrol_new hiby_r3_controls[] = {
	R3_CTL("Balance Lineout En", CTL_BALANCE_LINEOUT, 1),
	R3_CTL("Output Port Switch", CTL_ROUTE, 7),
	R3_CTL("DOP_EN", CTL_DOP, 1),
};

// --- the links --------------------------------------------------------------

// The crystal a rate does not use is powered down 1 s after playback starts,
// and up again when it stops: misc bit 1 for the 48 kHz family, bit 2 for
// the 44.1 kHz one, as the 4.4 card did.
static int hiby_r3_unused_xtal(unsigned int rate)
{
	return rate % 44100 ? 1 : 2;
}

static void hiby_r3_xtal_work(struct work_struct *work)
{
	struct hiby_r3 *r3 = container_of(work, struct hiby_r3, xtal_work.work);

	hbc3000_xtal_power_down(r3->hbc, hiby_r3_unused_xtal(READ_ONCE(r3->rate)), true);
}

static int hiby_r3_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct hiby_r3 *r3 = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int rate = params_rate(params);
	bool spdif = rtd->dai_link == &r3->links[1];
	bool dop;
	int ret;

	// The link's hw_params runs before the DMA's, which waits for the
	// quiet stop too: the clocks must not change while it fades.
	if (!wait_for_completion_timeout(&r3->stopped, msecs_to_jiffies(QUIET_WAIT_MS)))
		dev_warn(rtd->dev, "quiet stop still under way\n");
	cancel_delayed_work_sync(&r3->xtal_work);

	mutex_lock(&r3->lock);
	if (!r3->route_set && r3->route == ROUTE_OFF) {
		ret = hiby_r3_set_route(r3, spdif ? ROUTE_SPDIF : ROUTE_DEFAULT);
		if (ret < 0)
			goto out;
	}
	dop = !spdif && rate >= DOP_MIN_RATE && r3->dop_en;
	ret = hbc3000_set_rate(r3->hbc, rate, dop ? HBC3000_MODE_DOP : HBC3000_MODE_PCM);
	if (ret < 0)
		goto out;
	WRITE_ONCE(r3->rate, rate);
	WRITE_ONCE(r3->dop, dop);
	if (!spdif)
		hiby_cs43198_dual_set_dsd(snd_soc_rtd_to_codec(rtd, 0)->component, dop);

	// The HBC3000 is the I2S master; the X1600 follows its clocks. Its own
	// clock still runs, at the MCLK rate of the family; MCLK stays off the
	// pin (pinctrl).
	ret = snd_soc_dai_set_fmt(cpu_dai, SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				  SND_SOC_DAIFMT_CBP_CFP);
	if (ret)
		goto out;
	ret = snd_soc_dai_set_sysclk(cpu_dai, INGENIC_I2S_PLAYBACK,
				     MCLK_44K1 % rate ? MCLK_48K : MCLK_44K1, SND_SOC_CLOCK_IN);
out:
	mutex_unlock(&r3->lock);
	return ret < 0 ? ret : 0;
}

// Atomic: SPI words and the run line only. With DoP the HBC3000 starts and
// stops 10 ms late, as on 4.4. A STOP that the DMA turned into a quiet stop
// (the links stop component first, so it has) leaves the clocks running:
// hiby_r3_quiet() stops them once the outputs are muted. The trigger runs
// with interrupts off on the one CPU, so the quiet work has not run yet.
static int hiby_r3_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct hiby_r3 *r3 = snd_soc_card_get_drvdata(rtd->card);
	struct ingenic_pcm_runtime_data *prtd = substream_to_prtd(substream);
	bool dop = READ_ONCE(r3->dop);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		if (dop)
			mdelay(10);
		hbc3000_run(r3->hbc, true);
		mod_delayed_work(system_wq, &r3->xtal_work, HZ);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		cancel_delayed_work(&r3->xtal_work);
		hbc3000_xtal_power_down(r3->hbc, hiby_r3_unused_xtal(READ_ONCE(r3->rate)),
					false);
		if (cmd == SNDRV_PCM_TRIGGER_STOP && prtd && atomic_read(&prtd->quiet)) {
			reinit_completion(&r3->stopped);
			return 0;
		}
		if (dop)
			mdelay(10);
		hbc3000_run(r3->hbc, false);
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct snd_soc_ops hiby_r3_ops = {
	.hw_params = hiby_r3_hw_params,
	.trigger = hiby_r3_trigger,
};

// The I2S controller's DAI says 8-192 kHz, its limit as clock master; as a
// slave it takes what the HBC3000 sends, up to 768 kHz (DSD256 over DoP) as
// on the 4.4 kernel. The codec lists the rates.
static int hiby_r3_link_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai_driver *drv = snd_soc_rtd_to_cpu(rtd, 0)->driver;

	drv->playback.rates = SNDRV_PCM_RATE_CONTINUOUS;
	drv->playback.rate_min = 8000;
	drv->playback.rate_max = 768000;
	return 0;
}

// The S/PDIF PCM has no codec to list them.
static const unsigned int hiby_r3_spdif_rates[] = {
	32000, 44100, 48000, 88200, 96000, 176400, 192000,
};

static const struct snd_pcm_hw_constraint_list hiby_r3_spdif_rate_list = {
	.count = ARRAY_SIZE(hiby_r3_spdif_rates),
	.list = hiby_r3_spdif_rates,
};

static int hiby_r3_spdif_startup(struct snd_pcm_substream *substream)
{
	return snd_pcm_hw_constraint_list(substream->runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
					  &hiby_r3_spdif_rate_list);
}

static const struct snd_soc_ops hiby_r3_spdif_ops = {
	.startup = hiby_r3_spdif_startup,
	.hw_params = hiby_r3_hw_params,
	.trigger = hiby_r3_trigger,
};

// --- the quiet stop and start -----------------------------------------------

// From the DMA's quiet work, the music faded out and silence going out: the
// analog stages muted, then the clocks stopped.
static void hiby_r3_quiet(void *data)
{
	struct hiby_r3 *r3 = data;
	bool muted = false;
	int route;

	cancel_work_sync(&r3->wake_work);
	mutex_lock(&r3->lock);
	route = r3->route;
	if (route_is_analog(route) && !r3->quieted) {
		analog_mute(r3, true);
		usleep_range(5000, 6000);
		muted = true;
	}
	r3->quieted = true;
	if (READ_ONCE(r3->dop))
		msleep(10);
	hbc3000_run(r3->hbc, false);
	mutex_unlock(&r3->lock);
	complete_all(&r3->stopped);
	if (READ_ONCE(trace))
		dev_info(r3->card.dev, "trace: quiet, route %d%s, clocks stopped\n", route,
			 muted ? ", muted" : "");
}

// After the START, the clocks running: the analog stages unmuted once the
// DACs have locked to them.
static void hiby_r3_wake_fn(struct work_struct *work)
{
	struct hiby_r3 *r3 = container_of(work, struct hiby_r3, wake_work);
	bool unmuted = false;
	int route;

	msleep(DAC_WAKE_MS);
	mutex_lock(&r3->lock);
	route = r3->route;
	if (r3->quieted && route_is_analog(route)) {
		analog_mute(r3, false);
		r3->quieted = false;
		unmuted = true;
	}
	mutex_unlock(&r3->lock);
	if (READ_ONCE(trace))
		dev_info(r3->card.dev, "trace: wake, route %d%s\n", route,
			 unmuted ? ", unmuted" : "");
}

// From the START trigger (atomic).
static void hiby_r3_wake(void *data)
{
	struct hiby_r3 *r3 = data;

	schedule_work(&r3->wake_work);
}

// At the STOP (atomic): DoP is not faded, its samples are not PCM.
static bool hiby_r3_fade(void *data)
{
	struct hiby_r3 *r3 = data;

	return !READ_ONCE(r3->dop);
}

static void hiby_r3_clear_hooks(void *data)
{
	struct hiby_r3 *r3 = data;

	ingenic_pcm_set_playback_hooks(NULL);
	cancel_work_sync(&r3->wake_work);
}

// In a suspend the HBC3000 loses its power after this card, and the output
// switches with it. The analog stages are muted and the DACs powered down
// first; the route is forgotten, so the next write of one powers everything
// back.
static int hiby_r3_suspend_pre(struct snd_soc_card *card)
{
	struct hiby_r3 *r3 = snd_soc_card_get_drvdata(card);

	cancel_delayed_work_sync(&r3->xtal_work);
	cancel_work_sync(&r3->wake_work);
	mutex_lock(&r3->lock);
	analog_mute(r3, true);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(r3->dac_power, 0);
	r3->quieted = true;
	r3->route = ROUTE_OFF;
	r3->route_set = false;
	mutex_unlock(&r3->lock);
	return 0;
}

static void hiby_r3_put_nodes(void *data)
{
	struct hiby_r3 *r3 = data;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(r3->links); i++) {
		of_node_put(r3->links[i].cpus->of_node);
		of_node_put(r3->links[i].platforms->of_node);
	}
	of_node_put(r3->links[0].codecs->of_node);
}

static void hiby_r3_cancel_work(void *data)
{
	struct hiby_r3 *r3 = data;

	cancel_delayed_work_sync(&r3->xtal_work);
}

static int hiby_r3_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct snd_soc_dai_link_component *comps;
	struct device_node *hbc_np;
	struct snd_soc_dai_link *link;
	struct hiby_r3 *r3;
	int ret, i;

	r3 = devm_kzalloc(dev, sizeof(*r3), GFP_KERNEL);
	comps = devm_kcalloc(dev, 5, sizeof(*comps), GFP_KERNEL);
	if (!r3 || !comps)
		return -ENOMEM;
	mutex_init(&r3->lock);
	INIT_DELAYED_WORK(&r3->xtal_work, hiby_r3_xtal_work);
	INIT_WORK(&r3->wake_work, hiby_r3_wake_fn);
	init_completion(&r3->stopped);
	complete_all(&r3->stopped);
	r3->rate = 44100;
	r3->quieted = true;	// the mutes start high

	hbc_np = of_parse_phandle(np, "hiby,hbc3000", 0);
	r3->hbc = hbc3000_get(dev, hbc_np);
	of_node_put(hbc_np);
	if (IS_ERR(r3->hbc))
		return dev_err_probe(dev, PTR_ERR(r3->hbc), "no HBC3000\n");

	// Off and muted until a route is picked.
	r3->dac_power = devm_gpiod_get(dev, "dac-power", GPIOD_OUT_LOW);
	if (IS_ERR(r3->dac_power))
		return dev_err_probe(dev, PTR_ERR(r3->dac_power), "no dac-power GPIO\n");
	r3->mutes = devm_gpiod_get_array(dev, "mute", GPIOD_OUT_HIGH);
	if (IS_ERR(r3->mutes))
		return dev_err_probe(dev, PTR_ERR(r3->mutes), "no mute GPIOs\n");

	ret = devm_add_action_or_reset(dev, hiby_r3_cancel_work, r3);
	if (ret)
		return ret;

	for (i = 0; i < 2; i++) {
		link = &r3->links[i];
		link->cpus = &comps[i * 2];
		link->num_cpus = 1;
		link->platforms = &comps[i * 2 + 1];
		link->num_platforms = 1;
		link->cpus->of_node = of_parse_phandle(np, "hiby,cpu-dai", 0);
		link->platforms->of_node = of_parse_phandle(np, "hiby,platform", 0);
		link->playback_only = 1;
		link->init = hiby_r3_link_init;
		// The DMA first: it turns the STOP into a quiet stop.
		link->trigger_stop = SND_SOC_TRIGGER_ORDER_LDC;
	}
	r3->links[0].codecs = &comps[4];
	r3->links[0].num_codecs = 1;
	r3->links[0].codecs->of_node = of_parse_phandle(np, "hiby,codec", 0);
	r3->links[0].codecs->dai_name = "cs43198-hifi";
	r3->links[0].name = "x1600-i2s";
	r3->links[0].stream_name = "x1600-i2s-pcm";
	r3->links[0].ops = &hiby_r3_ops;

	r3->links[1].codecs = &snd_soc_dummy_dlc;
	r3->links[1].num_codecs = 1;
	r3->links[1].name = "x1600-spdif";
	r3->links[1].stream_name = "x1600-spdif-pcm";
	r3->links[1].ops = &hiby_r3_spdif_ops;

	ret = devm_add_action_or_reset(dev, hiby_r3_put_nodes, r3);
	if (ret)
		return ret;
	for (i = 0; i < 2; i++)
		if (!r3->links[i].cpus->of_node || !r3->links[i].platforms->of_node)
			return dev_err_probe(dev, -EINVAL, "hiby,cpu-dai or platform missing\n");
	if (!r3->links[0].codecs->of_node)
		return dev_err_probe(dev, -EINVAL, "hiby,codec missing\n");

	r3->card.dev = dev;
	r3->card.owner = THIS_MODULE;
	r3->card.name = "hiby-sound-card";
	r3->card.dai_link = r3->links;
	r3->card.num_links = ARRAY_SIZE(r3->links);
	r3->card.controls = hiby_r3_controls;
	r3->card.num_controls = ARRAY_SIZE(hiby_r3_controls);
	r3->card.suspend_pre = hiby_r3_suspend_pre;
	snd_soc_card_set_drvdata(&r3->card, r3);

	ret = devm_snd_soc_register_card(dev, &r3->card);
	if (ret)
		return dev_err_probe(dev, ret, "card not registered\n");

	r3->hooks.quiet = hiby_r3_quiet;
	r3->hooks.wake = hiby_r3_wake;
	r3->hooks.fade = hiby_r3_fade;
	r3->hooks.data = r3;
	ingenic_pcm_set_playback_hooks(&r3->hooks);
	return devm_add_action_or_reset(dev, hiby_r3_clear_hooks, r3);
}

static const struct of_device_id hiby_r3_of_match[] = {
	{ .compatible = "hiby,r3proii-sound" },
	{ }
};
MODULE_DEVICE_TABLE(of, hiby_r3_of_match);

static struct platform_driver hiby_r3_driver = {
	.probe = hiby_r3_probe,
	.driver = {
		.name = "hiby-r3proii-sound",
		.of_match_table = hiby_r3_of_match,
		.pm = &snd_soc_pm_ops,
	},
};
module_platform_driver(hiby_r3_driver);

MODULE_DESCRIPTION("HiBy R3 Pro II sound card (X1600 I2S + HBC3000 + 2x CS43198)");
MODULE_LICENSE("GPL");
