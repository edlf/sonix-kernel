// SPDX-License-Identifier: GPL-2.0
//
// hiby-headphone-remote -- the buttons of a wired headset remote (Apple EarPods
// style) on the HiBy R1 and R3 Pro II, read as a voltage on an SADC AUX
// channel and reported as the input device "earpods_adc": a port of the 4.4
// kernel's sa_earpods_adc, derived from sa_earpods_adc.c by Mattia D'Oronzo
// (hiby-custom-kernel, GPL-2.0).
//
//   compatible = "hiby,headphone-remote";
//   hiby,adc-channel = <2>;            the microphone line
//   hiby,switch = "headset";           hiby-sound-switch's switch that says a
//                                      headset is plugged in; none: always
//   mic-supply = <...>;                optional, the microphone bias
//   poll-interval = <10>;              ms, while a button is in use and for
//                                      2 s after; then 40 ms until the next
//                                      one. With no headset, or a plug
//                                      without a remote, 200 ms
//   hiby,play-pause-mv = <0 10>;       mV windows of the buttons,
//   hiby,volume-up-mv = <50 250>;      min <= mV < max; the volume buttons
//   hiby,volume-down-mv = <350 550>;   are optional
//   hiby,hold-ms = <500>;              click counting only: a held centre
//   hiby,repeat-ms = <200>;            button becomes a long press after
//   hiby,click-gap-ms = <500>;         this, repeating every this; clicks
//                                      end after this gap
//   hiby,raw-events = <1>;             the centre button's mode at probe
//   hiby,debounce-polls = <2>;         1-5
//   hiby,release-guard-ms = <50>;      0-500
//
// The centre button, raw_events 1 (the default): KEY_PLAYPAUSE 1 on the
// press, 0 on the release, as it happens. The player times clicks and holds
// itself, without the wait for "no further click".
// raw_events 0, the 4.4 driver's click counting: one, two or three clicks
// report KEY_PLAYPAUSE, KEY_NEXTSONG or KEY_PREVIOUSSONG; held from the first
// press or after one click it reports KEY_FASTFORWARD or KEY_REWIND,
// repeated, until released. The input device declares the keys of both
// modes. The volume buttons report KEY_VOLUMEUP and KEY_VOLUMEDOWN as pressed
// and released.
//
// A button, and its release, counts only once hiby,debounce-polls polls in a
// row agree; 1 is the 4.4 driver's behaviour.
//
// Letting go of the centre button, the voltage climbs back through the volume
// buttons' windows. Straight from the centre button, and for
// hiby,release-guard-ms after it, a volume window is no button: a slow climb
// otherwise reported a volume key between two clicks, which ended the
// player's click count.
//
// On the platform device, earpods_adc/:
//   earpods_adc_sw   polling runs while "on" (it reads 1 or 0)
//   raw_events       1 or 0, the centre button's mode; a switch releases
//                    whatever is held and starts the counting over
//   thresholds_mv    the buttons' windows, to calibrate a remote live: min max
//                    in mV for centre, volume up and volume down (centre alone
//                    without volume buttons), all in one write, ascending and
//                    not overlapping. -EBUSY while a button is in use or clicks
//                    are being counted. Not kept: the device tree's windows are
//                    back at the next probe
// Name the node earpods_adc for the 4.4 path,
// /sys/devices/platform/earpods_adc/earpods_adc/. After a headset is plugged
// in, readings in the centre button's window are ignored for up to ten polls.
// As on 4.4 the microphone bias is on from probe, and off while polling finds
// no headset or polling is switched off. Unlike there it is also off for a plug
// without a remote, whose microphone ring is grounded. Unplug, switch off,
// suspend and unbind release whatever is held, so no key stays down.

#include <linux/device.h>
#include <linux/input.h>
#include <linux/kstrtox.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "hiby-sound-switch.h"

#include <mfd/ingenic-adc-aux.h>

#define EARPODS_SETTLE_POLLS	10
// Between polls with nothing to read, only the switch to watch. The switch
// itself needs three of its polls (200 ms) to change state, so an unplug and
// a plug-in are both still seen.
#define EARPODS_IDLE_POLL_MS	200
// A remote with no button in use. The first poll that finds one goes back to
// poll-interval, which debounces and times it: a first press is reported up to
// this much later, and one shorter than this can be missed (a click is some
// 80 ms or more). The clicks that follow are read at poll-interval.
#define EARPODS_QUIET_POLL_MS	40
#define EARPODS_QUIET_AFTER_MS	2000
#define EARPODS_START_DELAY	msecs_to_jiffies(500)	// from "on" or resume to the first poll
#define EARPODS_DEBOUNCE_MAX	5
#define EARPODS_GUARD_MAX_MS	500

struct earpods_adc;
struct earpods_key;

typedef void (*earpods_process_t)(struct earpods_adc *ea, struct earpods_key *key, bool pressed);

struct earpods_key {
	u32 min, max;			// mV
	bool last;			// reported as pressed
	int code;			// volume: the key; centre: the long press being reported
	// click counting (centre button, raw_events 0)
	int hold_polls;			// polls until a long press
	int repeat_polls;		// polls between long-press repeats
	int reset_polls;		// polls of silence that end the clicks
	int presses;
	int releases;
	int held;			// polls held
	int repeat;
	int idle;			// polls since the last release
	bool holding;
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
	struct mutex lock;		// everything below, and mic_on
	bool enabled;
	bool ready;			// plugged in and settled
	bool raw;			// centre button as press/release
	u32 debounce;			// polls in a row a button must be seen
	int settle;			// polls left to ignore the centre button
	int nkeys;
	struct earpods_key keys[3];
	int cand;			// window seen at the last poll, -1: none
	u32 cand_polls;			// for how many polls in a row
	int active;			// the debounced one, -1: none
	int guard_polls;		// hiby,release-guard-ms in polls
	int guard;			// polls left in which a volume window is no button
	int quiet_after;		// EARPODS_QUIET_AFTER_MS in polls
	int busy;			// polls left at poll_ms, nothing in use since
};

static void earpods_report(struct input_dev *input, int code, int value)
{
	input_report_key(input, code, value);
	input_sync(input);
}

static void earpods_volume_key_process(struct earpods_adc *ea, struct earpods_key *key,
				       bool pressed)
{
	if (pressed != key->last)
		earpods_report(ea->input, key->code, pressed);
	key->last = pressed;
}

static void earpods_play_pause_key_process(struct earpods_adc *ea, struct earpods_key *key,
					   bool pressed)
{
	struct input_dev *input = ea->input;
	int code;

	if (ea->raw) {
		if (pressed != key->last)
			earpods_report(input, KEY_PLAYPAUSE, pressed);
		key->last = pressed;
		return;
	}

	if (pressed) {
		if (!key->last) {
			key->presses++;
			key->held = 0;
		}
		key->held++;
		key->idle = 0;
		if (key->holding) {
			if (key->code && ++key->repeat >= key->repeat_polls) {
				key->repeat = 0;
				earpods_report(input, key->code, 1);
			}
		} else if (key->held >= key->hold_polls) {
			// Held from the first press, or after one click; a hold
			// after more clicks means nothing.
			key->holding = true;
			key->repeat = 0;
			key->code = key->presses == 1 ? KEY_FASTFORWARD :
				    key->presses == 2 ? KEY_REWIND : 0;
			if (key->code)
				earpods_report(input, key->code, 1);
		}
	} else if (key->last) {
		if (key->holding) {
			if (key->code)
				earpods_report(input, key->code, 0);
			key->holding = false;
			key->code = 0;
			key->presses = 0;
			key->releases = 0;
		} else {
			key->releases++;
		}
		key->idle = 0;
	} else if (key->releases && ++key->idle >= key->reset_polls) {
		code = key->releases == 1 ? KEY_PLAYPAUSE :
		       key->releases == 2 ? KEY_NEXTSONG : KEY_PREVIOUSSONG;
		earpods_report(input, code, 1);
		earpods_report(input, code, 0);
		key->presses = 0;
		key->releases = 0;
		key->idle = 0;
	}
	key->last = pressed;
}

// Everything let go, clicks dropped: unplugged, switched off, a mode switch,
// suspend, unload.
static void earpods_release_all(struct earpods_adc *ea)
{
	struct earpods_key *key;
	int i;

	for (i = 0; i < ea->nkeys; i++) {
		key = &ea->keys[i];
		if (i == 0) {
			if (key->holding && key->code)
				earpods_report(ea->input, key->code, 0);
			else if (ea->raw && key->last)
				earpods_report(ea->input, KEY_PLAYPAUSE, 0);
			key->code = 0;
		} else if (key->last) {
			earpods_report(ea->input, key->code, 0);
		}
		key->last = false;
		key->presses = 0;
		key->releases = 0;
		key->held = 0;
		key->idle = 0;
		key->holding = false;
	}
	ea->cand = -1;
	ea->cand_polls = 0;
	ea->active = -1;
	ea->guard = 0;
}

static int earpods_window(struct earpods_adc *ea, int mv)
{
	int i;

	for (i = 0; i < ea->nkeys; i++)
		if (mv >= ea->keys[i].min && mv < ea->keys[i].max)
			return i;
	return -1;
}

// A button, and its release, counts only once ea->debounce polls in a row
// agree: a spike shorter than a poll is never a button.
static void earpods_scan(struct earpods_adc *ea, int mv)
{
	int idx = earpods_window(ea, mv);
	int prev = ea->active;
	int i;

	if (idx > 0 && (ea->active == 0 || ea->guard > 0))
		idx = -1;
	if (ea->guard > 0)
		ea->guard--;

	if (idx == ea->cand) {
		if (ea->cand_polls < ea->debounce)
			ea->cand_polls++;
	} else {
		ea->cand = idx;
		ea->cand_polls = 1;
	}
	if (ea->cand_polls >= ea->debounce)
		ea->active = ea->cand;
	if (prev == 0 && ea->active != 0)
		ea->guard = ea->guard_polls;

	// Press and release only happen on a change. The click counting also
	// times what is between them: holds, repeats and the gap after a click.
	if (ea->raw && ea->active == prev)
		return;
	for (i = 0; i < ea->nkeys; i++)
		ea->keys[i].process(ea, &ea->keys[i], ea->active == i);
}

// Nothing pressed, being debounced, guarded or counted: no poll until the next
// press would do anything.
static bool earpods_quiet(struct earpods_adc *ea)
{
	return ea->cand < 0 && ea->active < 0 && !ea->guard && !ea->keys[0].presses &&
	       !ea->keys[0].releases && !ea->keys[0].holding;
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

// Unplugged or switched off: keys up, bias off, the next plug-in settles.
static void earpods_unplugged(struct earpods_adc *ea)
{
	earpods_release_all(ea);
	earpods_mic_power(ea, false);
	ea->settle = EARPODS_SETTLE_POLLS;
	ea->ready = false;
}

static void earpods_adc_work(struct work_struct *work)
{
	struct earpods_adc *ea = container_of(work, struct earpods_adc, work.work);
	u32 delay_ms = ea->poll_ms;
	int mv;

	mutex_lock(&ea->lock);
	if (!ea->enabled)
		goto out;

	// No switch driver answers: taken as plugged in, as on 4.4.
	if (ea->switch_name && hiby_sound_switch_get(ea->switch_name) == 0) {
		earpods_unplugged(ea);
		delay_ms = max_t(u32, delay_ms, EARPODS_IDLE_POLL_MS);
		goto next;
	}

	// Ten polls in the centre button's window after plugging in: a plug
	// without a remote (its microphone ring grounded). Nothing more until
	// it is unplugged, as on 4.4, and no bias into the grounded ring.
	if (!ea->settle && !ea->ready) {
		earpods_mic_power(ea, false);
		delay_ms = max_t(u32, delay_ms, EARPODS_IDLE_POLL_MS);
		goto next;
	}
	earpods_mic_power(ea, true);
	mv = ingenic_adc_aux_read_mv(ea->channel);
	if (mv < 0)
		goto next;
	if (ea->settle) {
		// Plugging in passes through the centre button's window.
		if (mv >= ea->keys[0].min && mv < ea->keys[0].max) {
			ea->settle--;
			ea->ready = false;
		} else {
			ea->settle = 0;
			ea->ready = true;
			ea->busy = ea->quiet_after;
		}
	} else if (ea->ready) {
		earpods_scan(ea, mv);
		if (!earpods_quiet(ea))
			ea->busy = ea->quiet_after;
		else if (ea->busy > 0)
			ea->busy--;
		else
			delay_ms = max_t(u32, delay_ms, EARPODS_QUIET_POLL_MS);
	}

next:
	queue_delayed_work(system_freezable_wq, &ea->work, msecs_to_jiffies(delay_ms));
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
	if (on && !ea->enabled) {
		mod_delayed_work(system_freezable_wq, &ea->work, EARPODS_START_DELAY);
	} else if (!on) {
		// The work finds enabled false if it is already waiting for the lock.
		cancel_delayed_work(&ea->work);
		earpods_unplugged(ea);
	}
	ea->enabled = on;
	mutex_unlock(&ea->lock);
	return count;
}
static DEVICE_ATTR_RW(earpods_adc_sw);

static ssize_t raw_events_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(ea->raw));
}

static ssize_t raw_events_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);
	bool raw;
	int ret;

	ret = kstrtobool(buf, &raw);
	if (ret)
		return ret;
	mutex_lock(&ea->lock);
	if (raw != ea->raw) {
		// Up in the mode it went down in, then count afresh.
		earpods_release_all(ea);
		ea->raw = raw;
	}
	mutex_unlock(&ea->lock);
	return count;
}
static DEVICE_ATTR_RW(raw_events);

static ssize_t thresholds_mv_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);
	int i, len = 0;

	mutex_lock(&ea->lock);
	for (i = 0; i < ea->nkeys; i++)
		len += sysfs_emit_at(buf, len, "%u %u%c", ea->keys[i].min, ea->keys[i].max,
				     i + 1 == ea->nkeys ? '\n' : ' ');
	mutex_unlock(&ea->lock);
	return len;
}

static ssize_t thresholds_mv_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct earpods_adc *ea = dev_get_drvdata(dev);
	u16 limits[2 * ARRAY_SIZE(ea->keys)];
	char input[64], *cursor = input, *word;
	int i, n = 0;

	if (count >= sizeof(input) || memchr(buf, '\0', count))
		return -EINVAL;
	memcpy(input, buf, count);
	input[count] = '\0';
	while ((word = strsep(&cursor, " \t\r\n"))) {
		if (!*word)
			continue;
		if (n >= 2 * ea->nkeys || kstrtou16(word, 10, &limits[n]))
			return -EINVAL;
		n++;
	}
	if (n != 2 * ea->nkeys)
		return -EINVAL;
	for (i = 0; i < n; i += 2)
		if (limits[i] >= limits[i + 1] || (i && limits[i] < limits[i - 1]))
			return -EINVAL;

	mutex_lock(&ea->lock);
	// Never turn a held button into another one, or drop pending clicks.
	if (ea->active >= 0 || ea->cand >= 0 || ea->keys[0].presses) {
		mutex_unlock(&ea->lock);
		return -EBUSY;
	}
	for (i = 0; i < ea->nkeys; i++) {
		ea->keys[i].min = limits[2 * i];
		ea->keys[i].max = limits[2 * i + 1];
	}
	mutex_unlock(&ea->lock);
	return count;
}
static DEVICE_ATTR_RW(thresholds_mv);

static struct attribute *earpods_adc_attrs[] = {
	&dev_attr_earpods_adc_sw.attr,
	&dev_attr_raw_events.attr,
	&dev_attr_thresholds_mv.attr,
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
	earpods_unplugged(ea);
	mutex_unlock(&ea->lock);
}

static int earpods_adc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	u32 hold = 500, repeat = 200, gap = 500, raw = 1, guard = 50, range[2];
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
	device_property_read_u32(dev, "hiby,raw-events", &raw);
	ea->raw = raw;
	ea->debounce = 2;
	device_property_read_u32(dev, "hiby,debounce-polls", &ea->debounce);
	ea->debounce = clamp_val(ea->debounce, 1, EARPODS_DEBOUNCE_MAX);
	device_property_read_u32(dev, "hiby,release-guard-ms", &guard);
	ea->guard_polls = earpods_polls(min_t(u32, guard, EARPODS_GUARD_MAX_MS), ea->poll_ms);
	ea->quiet_after = earpods_polls(EARPODS_QUIET_AFTER_MS, ea->poll_ms);
	ea->cand = -1;
	ea->active = -1;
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
	mutex_lock(&ea->lock);
	earpods_release_all(ea);
	mutex_unlock(&ea->lock);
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
	{ .compatible = "hiby,headphone-remote" },
	{ }
};
MODULE_DEVICE_TABLE(of, earpods_adc_of_match);

static struct platform_driver earpods_adc_driver = {
	.probe = earpods_adc_probe,
	.driver = {
		.name = "hiby-headphone-remote",
		.of_match_table = earpods_adc_of_match,
		.dev_groups = earpods_adc_groups,
		.pm = pm_sleep_ptr(&earpods_adc_pm_ops),
	},
};
module_platform_driver(earpods_adc_driver);

MODULE_DESCRIPTION("HiBy headphone remote: headset buttons of the R1 and R3 Pro II");
MODULE_AUTHOR("Mattia D'Oronzo <doronzomattia26@icloud.com>");
MODULE_LICENSE("GPL");
