// SPDX-License-Identifier: GPL-2.0
//
// leds-sgm31324 -- the RGB LED of the HiBy R3 Pro II, an SGMICRO SGM31324 on
// I2C, plus an optional white LED on a pin, ported from the 4.4
// leds_sgm31324_add module.
//
//   compatible = "sgm,sgm31324";
//   reg = <0x30>;
//   enable-gpios = <...>;         optional, the controller's enable
//   wled-gpios = <...>;           optional, the white LED
//   hiby,wled-pattern = <N>;      the pattern that lights the white LED (and
//                                 turns the controller off) instead
//   hiby,patterns = /bits/ 8 <...>;  patterns 1, 2, ...: the controller's
//                                 registers 0-9 each, as the regs= lines of
//                                 leds_sgm31324_add.sh
//
// The LED is /sys/class/leds/sgm31324-leds, as on 4.4: its led_pattern reads
// and selects the pattern, 0 for off. Suspend and shutdown turn everything
// off, resume restores the pattern.

#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>

#define SGM31324_REGS	10

static const u8 sgm31324_off[SGM31324_REGS] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x06 };

struct sgm31324 {
	struct i2c_client *client;
	struct led_classdev cdev;
	struct gpio_desc *enable;
	struct gpio_desc *wled;
	struct mutex lock;
	u32 wled_pattern;	// 0 for none
	unsigned int count;	// patterns
	const u8 (*patterns)[SGM31324_REGS];
	unsigned long pattern;	// selected, 0 off
};

static void sgm31324_set_pin(struct gpio_desc *gpio, int on)
{
	if (gpio)
		gpiod_set_value_cansleep(gpio, on);
}

static int sgm31324_run(struct sgm31324 *led, unsigned long id)
{
	const u8 *regs = sgm31324_off;
	int i, ret;

	if (!id) {
		sgm31324_set_pin(led->enable, 0);
		sgm31324_set_pin(led->wled, 0);
	} else if (led->wled && id == led->wled_pattern) {
		sgm31324_set_pin(led->wled, 1);
		sgm31324_set_pin(led->enable, 0);
	} else {
		sgm31324_set_pin(led->wled, 0);
		sgm31324_set_pin(led->enable, 1);
		regs = led->patterns[id - 1];
	}

	// As on 4.4, the off pattern goes to the controller in every case:
	// with its enable pin low the writes may fail, and that is fine.
	for (i = 0; i < SGM31324_REGS; i++) {
		ret = i2c_smbus_write_byte_data(led->client, i, regs[i]);
		if (ret < 0 && regs != sgm31324_off)
			return ret;
	}
	return 0;
}

// The LED has no brightness of its own; led_pattern sets it.
static void sgm31324_brightness_set(struct led_classdev *cdev, enum led_brightness value)
{
}

static ssize_t led_pattern_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct sgm31324 *led = container_of(cdev, struct sgm31324, cdev);

	return sysfs_emit(buf, "%lu\n", READ_ONCE(led->pattern));
}

static ssize_t led_pattern_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct sgm31324 *led = container_of(cdev, struct sgm31324, cdev);
	unsigned long id;
	int ret;

	ret = kstrtoul(buf, 0, &id);
	if (ret)
		return ret;
	if (id > led->count)
		return -EINVAL;

	/*
	 * As on 4.4, a failed write still takes the pattern and the write
	 * succeeds: the player does not retry, and an error helps nobody.
	 */
	mutex_lock(&led->lock);
	if (id != led->pattern) {
		ret = sgm31324_run(led, id);
		if (ret)
			dev_warn_ratelimited(dev, "pattern %lu: %d\n", id, ret);
		WRITE_ONCE(led->pattern, id);
	}
	mutex_unlock(&led->lock);
	return count;
}
static DEVICE_ATTR_RW(led_pattern);

static struct attribute *sgm31324_attrs[] = {
	&dev_attr_led_pattern.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sgm31324);

static int sgm31324_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sgm31324 *led;
	u8 *patterns;
	int n, ret;

	led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;
	led->client = client;
	mutex_init(&led->lock);
	i2c_set_clientdata(client, led);

	// Both start off.
	led->enable = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(led->enable))
		return dev_err_probe(dev, PTR_ERR(led->enable), "no enable pin\n");
	led->wled = devm_gpiod_get_optional(dev, "wled", GPIOD_OUT_LOW);
	if (IS_ERR(led->wled))
		return dev_err_probe(dev, PTR_ERR(led->wled), "no white LED pin\n");
	device_property_read_u32(dev, "hiby,wled-pattern", &led->wled_pattern);

	n = device_property_count_u8(dev, "hiby,patterns");
	if (n <= 0 || n % SGM31324_REGS)
		return dev_err_probe(dev, -EINVAL, "hiby,patterns: %d bytes, not 10 per pattern\n", n);
	patterns = devm_kmalloc(dev, n, GFP_KERNEL);
	if (!patterns)
		return -ENOMEM;
	ret = device_property_read_u8_array(dev, "hiby,patterns", patterns, n);
	if (ret)
		return ret;
	led->patterns = (const u8 (*)[SGM31324_REGS])patterns;
	led->count = n / SGM31324_REGS;

	led->cdev.name = "sgm31324-leds";	// the player's path
	led->cdev.brightness_set = sgm31324_brightness_set;
	led->cdev.max_brightness = LED_FULL;
	led->cdev.groups = sgm31324_groups;
	ret = devm_led_classdev_register(dev, &led->cdev);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register the LED\n");

	sgm31324_run(led, 0);
	return 0;
}

static void sgm31324_shutdown(struct i2c_client *client)
{
	struct sgm31324 *led = i2c_get_clientdata(client);

	mutex_lock(&led->lock);
	sgm31324_run(led, 0);
	mutex_unlock(&led->lock);
}

static int sgm31324_suspend(struct device *dev)
{
	struct sgm31324 *led = dev_get_drvdata(dev);

	mutex_lock(&led->lock);
	sgm31324_run(led, 0);
	mutex_unlock(&led->lock);
	return 0;
}

static int sgm31324_resume(struct device *dev)
{
	struct sgm31324 *led = dev_get_drvdata(dev);

	mutex_lock(&led->lock);
	sgm31324_run(led, led->pattern);
	mutex_unlock(&led->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sgm31324_pm, sgm31324_suspend, sgm31324_resume);

static const struct i2c_device_id sgm31324_id[] = {
	{ "sgm31324" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sgm31324_id);

static const struct of_device_id sgm31324_of_match[] = {
	{ .compatible = "sgm,sgm31324" },
	{ }
};
MODULE_DEVICE_TABLE(of, sgm31324_of_match);

static struct i2c_driver sgm31324_driver = {
	.probe = sgm31324_probe,
	.shutdown = sgm31324_shutdown,
	.id_table = sgm31324_id,
	.driver = {
		.name = "sgm31324",
		.of_match_table = sgm31324_of_match,
		.pm = pm_sleep_ptr(&sgm31324_pm),
	},
};
module_i2c_driver(sgm31324_driver);

MODULE_DESCRIPTION("SGMICRO SGM31324 LED of the HiBy R3 Pro II");
MODULE_LICENSE("GPL");
