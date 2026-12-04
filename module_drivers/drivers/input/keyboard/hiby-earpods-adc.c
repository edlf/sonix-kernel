// SPDX-License-Identifier: GPL-2.0
//
// hiby-earpods-adc -- the buttons of a wired headset remote (Apple EarPods
// style) on the HiBy R1 and R3 Pro II, read as a voltage on an SADC AUX
// channel and reported as the input device "earpods_adc": a port of the 4.4
// kernel's sa_earpods_adc.
//
//   compatible = "hiby,earpods-adc";
//   hiby,adc-channel = <2>;            the microphone line
//   hiby,switch = "headset";           hiby-sound-switch's switch that says a
//                                      headset is plugged in; none: always
//   mic-supply = <...>;                optional, the microphone bias
//   poll-interval = <10>;              ms
//   hiby,play-pause-mv = <0 10>;       mV windows of the buttons,
//   hiby,volume-up-mv = <50 250>;      min <= mV < max; the volume buttons
//   hiby,volume-down-mv = <350 550>;   are optional
//   hiby,hold-ms = <500>;              a held centre button becomes a long
//   hiby,repeat-ms = <200>;            press after this, repeating every
//   hiby,click-gap-ms = <500>;         this; clicks end after this gap
//
// The centre button: one, two or three clicks report KEY_PLAYPAUSE,
// KEY_NEXTSONG or KEY_PREVIOUSSONG; held after one or two clicks it reports
// KEY_FASTFORWARD or KEY_REWIND, repeated, until released. The volume
// buttons report KEY_VOLUMEUP and KEY_VOLUMEDOWN as pressed and released.
//
// Polling runs while earpods_adc/earpods_adc_sw on the platform device is
// "on" (it reads 1 or 0); name the node earpods_adc for the 4.4 path,
// /sys/devices/platform/earpods_adc/earpods_adc/earpods_adc_sw. After a
// headset is plugged in, readings in the centre button's window are ignored
// for up to ten polls. As on 4.4 the microphone bias is on from probe, and
// off while polling finds no headset or polling is switched off.

#include <linux/device.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#include "hiby-sound-switch.h"

int ingenic_adc_aux_read_mv(unsigned int channel);

#define EARPODS_SETTLE_POLLS	10
#define EARPODS_START_DELAY	msecs_to_jiffies(500)	// from "on" or resume to the first poll

struct earpods_key;

typedef void (*earpods_process_t)(struct earpods_key *key, struct input_dev *input, bool pressed);

struct earpods_key {
	int hold_polls;			// centre button: polls until a long press
	int repeat_polls;		// polls between long-press repeats
	int reset_polls;		// polls of silence that end the clicks
	u32 min, max;			// mV
	bool last;			// pressed at the previous poll
	int code;			// volume: the key; centre: the long press
	int presses;
	int releases;
	int held;			// polls held
	int repeat;
	int idle;			// polls since the last release
	earpods_process_t process;
};

struct earpods_adc {
	struct device *dev;
	struct input_dev *input;
	struct regulator *mic;
	bool mic_on;
	const char *switch_name;	// NULL: always plugged in
	u32 channel;
	u32 poll_ms;
	struct delayed_work work;
	struct mutex lock;		// enabled, mic_on and the keys
	bool enabled;
	bool ready;			// plugged in and settled
	int settle;			// polls left to ignore the centre button
	int nkeys;
	struct earpods_key keys[3];
};

static void earpods_report(struct input_dev *input, int code, int value)
{
	input_report_key(input, code, value);
	input_sync(input);
}

static void earpods_volume_key_process(struct earpods_key *key, struct input_dev *input,
				       bool pressed)
{
	if (pressed) {
		if (++key->presses == 1)
			earpods_report(input, key->code, 1);
	} else if (key->presses) {
		earpods_report(input, key->code, 0);
		key->presses = 0;
	}
}

static void earpods_key_reset(struct earpods_key *key)
{
	key->code = 0;
	key->presses = 0;
	key->releases = 0;
	key->held = 0;
	key->idle = 0;
}

static void earpods_play_pause_key_process(struct earpods_key *key, struct input_dev *input,
					   bool pressed)
{
	int code;

	if (key->last != pressed) {
		if (pressed)
			key->presses++;
		else
			key->releases++;
		key->idle = 0;
		if (pressed)
			goto clicks;
	} else if (pressed) {
		key->held++;
		if (key->held == key->hold_polls)
			key->repeat = key->repeat_polls;
		else if (key->held > key->hold_polls)
			key->repeat++;
		if (key->repeat >= key->repeat_polls) {
			key->code = key->presses == 1 ? KEY_FASTFORWARD :
				    key->presses == 2 ? KEY_REWIND : 0;
			if (key->code)
				earpods_report(input, key->code, 1);
			key->repeat = 0;
		}
		goto clicks;
	}

	// Released: the end of a long press.
	if (key->held >= key->hold_polls) {
		if (key->code)
			earpods_report(input, key->code, 0);
		key->last = false;
		earpods_key_reset(key);
	}

clicks:
	if (key->presses > 0 && key->presses == key->releases && ++key->idle > key->reset_polls) {
		switch (key->presses) {
		case 1:
			code = KEY_PLAYPAUSE;
			break;
		case 2:
			code = KEY_NEXTSONG;
			break;
		case 3:
			code = KEY_PREVIOUSSONG;
			break;
		default:
			code = 0;
			break;
		}
		if (code) {
			earpods_report(input, code, 1);
			earpods_report(input, code, 0);
		}
		earpods_key_reset(key);
	}
	key->last = pressed;
}

static void earpods_mic_power(struct earpods_adc *ea, bool on)
{
	if (!ea->mic || ea->mic_on == on)
		return;
	if (on && regulator_enable(ea->mic))
		return;
	if (!on)
		regulator_disable(ea->mic);
	ea->mic_on = on;
}

static void earpods_release_all(struct earpods_adc *ea)
{
	int i;

	for (i = 0; i < ea->nkeys; i++)
		if (ea->keys[i].presses)
			ea->keys[i].process(&ea->keys[i], ea->input, false);
}

static void earpods_unplugged(struct earpods_adc *ea)
{
	struct earpods_key *key;
	int i;

	earpods_mic_power(ea, false);
	for (i = 0; i < ea->nkeys; i++) {
		key = &ea->keys[i];
		if (key->presses)
			key->process(key, ea->input, false);
		key->last = false;
		earpods_key_reset(key);
	}
	if (ea->nkeys == 3) {
		ea->keys[1].code = KEY_VOLUMEUP;
		ea->keys[2].code = KEY_VOLUMEDOWN;
	}
	ea->settle = EARPODS_SETTLE_POLLS;
	ea->ready = false;
}

static void earpods_adc_work(struct work_struct *work)
{
	struct earpods_adc *ea = container_of(work, struct earpods_adc, work.work);
	struct earpods_key *key;
	int i, mv;

	mutex_lock(&ea->lock);
	if (!ea->enabled)
		goto out;

	// No switch driver answers: taken as plugged in, as on 4.4.
	if (ea->switch_name && hiby_sound_switch_get(ea->switch_name) == 0) {
		earpods_unplugged(ea);
		goto next;
	}

	earpods_mic_power(ea, true);
	// Ten polls in the centre button's window after plugging in: a plug
	// without a remote (its microphone ring grounded). Nothing more until
	// it is unplugged, as on 4.4.
	if (!ea->settle && !ea->ready)
		goto next;
	mv = ingenic_adc_aux_read_mv(ea->channel);
	if (mv < 0)
		goto next;
	if (ea->settle) {
		if (mv >= ea->keys[0].min && mv < ea->keys[0].max) {
			ea->settle--;
			ea->ready = false;
		} else {
			ea->settle = 0;
			ea->ready = true;
		}
	} else if (ea->ready) {
		for (i = 0; i < ea->nkeys; i++) {
			key = &ea->keys[i];
			if (mv >= key->min && mv < key->max) {
				key->process(key, ea->input, true);
				break;
			}
		}
		if (i == ea->nkeys)
			earpods_release_all(ea);
	}

next:
	queue_delayed_work(system_freezable_wq, &ea->work, msecs_to_jiffies(ea->poll_ms));
out:
	mutex_unlock(&ea->lock);
}

static ssize_t earpods_adc_sw_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(ea->enabled));
}

static ssize_t earpods_adc_sw_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);
	bool on = !strncmp(buf, "on", 2);

	mutex_lock(&ea->lock);
	ea->enabled = on;
	if (on) {
		mod_delayed_work(system_freezable_wq, &ea->work, EARPODS_START_DELAY);
	} else {
		cancel_delayed_work(&ea->work);
		earpods_mic_power(ea, false);
		earpods_release_all(ea);
	}
	mutex_unlock(&ea->lock);
	return count;
}
static DEVICE_ATTR_RW(earpods_adc_sw);

static struct attribute *earpods_adc_attrs[] = {
	&dev_attr_earpods_adc_sw.attr,
	NULL,
};

static const struct attribute_group earpods_adc_group = {
	.name = "earpods_adc",
	.attrs = earpods_adc_attrs,
};

static const struct attribute_group *earpods_adc_groups[] = {
	&earpods_adc_group,
	NULL,
};

// A time in polls, rounded to the nearest.
static int earpods_polls(u32 ms, u32 poll_ms)
{
	return (poll_ms / 2 + ms) / poll_ms;
}

static void earpods_adc_stop(void *data)
{
	struct earpods_adc *ea = data;

	mutex_lock(&ea->lock);
	ea->enabled = false;
	mutex_unlock(&ea->lock);
	cancel_delayed_work_sync(&ea->work);
	mutex_lock(&ea->lock);
	earpods_mic_power(ea, false);
	mutex_unlock(&ea->lock);
}

static int earpods_adc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	u32 hold = 500, repeat = 200, gap = 500, range[2];
	struct earpods_adc *ea;
	struct input_dev *input;
	struct earpods_key *key;
	int ret;

	ea = devm_kzalloc(dev, sizeof(*ea), GFP_KERNEL);
	if (!ea)
		return -ENOMEM;
	ea->dev = dev;
	mutex_init(&ea->lock);
	INIT_DELAYED_WORK(&ea->work, earpods_adc_work);

	if (device_property_read_u32(dev, "hiby,adc-channel", &ea->channel))
		return dev_err_probe(dev, -EINVAL, "no hiby,adc-channel\n");
	ea->poll_ms = 10;
	device_property_read_u32(dev, "poll-interval", &ea->poll_ms);
	device_property_read_u32(dev, "hiby,hold-ms", &hold);
	device_property_read_u32(dev, "hiby,repeat-ms", &repeat);
	device_property_read_u32(dev, "hiby,click-gap-ms", &gap);
	if (!ea->poll_ms || hold < ea->poll_ms || repeat < ea->poll_ms || gap < ea->poll_ms)
		return dev_err_probe(dev, -EINVAL, "times shorter than the poll interval\n");
	if (device_property_read_string(dev, "hiby,switch", &ea->switch_name))
		ea->switch_name = NULL;

	ret = ingenic_adc_aux_read_mv(ea->channel);
	if (ret == -EPROBE_DEFER || ret == -EINVAL)
		return dev_err_probe(dev, ret, "ADC channel %u not available\n", ea->channel);

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ea->input = input;
	input->name = "earpods_adc";
	input->phys = "earpods-adc/input0";
	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x0001;
	input->id.product = 0x0002;
	input->id.version = 0x0100;

	if (device_property_read_u32_array(dev, "hiby,play-pause-mv", range, 2) ||
	    range[1] < range[0])
		return dev_err_probe(dev, -EINVAL, "no hiby,play-pause-mv\n");
	key = &ea->keys[0];
	key->min = range[0];
	key->max = range[1];
	key->process = earpods_play_pause_key_process;
	key->hold_polls = earpods_polls(hold, ea->poll_ms);
	key->repeat_polls = earpods_polls(repeat, ea->poll_ms);
	key->reset_polls = earpods_polls(gap, ea->poll_ms);
	ea->nkeys = 1;
	input_set_capability(input, EV_KEY, KEY_NEXTSONG);
	input_set_capability(input, EV_KEY, KEY_PREVIOUSSONG);
	input_set_capability(input, EV_KEY, KEY_PLAYPAUSE);
	input_set_capability(input, EV_KEY, KEY_FASTFORWARD);
	input_set_capability(input, EV_KEY, KEY_REWIND);

	if (!device_property_read_u32_array(dev, "hiby,volume-up-mv", range, 2)) {
		key = &ea->keys[1];
		key->min = range[0];
		key->max = range[1];
		key->code = KEY_VOLUMEUP;
		key->process = earpods_volume_key_process;
		if (device_property_read_u32_array(dev, "hiby,volume-down-mv", range, 2))
			return dev_err_probe(dev, -EINVAL, "volume up without volume down\n");
		key = &ea->keys[2];
		key->min = range[0];
		key->max = range[1];
		key->code = KEY_VOLUMEDOWN;
		key->process = earpods_volume_key_process;
		ea->nkeys = 3;
		input_set_capability(input, EV_KEY, KEY_VOLUMEDOWN);
		input_set_capability(input, EV_KEY, KEY_VOLUMEUP);
	}

	ea->mic = devm_regulator_get_optional(dev, "mic");
	if (IS_ERR(ea->mic)) {
		ret = PTR_ERR(ea->mic);
		if (ret != -ENODEV)
			return dev_err_probe(dev, ret, "no mic supply\n");
		ea->mic = NULL;
	}
	ea->settle = EARPODS_SETTLE_POLLS;

	ret = devm_add_action_or_reset(dev, earpods_adc_stop, ea);
	if (ret)
		return ret;
	earpods_mic_power(ea, true);

	platform_set_drvdata(pdev, ea);
	return input_register_device(input);
}

static int earpods_adc_suspend(struct device *dev)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&ea->work);
	return 0;
}

static int earpods_adc_resume(struct device *dev)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);

	mutex_lock(&ea->lock);
	if (ea->enabled)
		mod_delayed_work(system_freezable_wq, &ea->work, EARPODS_START_DELAY);
	mutex_unlock(&ea->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(earpods_adc_pm_ops, earpods_adc_suspend, earpods_adc_resume);

static const struct of_device_id earpods_adc_of_match[] = {
	{ .compatible = "hiby,earpods-adc" },
	{ }
};
MODULE_DEVICE_TABLE(of, earpods_adc_of_match);

static struct platform_driver earpods_adc_driver = {
	.probe = earpods_adc_probe,
	.driver = {
		.name = "hiby-earpods-adc",
		.of_match_table = earpods_adc_of_match,
		.dev_groups = earpods_adc_groups,
		.pm = pm_sleep_ptr(&earpods_adc_pm_ops),
	},
};
module_platform_driver(earpods_adc_driver);

MODULE_DESCRIPTION("Headset remote buttons of the HiBy R1 and R3 Pro II");
MODULE_LICENSE("GPL");
