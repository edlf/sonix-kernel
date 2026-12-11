// SPDX-License-Identifier: GPL-2.0
//
// hiby-bt-power -- power for the BCM43430 Wi-Fi/Bluetooth of the HiBy R1 and
// R3 Pro II, for the mainline brcmfmac driver and the stock Bluetooth
// userspace (brcm_patchram_plus on a UART), as the 4.4 bcm_wlbt_power module
// did it. Name the node bcm_wlbt_power for its 4.4 path,
// /sys/devices/platform/bcm_wlbt_power, which the player reads:
//
//   an rfkill named "bluetooth". Unblocking it raises BT_REG_ON and waits
//   300 ms; blocking it drops BT_REG_ON and waits 100 ms. The radio is off
//   until the first write to its state, whatever the global rfkill state.
//   BT_WAKE is held high, the controller awake, while the driver is bound.
//
//   wifi_power, with wifi-reg-on-gpios: writing 1 pulses WL_REG_ON low for
//   100 ms, raises it and has the SDIO controller (a manual card-detect
//   host) scan the card, waiting for it; 0 has the card removed, then drops
//   WL_REG_ON. brcmfmac is loaded after 1 and removed before 0. The pin is
//   claimed at the first write, so on an R1 with the AIC8800, which shares
//   it, this driver leaves it to aic8800_bsp as long as nothing writes here.
//
//   chipvendor: "0x81" for an AzureWave AW-NB372SM (a vendor tuple 0x81 =
//   0x01 in the Wi-Fi card's common CIS), "0x00" for anything else (an
//   AP6212A). The player picks the Bluetooth patch by it. With Wi-Fi off,
//   the first read powers the card up just long enough to read its CIS, as
//   4.4 read it at load; the result is kept. -ENODEV only when that fails.
//
//   compatible = "hiby,bt-power";
//   shutdown-gpios = <...>;         BT_REG_ON, active high
//   device-wakeup-gpios = <...>;    BT_WAKE, optional, held active
//   wifi-reg-on-gpios = <...>;      WL_REG_ON, optional, active high
//   hiby,sdio-host = <&msc0>;       the Wi-Fi card's controller
//
// The 32 kHz LPO the chip also needs is the SDIO controller's to start (the
// rtc32k pin state of its node).

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/mmc/card.h>
#include <linux/mmc/host.h>
#include <linux/mmc/sdio_func.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/rfkill.h>

// The 6.6 ingenic_mmc driver: marks a manual card-detect host's card present
// (1) or gone (0) and rescans.
extern int ingenic_mmc_manual_detect(int index, int on);

#define CARD_WAIT_MS	2000

struct hiby_bt_power {
	struct device *dev;
	struct gpio_desc *reg_on;
	struct gpio_desc *wl_reg_on;	// claimed at the first wifi_power write
	struct rfkill *rfkill;
	struct device_node *sdio_np;
	int sdio_index;			// the host's mmc alias, -1 for none
	struct mutex lock;
	bool synced;		// the rfkill core's first set_block has been seen
	bool on;
	bool wifi_on;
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

static int hiby_bt_match_mmc_host(struct device *dev, const void *data)
{
	return dev->class && !strcmp(dev->class->name, "mmc_host");
}

static int hiby_bt_match_any(struct device *dev, const void *data)
{
	return 1;
}

// The card on the SDIO host, with a reference, or NULL. It is the one child of
// the host's class device; the reference keeps its tuples, which are freed
// only at its release.
static struct mmc_card *hiby_bt_get_card(struct hiby_bt_power *bt)
{
	struct platform_device *pdev;
	struct device *host_dev, *card_dev;

	if (!bt->sdio_np)
		return NULL;
	pdev = of_find_device_by_node(bt->sdio_np);
	if (!pdev)
		return NULL;
	host_dev = device_find_child(&pdev->dev, NULL, hiby_bt_match_mmc_host);
	put_device(&pdev->dev);
	if (!host_dev)
		return NULL;
	card_dev = device_find_child(host_dev, NULL, hiby_bt_match_any);
	put_device(host_dev);
	return card_dev ? container_of(card_dev, struct mmc_card, dev) : NULL;
}

// The module maker, from the common CIS of the card.
static int hiby_bt_read_vendor(struct hiby_bt_power *bt)
{
	struct sdio_func_tuple *t;
	struct mmc_card *card;
	int vendor = -ENODEV;

	card = hiby_bt_get_card(bt);
	if (!card)
		return -ENODEV;
	if (mmc_card_sdio(card)) {
		vendor = 0;
		for (t = card->tuples; t; t = t->next) {
			if (t->code == 0x81 && t->size >= 1 && t->data[0] == 0x01) {
				vendor = 0x81;
				break;
			}
		}
	}
	put_device(&card->dev);
	return vendor;
}

static int hiby_bt_wifi_set(struct hiby_bt_power *bt, bool on);

// With Wi-Fi off there is no card to read: power it for the read. A pin
// claimed only for this goes back, so that aic8800_bsp, on an R1 with the
// AIC8800, can still have it.
static int hiby_bt_probe_vendor(struct hiby_bt_power *bt)
{
	bool had_pin = bt->wl_reg_on;
	int vendor;

	if (bt->wifi_on || bt->sdio_index < 0 ||
	    !of_property_present(bt->dev->of_node, "wifi-reg-on-gpios") ||
	    hiby_bt_wifi_set(bt, true))
		return -ENODEV;
	vendor = hiby_bt_read_vendor(bt);
	hiby_bt_wifi_set(bt, false);
	if (!had_pin && bt->wl_reg_on) {
		gpiod_put(bt->wl_reg_on);
		bt->wl_reg_on = NULL;
	}
	dev_info(bt->dev, "module vendor 0x%02x, read with Wi-Fi powered for it\n",
		 vendor < 0 ? 0 : vendor);
	return vendor;
}

static ssize_t chipvendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hiby_bt_power *bt = dev_get_drvdata(dev);
	int vendor;

	mutex_lock(&bt->lock);
	if (bt->chipvendor < 0)
		bt->chipvendor = hiby_bt_read_vendor(bt);
	if (bt->chipvendor < 0)
		bt->chipvendor = hiby_bt_probe_vendor(bt);
	vendor = bt->chipvendor;
	if (vendor < 0)
		bt->chipvendor = -1;	// try again at the next read
	mutex_unlock(&bt->lock);

	if (vendor < 0)
		return vendor;
	return sysfs_emit(buf, "0x%02x", vendor);
}
static DEVICE_ATTR_RO(chipvendor);

// Whether the card is enumerated, waited for up to CARD_WAIT_MS.
static bool hiby_bt_wait_card(struct hiby_bt_power *bt, bool present)
{
	struct mmc_card *card;
	int waited;

	for (waited = 0; waited < CARD_WAIT_MS; waited += 20) {
		card = hiby_bt_get_card(bt);
		if (card)
			put_device(&card->dev);
		if (!!card == present)
			return true;
		msleep(20);
	}
	return false;
}

// brcmfmac marks the host non-removable when it probes (brcmf_sdiod_host_fixup,
// so a resume does not lose the card) and leaves it so after it is unloaded.
// The MMC core never removes the card of a non-removable host: once WL_REG_ON
// drops, the card would stay registered, stale, and at the next power-on every
// probe of it would fail. Undone before the card is let go, as aic8800_bsp
// does for its own.
static void hiby_bt_allow_removal(struct hiby_bt_power *bt)
{
	struct mmc_card *card = hiby_bt_get_card(bt);

	if (!card)
		return;
	card->host->caps &= ~MMC_CAP_NONREMOVABLE;
	put_device(&card->dev);
}

static int hiby_bt_wifi_set(struct hiby_bt_power *bt, bool on)
{
	if (on == bt->wifi_on)
		return 0;

	if (!bt->wl_reg_on) {
		struct gpio_desc *gpio;

		// Not devm: the teardown action powers Wi-Fi off with it.
		gpio = gpiod_get(bt->dev, "wifi-reg-on", GPIOD_OUT_LOW);
		if (IS_ERR(gpio)) {
			dev_err(bt->dev, "no WL_REG_ON: %ld\n", PTR_ERR(gpio));
			return PTR_ERR(gpio);
		}
		bt->wl_reg_on = gpio;
	}

	if (on) {
		gpiod_set_value_cansleep(bt->wl_reg_on, 0);
		msleep(100);
		gpiod_set_value_cansleep(bt->wl_reg_on, 1);
		msleep(100);
		ingenic_mmc_manual_detect(bt->sdio_index, 1);
		if (!hiby_bt_wait_card(bt, true))
			dev_warn(bt->dev, "no SDIO card after power on\n");
	} else {
		hiby_bt_allow_removal(bt);
		ingenic_mmc_manual_detect(bt->sdio_index, 0);
		if (!hiby_bt_wait_card(bt, false))
			dev_warn(bt->dev, "the SDIO card is still there\n");
		gpiod_set_value_cansleep(bt->wl_reg_on, 0);
	}
	bt->wifi_on = on;
	return 0;
}

static ssize_t wifi_power_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct hiby_bt_power *bt = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(bt->wifi_on));
}

static ssize_t wifi_power_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct hiby_bt_power *bt = dev_get_drvdata(dev);
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	mutex_lock(&bt->lock);
	ret = hiby_bt_wifi_set(bt, on);
	mutex_unlock(&bt->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(wifi_power);

static struct attribute *hiby_bt_attrs[] = {
	&dev_attr_chipvendor.attr,
	&dev_attr_wifi_power.attr,
	NULL,
};

static umode_t hiby_bt_attr_visible(struct kobject *kobj, struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);

	if (attr == &dev_attr_wifi_power.attr &&
	    !of_property_present(dev->of_node, "wifi-reg-on-gpios"))
		return 0;
	return attr->mode;
}

static const struct attribute_group hiby_bt_group = {
	.attrs = hiby_bt_attrs,
	.is_visible = hiby_bt_attr_visible,
};
__ATTRIBUTE_GROUPS(hiby_bt);

static void hiby_bt_unregister(void *data)
{
	struct hiby_bt_power *bt = data;

	rfkill_unregister(bt->rfkill);
	rfkill_destroy(bt->rfkill);
	gpiod_set_value_cansleep(bt->reg_on, 0);
	mutex_lock(&bt->lock);
	if (bt->wifi_on)
		hiby_bt_wifi_set(bt, false);
	if (bt->wl_reg_on)
		gpiod_put(bt->wl_reg_on);
	mutex_unlock(&bt->lock);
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
	bt->sdio_index = bt->sdio_np ? of_alias_get_id(bt->sdio_np, "mmc") : -1;
	if (of_property_present(dev->of_node, "wifi-reg-on-gpios") && bt->sdio_index < 0) {
		of_node_put(bt->sdio_np);
		return dev_err_probe(dev, -EINVAL, "wifi-reg-on-gpios without an mmc SDIO host\n");
	}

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
	if (bt->wl_reg_on)
		gpiod_set_value_cansleep(bt->wl_reg_on, 0);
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

MODULE_DESCRIPTION("Wi-Fi/Bluetooth power of the HiBy R1 and R3 Pro II");
MODULE_LICENSE("GPL");
