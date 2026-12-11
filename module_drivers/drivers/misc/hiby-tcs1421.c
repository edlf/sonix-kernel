// SPDX-License-Identifier: GPL-2.0
//
// hiby-tcs1421 -- the TCS1421 USB Type-C port controller of the HiBy R1, set
// through its two configuration pins. Ported from the 4.4 tcs1421_add module,
// with the pins from the device tree:
//
//   tcs1421 {
//           compatible = "hiby,tcs1421";
//           cfg0-gpios = <&gpa 9 GPIO_ACTIVE_HIGH INGENIC_GPIO_NOBIAS>;
//           cfg1-gpios = <&gpb 24 GPIO_ACTIVE_HIGH INGENIC_GPIO_NOBIAS>;
//   };
//
// The node must be named "tcs1421" at the root: the port role is read and
// written as a word on /sys/devices/platform/tcs1421/tcs1421_cfg (0600), the
// path of 4.4 that the player uses:
//
//   word        CFG0 CFG1
//   Sink          0    0
//   Source        1    0
//   StrongDRP     0    1
//   NormalDRP     1    1   also any other word; the role at probe
//
// Suspend switches the pins to Source without changing the word, resume
// applies the word again, as on 4.4.

#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/kernel.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/string.h>

#define TCS1421_MODE_LEN	20

static const struct {
	const char *name;
	int cfg0;
	int cfg1;
} tcs1421_modes[] = {
	{ "Sink", 0, 0 },
	{ "Source", 1, 0 },
	{ "StrongDRP", 0, 1 },
	{ "NormalDRP", 1, 1 },	// last: the fallback
};

#define TCS1421_SOURCE	1

struct tcs1421 {
	struct gpio_desc *cfg0;
	struct gpio_desc *cfg1;
	struct mutex lock;
	unsigned int mode;	// index in tcs1421_modes
};

static unsigned int tcs1421_lookup(const char *word)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tcs1421_modes) - 1; i++)
		if (!strcmp(word, tcs1421_modes[i].name))
			break;
	return i;
}

static void tcs1421_apply(struct tcs1421 *tcs, unsigned int mode)
{
	gpiod_set_value_cansleep(tcs->cfg0, tcs1421_modes[mode].cfg0);
	gpiod_set_value_cansleep(tcs->cfg1, tcs1421_modes[mode].cfg1);
}

// Without a newline, as on 4.4.
static ssize_t tcs1421_cfg_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tcs1421 *tcs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s", tcs1421_modes[READ_ONCE(tcs->mode)].name);
}

static ssize_t tcs1421_cfg_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct tcs1421 *tcs = dev_get_drvdata(dev);
	char word[TCS1421_MODE_LEN];
	unsigned int mode;

	if (sscanf(buf, "%19s", word) != 1)
		return -EINVAL;
	mode = tcs1421_lookup(word);

	mutex_lock(&tcs->lock);
	tcs1421_apply(tcs, mode);
	WRITE_ONCE(tcs->mode, mode);
	mutex_unlock(&tcs->lock);
	return count;
}
static DEVICE_ATTR(tcs1421_cfg, 0600, tcs1421_cfg_show, tcs1421_cfg_store);

static struct attribute *tcs1421_attrs[] = {
	&dev_attr_tcs1421_cfg.attr,
	NULL
};
ATTRIBUTE_GROUPS(tcs1421);

static int tcs1421_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tcs1421 *tcs;

	tcs = devm_kzalloc(dev, sizeof(*tcs), GFP_KERNEL);
	if (!tcs)
		return -ENOMEM;
	mutex_init(&tcs->lock);

	// Requested low, as 4.4 did, then set to NormalDRP.
	tcs->cfg0 = devm_gpiod_get(dev, "cfg0", GPIOD_OUT_LOW);
	if (IS_ERR(tcs->cfg0))
		return dev_err_probe(dev, PTR_ERR(tcs->cfg0), "no CFG0 pin\n");
	tcs->cfg1 = devm_gpiod_get(dev, "cfg1", GPIOD_OUT_LOW);
	if (IS_ERR(tcs->cfg1))
		return dev_err_probe(dev, PTR_ERR(tcs->cfg1), "no CFG1 pin\n");

	tcs->mode = tcs1421_lookup("NormalDRP");
	tcs1421_apply(tcs, tcs->mode);
	platform_set_drvdata(pdev, tcs);
	return 0;
}

static int tcs1421_suspend(struct device *dev)
{
	struct tcs1421 *tcs = dev_get_drvdata(dev);

	mutex_lock(&tcs->lock);
	tcs1421_apply(tcs, TCS1421_SOURCE);
	mutex_unlock(&tcs->lock);
	return 0;
}

static int tcs1421_resume(struct device *dev)
{
	struct tcs1421 *tcs = dev_get_drvdata(dev);

	mutex_lock(&tcs->lock);
	tcs1421_apply(tcs, tcs->mode);
	mutex_unlock(&tcs->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(tcs1421_pm, tcs1421_suspend, tcs1421_resume);

static const struct of_device_id tcs1421_of_match[] = {
	{ .compatible = "hiby,tcs1421" },
	{ }
};
MODULE_DEVICE_TABLE(of, tcs1421_of_match);

static struct platform_driver tcs1421_driver = {
	.probe = tcs1421_probe,
	.driver = {
		.name = "tcs1421",
		.of_match_table = tcs1421_of_match,
		.dev_groups = tcs1421_groups,
		.pm = pm_sleep_ptr(&tcs1421_pm),
	},
};
module_platform_driver(tcs1421_driver);

MODULE_DESCRIPTION("TCS1421 Type-C port controller of the HiBy R1");
MODULE_LICENSE("GPL");
