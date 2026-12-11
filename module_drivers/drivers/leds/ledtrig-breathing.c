// SPDX-License-Identifier: GPL-2.0
//
// LED "breathing" trigger, ported from the 4.4 kernel's ledtrig-breathing.c.
//
// Fades the LED up and down in 32 steps, breaths_per_min times a minute (15
// by default), with an "invert" attribute. The trigger the vendor firmware
// and the player use for the R1's red charging LED: same name, same
// attributes and same curve. The LED goes dark on a panic, and the trigger is
// dropped on reboot so the LED is left off.
//
// Built on ledtrig-heartbeat.c, Copyright (C) 2006 Atsushi Nemoto.

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/panic_notifier.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/timer.h>

#define BREATHING_STEPS		32
#define BREATHING_DEFAULT_BPM	15

static int panic_breathing;

struct breathing_trig_data {
	struct led_classdev *led_cdev;
	unsigned int phase;
	unsigned int breaths_per_min;
	unsigned int invert;
	struct timer_list timer;
};

// One breath, in percent of max_brightness: a linear ramp up and down.
static const unsigned int breathing_table[BREATHING_STEPS] = {
	0, 6, 13, 20, 26, 33, 40, 46, 53, 60, 66, 73, 80, 86, 93, 100,
	93, 86, 80, 73, 66, 60, 53, 46, 40, 33, 26, 20, 13, 6, 0, 0,
};

static void led_breathing_function(struct timer_list *t)
{
	struct breathing_trig_data *data = timer_container_of(data, t, timer);
	struct led_classdev *led_cdev = data->led_cdev;
	unsigned int bpm = READ_ONCE(data->breaths_per_min);
	unsigned long brightness, delay_ms;

	if (unlikely(panic_breathing)) {
		led_set_brightness(led_cdev, LED_OFF);
		return;
	}

	if (data->phase >= BREATHING_STEPS)
		data->phase = 0;

	brightness = breathing_table[data->phase] * led_cdev->max_brightness / 100;
	if (READ_ONCE(data->invert))
		brightness = led_cdev->max_brightness - brightness;
	data->phase++;

	// A minute split into breaths_per_min breaths of 32 steps each.
	delay_ms = bpm ? 60000 / BREATHING_STEPS / bpm : 0;
	if (!delay_ms)
		delay_ms = 100;

	led_set_brightness(led_cdev, brightness);
	mod_timer(&data->timer, jiffies + msecs_to_jiffies(delay_ms));
}

static ssize_t invert_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct breathing_trig_data *data = led_trigger_get_drvdata(dev);

	return sprintf(buf, "%u\n", data->invert);
}

static ssize_t invert_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t size)
{
	struct breathing_trig_data *data = led_trigger_get_drvdata(dev);
	unsigned long state;
	int ret;

	ret = kstrtoul(buf, 0, &state);
	if (ret)
		return ret;
	WRITE_ONCE(data->invert, !!state);
	return size;
}
static DEVICE_ATTR_RW(invert);

static ssize_t breaths_per_min_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct breathing_trig_data *data = led_trigger_get_drvdata(dev);

	return sprintf(buf, "%u\n", data->breaths_per_min);
}

static ssize_t breaths_per_min_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t size)
{
	struct breathing_trig_data *data = led_trigger_get_drvdata(dev);
	unsigned long bpm;
	int ret;

	ret = kstrtoul(buf, 0, &bpm);
	if (ret)
		return ret;
	if (bpm > UINT_MAX)
		return -EINVAL;
	WRITE_ONCE(data->breaths_per_min, bpm);
	return size;
}
static DEVICE_ATTR_RW(breaths_per_min);

static struct attribute *breathing_trig_attrs[] = {
	&dev_attr_invert.attr,
	&dev_attr_breaths_per_min.attr,
	NULL
};
ATTRIBUTE_GROUPS(breathing_trig);

static int breathing_trig_activate(struct led_classdev *led_cdev)
{
	struct breathing_trig_data *data;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->led_cdev = led_cdev;
	data->breaths_per_min = BREATHING_DEFAULT_BPM;
	led_set_trigger_data(led_cdev, data);
	timer_setup(&data->timer, led_breathing_function, 0);
	led_breathing_function(&data->timer);
	return 0;
}

static void breathing_trig_deactivate(struct led_classdev *led_cdev)
{
	struct breathing_trig_data *data = led_get_trigger_data(led_cdev);

	timer_shutdown_sync(&data->timer);
	kfree(data);
}

static struct led_trigger breathing_led_trigger = {
	.name = "breathing",
	.activate = breathing_trig_activate,
	.deactivate = breathing_trig_deactivate,
	.groups = breathing_trig_groups,
};

static int breathing_reboot_notifier(struct notifier_block *nb, unsigned long code, void *unused)
{
	led_trigger_unregister(&breathing_led_trigger);
	return NOTIFY_DONE;
}

static int breathing_panic_notifier(struct notifier_block *nb, unsigned long code, void *unused)
{
	panic_breathing = 1;
	return NOTIFY_DONE;
}

static struct notifier_block breathing_reboot_nb = {
	.notifier_call = breathing_reboot_notifier,
};

static struct notifier_block breathing_panic_nb = {
	.notifier_call = breathing_panic_notifier,
};

static int __init breathing_trig_init(void)
{
	int ret = led_trigger_register(&breathing_led_trigger);

	if (!ret) {
		atomic_notifier_chain_register(&panic_notifier_list, &breathing_panic_nb);
		register_reboot_notifier(&breathing_reboot_nb);
	}
	return ret;
}

static void __exit breathing_trig_exit(void)
{
	unregister_reboot_notifier(&breathing_reboot_nb);
	atomic_notifier_chain_unregister(&panic_notifier_list, &breathing_panic_nb);
	led_trigger_unregister(&breathing_led_trigger);
}

module_init(breathing_trig_init);
module_exit(breathing_trig_exit);

MODULE_DESCRIPTION("Breathing LED trigger");
MODULE_LICENSE("GPL");
