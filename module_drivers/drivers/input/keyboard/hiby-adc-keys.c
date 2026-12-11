// SPDX-License-Identifier: GPL-2.0
//
// hiby-adc-keys -- the keys of the HiBy R1 and R3 Pro II on a resistor
// ladder, read as a voltage on an SADC AUX channel and reported as the input
// device "jz adc keyboard", as by the 4.4 kernel's keyboard_adc and
// keyboard_adc_multifunc modules.
//
//   compatible = "hiby,adc-keys";
//   hiby,adc-channel = <0>;          SADC AUX channel of the ladder
//   poll-interval = <100>;           ms
//   hiby,deviation-mv = <100>;       a key matches within this many mV
//
//   one child node per key:
//     linux,code = <...>;
//     hiby,voltage-mv = <...>;
//     hiby,double-click-code = <...>; optional: a second code for the
//                                    double press of a multi-function key
//     hiby,multi-function;           optional: the key starts as one
//
// A plain key reports a press when it is pressed and a release when it is let
// go. A multi-function key reports nothing at once: a second press within ten
// poll intervals reports its double-click code, otherwise a timer reports its
// code, each as a press and a release.
//
// key_config (0644), on the platform device, as on 4.4:
//   read   "key N: enable=E code=C reuse_code=R" for every key
//   write  "<key> <enable> <swap>": enable or disable multi-function on key N
//          (from 0); a swap that differs from the last one written exchanges
//          that key's code and double-click code

#include <linux/device.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>
#include <linux/timer.h>

int ingenic_adc_aux_read_mv(unsigned int channel);

struct hiby_adc_key {
	u32 code;
	u32 reuse_code;		// 0: none
	bool multifunc;
	u32 mv;
};

struct hiby_adc_keys {
	struct device *dev;
	struct input_dev *input;
	u32 channel;
	u32 deviation;
	u32 interval;		// ms
	struct hiby_adc_key *keys;
	unsigned int nkeys;
	bool swapped;		// the swap flag last written to key_config

	spinlock_t lock;	// the keys and the click state
	struct timer_list timer;
	bool click_pending;
	int click_key;

	int last;		// index of the key down at the last poll, -1 for none
	bool skip;		// the poll after a double press reads as no key
};

// The index of the key whose window holds mv, -1 for none.
static int hiby_adc_key_index(struct hiby_adc_keys *kbd, int mv)
{
	unsigned int i;

	for (i = 0; i < kbd->nkeys; i++)
		if ((int)kbd->keys[i].mv - (int)kbd->deviation < mv &&
		    mv < (int)kbd->keys[i].mv + (int)kbd->deviation)
			return i;
	return -1;
}

static void hiby_adc_key_click(struct input_dev *input, unsigned int code)
{
	input_report_key(input, code, 1);
	input_sync(input);
	input_report_key(input, code, 0);
	input_sync(input);
}

// A single press of a multi-function key.
static void hiby_adc_keys_timer(struct timer_list *t)
{
	struct hiby_adc_keys *kbd = timer_container_of(kbd, t, timer);
	unsigned long flags;

	spin_lock_irqsave(&kbd->lock, flags);
	if (kbd->click_pending) {
		hiby_adc_key_click(kbd->input, kbd->keys[kbd->click_key].code);
		kbd->click_pending = false;
	}
	spin_unlock_irqrestore(&kbd->lock, flags);
}

static void hiby_adc_keys_poll(struct input_dev *input)
{
	struct hiby_adc_keys *kbd = input_get_drvdata(input);
	struct hiby_adc_key *key;
	unsigned long flags;
	int idx, mv;

	mv = ingenic_adc_aux_read_mv(kbd->channel);
	if (mv < 0)
		return;
	idx = hiby_adc_key_index(kbd, mv);
	if (kbd->skip) {
		kbd->skip = false;
		idx = -1;
	}
	if (idx == kbd->last)
		return;

	spin_lock_irqsave(&kbd->lock, flags);
	if (idx >= 0 && kbd->click_pending && idx == kbd->click_key) {
		// The second press of a multi-function key.
		timer_delete(&kbd->timer);
		kbd->click_pending = false;
		if (kbd->keys[idx].reuse_code)
			hiby_adc_key_click(input, kbd->keys[idx].reuse_code);
		kbd->skip = true;
		idx = -1;
	}
	if (kbd->last >= 0 && !kbd->keys[kbd->last].multifunc) {
		input_report_key(input, kbd->keys[kbd->last].code, 0);
		input_sync(input);
	}
	if (idx >= 0) {
		key = &kbd->keys[idx];
		if (!key->multifunc) {
			input_report_key(input, key->code, 1);
			input_sync(input);
		} else if (!kbd->click_pending) {
			kbd->click_pending = true;
			kbd->click_key = idx;
			mod_timer(&kbd->timer, jiffies + msecs_to_jiffies(kbd->interval * 10));
		}
	}
	kbd->last = idx;
	spin_unlock_irqrestore(&kbd->lock, flags);
}

static void hiby_adc_keys_close(struct input_dev *input)
{
	struct hiby_adc_keys *kbd = input_get_drvdata(input);

	timer_delete_sync(&kbd->timer);
	kbd->click_pending = false;
	if (kbd->last >= 0 && !kbd->keys[kbd->last].multifunc) {
		input_report_key(input, kbd->keys[kbd->last].code, 0);
		input_sync(input);
	}
	kbd->last = -1;
	kbd->skip = false;
}

static ssize_t key_config_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hiby_adc_keys *kbd = dev_get_drvdata(dev);
	unsigned long flags;
	unsigned int i;
	ssize_t len = 0;

	spin_lock_irqsave(&kbd->lock, flags);
	for (i = 0; i < kbd->nkeys; i++)
		len += sysfs_emit_at(buf, len, "key %u: enable=%d code=%u reuse_code=%u\n", i,
				     kbd->keys[i].multifunc, kbd->keys[i].code,
				     kbd->keys[i].reuse_code);
	spin_unlock_irqrestore(&kbd->lock, flags);
	return len;
}

static ssize_t key_config_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct hiby_adc_keys *kbd = dev_get_drvdata(dev);
	unsigned int key, enable, swap;
	struct hiby_adc_key *k;
	unsigned long flags;

	if (sscanf(buf, "%u %u %u", &key, &enable, &swap) != 3 || key >= kbd->nkeys)
		return -EINVAL;
	k = &kbd->keys[key];
	// A key without a second code has nothing to swap to.
	if (!k->reuse_code && (enable || swap))
		return -EINVAL;

	spin_lock_irqsave(&kbd->lock, flags);
	k->multifunc = !!enable;
	if (!!swap != kbd->swapped) {
		kbd->swapped = !!swap;
		swap(k->code, k->reuse_code);
		dev_info(dev, "key %u: codes swapped, code=%u reuse_code=%u\n", key, k->code,
			 k->reuse_code);
	}
	spin_unlock_irqrestore(&kbd->lock, flags);
	return count;
}
static DEVICE_ATTR_RW(key_config);

static struct attribute *hiby_adc_keys_attrs[] = {
	&dev_attr_key_config.attr,
	NULL,
};
ATTRIBUTE_GROUPS(hiby_adc_keys);

// Registered before the input device, so it runs after the poller stops.
static void hiby_adc_keys_stop_timer(void *data)
{
	struct hiby_adc_keys *kbd = data;

	timer_delete_sync(&kbd->timer);
}

static int hiby_adc_keys_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fwnode_handle *child;
	struct hiby_adc_keys *kbd;
	struct input_dev *input;
	unsigned int i;
	int ret;

	kbd = devm_kzalloc(dev, sizeof(*kbd), GFP_KERNEL);
	if (!kbd)
		return -ENOMEM;
	kbd->dev = dev;
	kbd->last = -1;
	spin_lock_init(&kbd->lock);
	timer_setup(&kbd->timer, hiby_adc_keys_timer, 0);

	if (device_property_read_u32(dev, "hiby,adc-channel", &kbd->channel))
		return dev_err_probe(dev, -EINVAL, "no hiby,adc-channel\n");
	kbd->deviation = 100;
	device_property_read_u32(dev, "hiby,deviation-mv", &kbd->deviation);
	kbd->interval = 100;
	device_property_read_u32(dev, "poll-interval", &kbd->interval);

	// The ADC channel has to be there to poll it.
	ret = ingenic_adc_aux_read_mv(kbd->channel);
	if (ret == -EPROBE_DEFER || ret == -EINVAL)
		return dev_err_probe(dev, ret, "ADC channel %u not available\n", kbd->channel);

	kbd->nkeys = device_get_child_node_count(dev);
	if (!kbd->nkeys)
		return dev_err_probe(dev, -EINVAL, "no keys\n");
	kbd->keys = devm_kcalloc(dev, kbd->nkeys, sizeof(*kbd->keys), GFP_KERNEL);
	if (!kbd->keys)
		return -ENOMEM;

	i = 0;
	device_for_each_child_node(dev, child) {
		struct hiby_adc_key *key = &kbd->keys[i++];

		if (fwnode_property_read_u32(child, "linux,code", &key->code) ||
		    fwnode_property_read_u32(child, "hiby,voltage-mv", &key->mv)) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, -EINVAL, "key %u: no linux,code or voltage\n",
					     i - 1);
		}
		fwnode_property_read_u32(child, "hiby,double-click-code", &key->reuse_code);
		key->multifunc = key->reuse_code &&
				 fwnode_property_read_bool(child, "hiby,multi-function");
	}

	ret = devm_add_action_or_reset(dev, hiby_adc_keys_stop_timer, kbd);
	if (ret)
		return ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	kbd->input = input;
	input->name = "jz adc keyboard";
	input->phys = "hiby-adc-keys/input0";
	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x0005;
	input->id.product = 0x0001;
	input->id.version = 0x0100;
	input->close = hiby_adc_keys_close;
	input_set_drvdata(input, kbd);

	for (i = 0; i < kbd->nkeys; i++) {
		input_set_capability(input, EV_KEY, kbd->keys[i].code);
		if (kbd->keys[i].reuse_code)
			input_set_capability(input, EV_KEY, kbd->keys[i].reuse_code);
	}

	ret = input_setup_polling(input, hiby_adc_keys_poll);
	if (ret)
		return ret;
	input_set_poll_interval(input, kbd->interval);

	platform_set_drvdata(pdev, kbd);
	return input_register_device(input);
}

static const struct of_device_id hiby_adc_keys_of_match[] = {
	{ .compatible = "hiby,adc-keys" },
	{ }
};
MODULE_DEVICE_TABLE(of, hiby_adc_keys_of_match);

static struct platform_driver hiby_adc_keys_driver = {
	.probe = hiby_adc_keys_probe,
	.driver = {
		.name = "hiby-adc-keys",
		.of_match_table = hiby_adc_keys_of_match,
		.dev_groups = hiby_adc_keys_groups,
	},
};
module_platform_driver(hiby_adc_keys_driver);

MODULE_DESCRIPTION("ADC keys of the HiBy R1 and R3 Pro II");
MODULE_LICENSE("GPL");
