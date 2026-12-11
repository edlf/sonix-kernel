// SPDX-License-Identifier: GPL-2.0
//
// hiby-sound-switch -- what is plugged into the outputs of the HiBy R1 and R3
// Pro II, as the Android-style switch class of the 4.4 kernel's
// sa_sound_switch, which the players read:
//
//   /sys/class/switch/NAME/state   1 plugged, 0 not
//   /sys/class/switch/NAME/name    NAME
//   a change uevent with SWITCH_NAME and SWITCH_STATE
//
//   compatible = "hiby,sound-switch";
//   poll-interval = <200>;            ms
//   one child node per output, its name the switch's (or label = "..."):
//     gpios = <...>;                  plugged while the pin is active, or
//     hiby,adc-channel = <1>;         an SADC AUX channel, plugged while
//     hiby,plugged-mv = <min max>;    min <= mV < max
//
// A state is reported once it has been read three polls in a row.
//
// On the platform device, as on 4.4 (name the node sa_sound_switch for the
// same path, /sys/devices/platform/sa_sound_switch):
//   enable       "on" polls, anything else stops; reads 1 or 0
//   switch_on    write a switch's name: report it plugged
//   switch_off   write a switch's name: report it unplugged
//
// hiby_sound_switch_get() gives another driver (hiby-earpods-adc) a state.

#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "hiby-sound-switch.h"

int ingenic_adc_aux_read_mv(unsigned int channel);

#define SWITCH_DEBOUNCE_READS	3

struct hiby_switch {
	struct device dev;		// in /sys/class/switch
	const char *name;
	struct gpio_desc *gpio;		// or an ADC channel:
	u32 channel;
	u32 min_mv, max_mv;
	int state;			// as reported
	int reads;			// reads in a row that differ from it
};

struct hiby_sound_switch {
	struct device *dev;
	struct delayed_work work;
	unsigned long interval;		// jiffies
	bool enabled;
	unsigned int count;
	struct hiby_switch *sw[];
};

// The one instance, for hiby_sound_switch_get().
static struct hiby_sound_switch *the_switch;
static DEFINE_MUTEX(the_switch_lock);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hiby_switch *sw = container_of(dev, struct hiby_switch, dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(sw->state));
}
static DEVICE_ATTR_RO(state);

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hiby_switch *sw = container_of(dev, struct hiby_switch, dev);

	return sysfs_emit(buf, "%s\n", sw->name);
}
static DEVICE_ATTR_RO(name);

static struct attribute *switch_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_name.attr,
	NULL,
};
ATTRIBUTE_GROUPS(switch);

static const struct class switch_class = {
	.name = "switch",
	.dev_groups = switch_groups,
};

static void hiby_switch_set(struct hiby_switch *sw, int state)
{
	char name_env[64], state_env[32];
	char *envp[] = { name_env, state_env, NULL };

	sw->reads = 0;
	if (sw->state == state)
		return;
	WRITE_ONCE(sw->state, state);
	snprintf(name_env, sizeof(name_env), "SWITCH_NAME=%s", sw->name);
	snprintf(state_env, sizeof(state_env), "SWITCH_STATE=%d", state);
	sysfs_notify(&sw->dev.kobj, NULL, "state");
	kobject_uevent_env(&sw->dev.kobj, KOBJ_CHANGE, envp);
}

int hiby_sound_switch_get(const char *name)
{
	unsigned int i;
	int state = 0;

	mutex_lock(&the_switch_lock);
	if (!the_switch) {
		state = -ENODEV;
		goto out;
	}
	for (i = 0; i < the_switch->count; i++)
		if (!strcmp(the_switch->sw[i]->name, name))
			state = READ_ONCE(the_switch->sw[i]->state);
out:
	mutex_unlock(&the_switch_lock);
	return state;
}
EXPORT_SYMBOL_GPL(hiby_sound_switch_get);

static void hiby_sound_switch_work(struct work_struct *work)
{
	struct hiby_sound_switch *ss = container_of(work, struct hiby_sound_switch, work.work);
	struct hiby_switch *sw;
	unsigned int i;
	int state, mv;

	for (i = 0; i < ss->count; i++) {
		sw = ss->sw[i];
		if (sw->gpio) {
			state = gpiod_get_value_cansleep(sw->gpio);
			if (state < 0)
				continue;
		} else {
			mv = ingenic_adc_aux_read_mv(sw->channel);
			if (mv < 0)
				continue;
			state = mv >= sw->min_mv && mv < sw->max_mv;
		}
		if (state == sw->state)
			sw->reads = 0;
		else if (++sw->reads >= SWITCH_DEBOUNCE_READS)
			hiby_switch_set(sw, state);
	}

	if (READ_ONCE(ss->enabled))
		queue_delayed_work(system_freezable_wq, &ss->work, ss->interval);
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hiby_sound_switch *ss = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(ss->enabled));
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct hiby_sound_switch *ss = dev_get_drvdata(dev);
	bool on = !strncmp(buf, "on", 2);

	WRITE_ONCE(ss->enabled, on);
	if (on)
		mod_delayed_work(system_freezable_wq, &ss->work, ss->interval);
	return count;
}
static DEVICE_ATTR_RW(enable);

static void hiby_sound_switch_force(struct device *dev, const char *buf, int state)
{
	struct hiby_sound_switch *ss = dev_get_drvdata(dev);
	unsigned int i;

	for (i = 0; i < ss->count; i++)
		if (!strncmp(ss->sw[i]->name, buf, strlen(ss->sw[i]->name)))
			hiby_switch_set(ss->sw[i], state);
}

static ssize_t switch_on_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	hiby_sound_switch_force(dev, buf, 1);
	return count;
}
static DEVICE_ATTR_WO(switch_on);

static ssize_t switch_off_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	hiby_sound_switch_force(dev, buf, 0);
	return count;
}
static DEVICE_ATTR_WO(switch_off);

static struct attribute *hiby_sound_switch_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_switch_on.attr,
	&dev_attr_switch_off.attr,
	NULL,
};
ATTRIBUTE_GROUPS(hiby_sound_switch);

static void hiby_switch_release(struct device *dev)
{
	kfree(container_of(dev, struct hiby_switch, dev));
}

static void hiby_switch_unregister(void *data)
{
	device_unregister(data);
}

static void hiby_sound_switch_stop(void *data)
{
	struct hiby_sound_switch *ss = data;

	mutex_lock(&the_switch_lock);
	if (the_switch == ss)
		the_switch = NULL;
	mutex_unlock(&the_switch_lock);
	WRITE_ONCE(ss->enabled, false);
	cancel_delayed_work_sync(&ss->work);
}

static int hiby_sound_switch_add(struct hiby_sound_switch *ss, struct fwnode_handle *child)
{
	struct device *dev = ss->dev;
	struct hiby_switch *sw;
	u32 range[2];
	int ret;

	sw = kzalloc(sizeof(*sw), GFP_KERNEL);
	if (!sw)
		return -ENOMEM;
	if (fwnode_property_read_string(child, "label", &sw->name))
		sw->name = fwnode_get_name(child);

	sw->gpio = devm_fwnode_gpiod_get(dev, child, NULL, GPIOD_IN, sw->name);
	if (IS_ERR(sw->gpio)) {
		ret = PTR_ERR(sw->gpio);
		sw->gpio = NULL;
		if (ret != -ENOENT)
			goto free;
		if (fwnode_property_read_u32(child, "hiby,adc-channel", &sw->channel) ||
		    fwnode_property_read_u32_array(child, "hiby,plugged-mv", range, 2)) {
			ret = dev_err_probe(dev, -EINVAL, "%s: no gpios, or ADC channel and range\n",
					    sw->name);
			goto free;
		}
		sw->min_mv = range[0];
		sw->max_mv = range[1];
		// The channel has to be there to poll it.
		ret = ingenic_adc_aux_read_mv(sw->channel);
		if (ret == -EPROBE_DEFER || ret == -EINVAL) {
			ret = dev_err_probe(dev, ret, "%s: ADC channel %u not available\n",
					    sw->name, sw->channel);
			goto free;
		}
	}

	sw->dev.class = &switch_class;
	sw->dev.parent = dev;
	sw->dev.release = hiby_switch_release;
	dev_set_name(&sw->dev, "%s", sw->name);
	ret = device_register(&sw->dev);
	if (ret) {
		put_device(&sw->dev);
		return ret;
	}
	ss->sw[ss->count++] = sw;
	return devm_add_action_or_reset(dev, hiby_switch_unregister, &sw->dev);
free:
	kfree(sw);
	return ret;
}

static int hiby_sound_switch_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hiby_sound_switch *ss;
	struct fwnode_handle *child;
	unsigned int n;
	u32 interval = 200;
	int ret;

	n = device_get_child_node_count(dev);
	if (!n)
		return dev_err_probe(dev, -EINVAL, "no outputs\n");
	ss = devm_kzalloc(dev, struct_size(ss, sw, n), GFP_KERNEL);
	if (!ss)
		return -ENOMEM;
	ss->dev = dev;
	INIT_DELAYED_WORK(&ss->work, hiby_sound_switch_work);
	device_property_read_u32(dev, "poll-interval", &interval);
	ss->interval = msecs_to_jiffies(interval);
	platform_set_drvdata(pdev, ss);

	device_for_each_child_node(dev, child) {
		ret = hiby_sound_switch_add(ss, child);
		if (ret) {
			fwnode_handle_put(child);
			return ret;
		}
	}

	// Runs before the switches are unregistered.
	ret = devm_add_action_or_reset(dev, hiby_sound_switch_stop, ss);
	if (ret)
		return ret;

	mutex_lock(&the_switch_lock);
	if (the_switch) {
		mutex_unlock(&the_switch_lock);
		return dev_err_probe(dev, -EBUSY, "one instance only\n");
	}
	the_switch = ss;
	mutex_unlock(&the_switch_lock);

	ss->enabled = true;
	queue_delayed_work(system_freezable_wq, &ss->work, ss->interval);
	return 0;
}

static const struct of_device_id hiby_sound_switch_of_match[] = {
	{ .compatible = "hiby,sound-switch" },
	{ }
};
MODULE_DEVICE_TABLE(of, hiby_sound_switch_of_match);

static struct platform_driver hiby_sound_switch_driver = {
	.probe = hiby_sound_switch_probe,
	.driver = {
		.name = "hiby-sound-switch",
		.of_match_table = hiby_sound_switch_of_match,
		.dev_groups = hiby_sound_switch_groups,
	},
};

static int __init hiby_sound_switch_init(void)
{
	int ret;

	ret = class_register(&switch_class);
	if (ret)
		return ret;
	ret = platform_driver_register(&hiby_sound_switch_driver);
	if (ret)
		class_unregister(&switch_class);
	return ret;
}
module_init(hiby_sound_switch_init);

static void __exit hiby_sound_switch_exit(void)
{
	platform_driver_unregister(&hiby_sound_switch_driver);
	class_unregister(&switch_class);
}
module_exit(hiby_sound_switch_exit);

MODULE_DESCRIPTION("Output detection of the HiBy R1 and R3 Pro II");
MODULE_LICENSE("GPL");
