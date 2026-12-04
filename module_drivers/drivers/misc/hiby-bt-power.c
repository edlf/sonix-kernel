// SPDX-License-Identifier: GPL-2.0
//
// hiby-bt-power -- power for the BCM43430 Bluetooth of the HiBy R1 and R3 Pro
// II, for the stock userspace (brcm_patchram_plus on a UART), as the 4.4
// bcm_wlbt_power module did it:
//
//   an rfkill named "bluetooth". Unblocking it raises BT_REG_ON and waits
//   300 ms; blocking it drops BT_REG_ON and waits 100 ms. The radio is off
//   until the first write to its state, whatever the global rfkill state.
//   BT_WAKE is held high, the controller awake, while the driver is bound.
//
//   chipvendor, on the platform device: "0x81" for an AzureWave AW-NB372SM
//   (a vendor tuple 0x81 = 0x01 in the Wi-Fi card's common CIS), "0x00" for
//   anything else (an AP6212A). The player picks the Bluetooth patch by it.
//   Unreadable (-ENODEV) until the SDIO card has been enumerated.
//
//   compatible = "hiby,bt-power";
//   shutdown-gpios = <...>;         BT_REG_ON, active high
//   device-wakeup-gpios = <...>;    BT_WAKE, optional, held active
//   hiby,sdio-host = <&msc0>;       optional, the Wi-Fi card's controller
//
// The 32 kHz LPO the chip also needs is the SDIO controller's to start (the
// rtc32k pin state of its node): Wi-Fi needs it before the card is scanned.

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/mmc/card.h>
#include <linux/mmc/sdio_func.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/rfkill.h>

struct hiby_bt_power {
	struct device *dev;
	struct gpio_desc *reg_on;
	struct rfkill *rfkill;
	struct device_node *sdio_np;
	struct mutex lock;
	bool synced;		// the rfkill core's first set_block has been seen
	bool on;
	int chipvendor;		// -1 until a card has been read
};

static int hiby_bt_set_block(void *data, bool blocked)
{
	struct hiby_bt_power *bt = data;

	mutex_lock(&bt->lock);
	// The first call is the rfkill core applying the global state at
	// registration: the radio stays off until something writes the state.
	if (bt->synced && bt->on == blocked) {
		bt->on = !blocked;
		gpiod_set_value_cansleep(bt->reg_on, bt->on);
		msleep(bt->on ? 300 : 100);
	}
	bt->synced = true;
	mutex_unlock(&bt->lock);
	return 0;
}

static const struct rfkill_ops hiby_bt_rfkill_ops = {
	.set_block = hiby_bt_set_block,
};

static int hiby_bt_match_mmc_host(struct device *dev, void *data)
{
	return dev->class && !strcmp(dev->class->name, "mmc_host");
}

static int hiby_bt_match_any(struct device *dev, void *data)
{
	return 1;
}

// The module maker, from the common CIS of the card on the SDIO host. The
// card is the one child of the host's class device; the reference taken on it
// keeps its tuples, which are freed only at its release.
static int hiby_bt_read_vendor(struct hiby_bt_power *bt)
{
	struct platform_device *pdev;
	struct sdio_func_tuple *t;
	struct mmc_card *card;
	struct device *host_dev, *card_dev;
	int vendor = -ENODEV;

	if (!bt->sdio_np)
		return -ENODEV;
	pdev = of_find_device_by_node(bt->sdio_np);
	if (!pdev)
		return -ENODEV;
	host_dev = device_find_child(&pdev->dev, NULL, hiby_bt_match_mmc_host);
	put_device(&pdev->dev);
	if (!host_dev)
		return -ENODEV;
	card_dev = device_find_child(host_dev, NULL, hiby_bt_match_any);
	put_device(host_dev);
	if (!card_dev)
		return -ENODEV;

	card = container_of(card_dev, struct mmc_card, dev);
	if (mmc_card_sdio(card)) {
		vendor = 0;
		for (t = card->tuples; t; t = t->next) {
			if (t->code == 0x81 && t->size >= 1 && t->data[0] == 0x01) {
				vendor = 0x81;
				break;
			}
		}
	}
	put_device(card_dev);
	return vendor;
}

static ssize_t chipvendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hiby_bt_power *bt = dev_get_drvdata(dev);
	int vendor;

	mutex_lock(&bt->lock);
	if (bt->chipvendor < 0)
		bt->chipvendor = hiby_bt_read_vendor(bt);
	vendor = bt->chipvendor;
	if (vendor < 0)
		bt->chipvendor = -1;	// try again at the next read
	mutex_unlock(&bt->lock);

	if (vendor < 0)
		return vendor;
	return sysfs_emit(buf, "0x%02x", vendor);
}
static DEVICE_ATTR_RO(chipvendor);

static struct attribute *hiby_bt_attrs[] = {
	&dev_attr_chipvendor.attr,
	NULL,
};
ATTRIBUTE_GROUPS(hiby_bt);

static void hiby_bt_unregister(void *data)
{
	struct hiby_bt_power *bt = data;

	rfkill_unregister(bt->rfkill);
	rfkill_destroy(bt->rfkill);
	gpiod_set_value_cansleep(bt->reg_on, 0);
	of_node_put(bt->sdio_np);
}

static int hiby_bt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hiby_bt_power *bt;
	struct gpio_desc *wake;
	int ret;

	bt = devm_kzalloc(dev, sizeof(*bt), GFP_KERNEL);
	if (!bt)
		return -ENOMEM;
	bt->dev = dev;
	bt->chipvendor = -1;
	mutex_init(&bt->lock);
	platform_set_drvdata(pdev, bt);

	bt->reg_on = devm_gpiod_get(dev, "shutdown", GPIOD_OUT_LOW);
	if (IS_ERR(bt->reg_on))
		return dev_err_probe(dev, PTR_ERR(bt->reg_on), "no BT_REG_ON\n");
	wake = devm_gpiod_get_optional(dev, "device-wakeup", GPIOD_OUT_HIGH);
	if (IS_ERR(wake))
		return dev_err_probe(dev, PTR_ERR(wake), "no BT_WAKE\n");

	bt->sdio_np = of_parse_phandle(dev->of_node, "hiby,sdio-host", 0);

	// Named "bluetooth", as the player looks it up.
	bt->rfkill = rfkill_alloc("bluetooth", dev, RFKILL_TYPE_BLUETOOTH, &hiby_bt_rfkill_ops, bt);
	if (!bt->rfkill) {
		of_node_put(bt->sdio_np);
		return -ENOMEM;
	}
	ret = rfkill_register(bt->rfkill);
	if (ret) {
		rfkill_destroy(bt->rfkill);
		of_node_put(bt->sdio_np);
		return ret;
	}
	return devm_add_action_or_reset(dev, hiby_bt_unregister, bt);
}

static void hiby_bt_shutdown(struct platform_device *pdev)
{
	struct hiby_bt_power *bt = platform_get_drvdata(pdev);

	gpiod_set_value_cansleep(bt->reg_on, 0);
}

static const struct of_device_id hiby_bt_of_match[] = {
	{ .compatible = "hiby,bt-power" },
	{ }
};
MODULE_DEVICE_TABLE(of, hiby_bt_of_match);

static struct platform_driver hiby_bt_driver = {
	.probe = hiby_bt_probe,
	.shutdown = hiby_bt_shutdown,
	.driver = {
		.name = "hiby-bt-power",
		.of_match_table = hiby_bt_of_match,
		.dev_groups = hiby_bt_groups,
	},
};
module_platform_driver(hiby_bt_driver);

MODULE_DESCRIPTION("Bluetooth power of the HiBy R1 and R3 Pro II");
MODULE_LICENSE("GPL");
