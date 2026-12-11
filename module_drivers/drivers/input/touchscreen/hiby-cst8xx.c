// SPDX-License-Identifier: GPL-2.0
//
// hiby-cst8xx -- the Hynitron CST8xx touch panel of the HiBy R1, as the input
// device "hyn_ts": a port of the 4.4 kernel's cst8xx_touch.
//
//   compatible = "hynitron,cst8xx";
//   reg = <0x15>;
//   interrupts = <...>;              the frame interrupt, falling edge
//   reset-gpios = <...>;             active low
//   vdd-supply = <...>;
//   touchscreen-size-x, -y           and the other touchscreen properties
//
// The panel interrupts on every frame while touched; a contact is reported
// on every other frame it is down, as on 4.4, which halves the events the
// player reads. Up to two contacts, multi-touch slots, with the pointer
// emulation (BTN_TOUCH, ABS_X/Y).
//
// When the screen blanks the panel is put to sleep and its supply switched
// off; when it unblanks it is powered, reset and waited for (its chip ID)
// before its interrupt is taken again. The same around a system suspend.

#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/lcd.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>

#define CST8XX_NAME		"hyn_ts"

#define CST8XX_REG_DATA		0x00	// the touch frame
#define CST8XX_REG_POWER_MODE	0xa5
#define CST8XX_REG_FW_VER	0xa6
#define CST8XX_REG_VENDOR_ID	0xa8
#define CST8XX_REG_CHIP_ID	0xaa

#define CST8XX_POWER_HIBERNATE	0x03

// Frame: register, gesture, number of contacts (bits 3..0), then 6 bytes a
// contact: event (bits 7..6) and X 11..8, X 7..0, ID (bits 7..4) and Y 11..8,
// Y 7..0, weight, area (bits 7..4).
#define CST8XX_POINTS_OFF	3
#define CST8XX_POINT_LEN	6
#define CST8XX_MAX_CONTACTS	2
#define CST8XX_FRAME_LEN	(CST8XX_POINTS_OFF + CST8XX_POINT_LEN * CST8XX_MAX_CONTACTS)

// Events 0 (down) and 2 (contact) mean the contact is on the panel.
#define CST8XX_EVENT_IS_DOWN(e)	(((e) & ~2) == 0)

#define CST8XX_RESET_WAIT_MS	200

struct cst8xx {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties props;
	struct gpio_desc *reset;
	struct regulator *vdd;
	struct work_struct resume_work;
	struct lcd_device *blank_lcd;	/* screen on/off from fb_blank() */
	struct mutex lock;		// asleep, and the power around it
	bool asleep;
	u8 chip_id;
	bool down[CST8XX_MAX_CONTACTS];	// reported down
	u8 frames[CST8XX_MAX_CONTACTS];	// frames since a contact was reported
};

static int cst8xx_read(struct cst8xx *ts, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = ts->client->addr, .len = 1, .buf = &reg },
		{ .addr = ts->client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret;

	ret = i2c_transfer(ts->client->adapter, msgs, 2);
	if (ret == 2)
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int cst8xx_write(struct cst8xx *ts, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret;

	ret = i2c_master_send(ts->client, buf, sizeof(buf));
	if (ret == sizeof(buf))
		return 0;
	return ret < 0 ? ret : -EIO;
}

// Pulses reset, then waits for the panel to start.
static void cst8xx_reset(struct cst8xx *ts)
{
	gpiod_set_value_cansleep(ts->reset, 1);
	msleep(20);
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(CST8XX_RESET_WAIT_MS);
}

static void cst8xx_release_all(struct cst8xx *ts)
{
	int i;

	for (i = 0; i < CST8XX_MAX_CONTACTS; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_inactive(ts->input);
		ts->down[i] = false;
		ts->frames[i] = 0;
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static irqreturn_t cst8xx_irq(int irq, void *data)
{
	struct cst8xx *ts = data;
	bool seen[CST8XX_MAX_CONTACTS] = { };
	u8 buf[CST8XX_FRAME_LEN];
	unsigned int x, y, id, n, i;
	int ret;
	u8 *p;

	ret = cst8xx_read(ts, CST8XX_REG_DATA, buf, sizeof(buf));
	if (ret) {
		dev_err_ratelimited(&ts->client->dev, "frame not read: %d\n", ret);
		return IRQ_HANDLED;
	}

	n = buf[2] & 0x0f;
	if (n > CST8XX_MAX_CONTACTS)
		return IRQ_HANDLED;

	for (i = 0; i < CST8XX_MAX_CONTACTS; i++) {
		p = buf + CST8XX_POINTS_OFF + CST8XX_POINT_LEN * i;
		id = p[2] >> 4;
		if (id >= CST8XX_MAX_CONTACTS)
			break;
		if (!CST8XX_EVENT_IS_DOWN(p[0] >> 6))
			continue;
		seen[id] = true;
		// Every other frame of a contact, as on 4.4; the first at once.
		if (ts->down[id] && ++ts->frames[id] < 2)
			continue;
		ts->frames[id] = 0;
		x = (p[0] & 0x0f) << 8 | p[1];
		y = (p[2] & 0x0f) << 8 | p[3];
		input_mt_slot(ts->input, id);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->props, x, y, true);
		input_report_abs(ts->input, ABS_MT_PRESSURE, p[4] ? p[4] : 0x3f);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, p[5] >> 4 ? p[5] >> 4 : 9);
		ts->down[id] = true;
	}

	for (i = 0; i < CST8XX_MAX_CONTACTS; i++) {
		if (ts->down[i] && !seen[i]) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_inactive(ts->input);
			ts->down[i] = false;
			ts->frames[i] = 0;
		}
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;
}

// The panel asleep, its interrupt off and its supply off.
static void cst8xx_sleep(struct cst8xx *ts)
{
	int ret;

	mutex_lock(&ts->lock);
	if (ts->asleep)
		goto out;
	disable_irq(ts->client->irq);
	ret = cst8xx_write(ts, CST8XX_REG_POWER_MODE, CST8XX_POWER_HIBERNATE);
	if (ret)
		dev_warn(&ts->client->dev, "not put to sleep: %d\n", ret);
	regulator_disable(ts->vdd);
	gpiod_set_value_cansleep(ts->reset, 1);
	cst8xx_release_all(ts);
	ts->asleep = true;
out:
	mutex_unlock(&ts->lock);
}

// Powers the panel, resets it and waits up to 1 s for its chip ID.
static void cst8xx_wake(struct cst8xx *ts)
{
	u8 id;
	int i, ret;

	mutex_lock(&ts->lock);
	if (!ts->asleep)
		goto out;
	ret = regulator_enable(ts->vdd);
	if (ret) {
		dev_err(&ts->client->dev, "supply not enabled: %d\n", ret);
		goto out;
	}
	cst8xx_reset(ts);
	for (i = 0; i < 5; i++) {
		if (!cst8xx_read(ts, CST8XX_REG_CHIP_ID, &id, 1) && id == ts->chip_id)
			break;
		msleep(200);
	}
	ts->asleep = false;
	enable_irq(ts->client->irq);
out:
	mutex_unlock(&ts->lock);
}

static void cst8xx_resume_work(struct work_struct *work)
{
	cst8xx_wake(container_of(work, struct cst8xx, resume_work));
}

/*
 * fb_blank() calls set_power() of every LCD class device since 6.13, in place
 * of the fb notifier chain: a bare LCD device tells the screen on and off.
 */
static int cst8xx_blank_set_power(struct lcd_device *lcd, int power)
{
	struct cst8xx *ts = lcd_get_data(lcd);

	if (power == LCD_POWER_ON) {
		schedule_work(&ts->resume_work);
	} else if (power == LCD_POWER_OFF) {
		cancel_work_sync(&ts->resume_work);
		cst8xx_sleep(ts);
	}
	return 0;
}

static const struct lcd_ops cst8xx_blank_ops = {
	.set_power = cst8xx_blank_set_power,
};

static void cst8xx_cancel_resume(void *data)
{
	struct cst8xx *ts = data;

	cancel_work_sync(&ts->resume_work);
}

static void cst8xx_power_off(void *data)
{
	struct cst8xx *ts = data;

	if (!ts->asleep) {
		gpiod_set_value_cansleep(ts->reset, 1);
		regulator_disable(ts->vdd);
	}
}

static int cst8xx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct input_dev *input;
	struct cst8xx *ts;
	u8 info[3] = { 0xff, 0, 0xff };
	int i, ret;

	if (!client->irq)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->resume_work, cst8xx_resume_work);
	i2c_set_clientdata(client, ts);

	// Held in reset until powered.
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "no reset GPIO\n");
	ts->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(ts->vdd))
		return dev_err_probe(dev, PTR_ERR(ts->vdd), "no vdd supply\n");

	ret = regulator_enable(ts->vdd);
	if (ret)
		return dev_err_probe(dev, ret, "vdd not enabled\n");
	ret = devm_add_action_or_reset(dev, cst8xx_power_off, ts);
	if (ret)
		return ret;
	cst8xx_reset(ts);

	// Chip ID, firmware version and vendor ID, within 1 s.
	for (i = 0; i < 5; i++) {
		if (!cst8xx_read(ts, CST8XX_REG_CHIP_ID, &info[0], 1) &&
		    !cst8xx_read(ts, CST8XX_REG_FW_VER, &info[1], 1) &&
		    !cst8xx_read(ts, CST8XX_REG_VENDOR_ID, &info[2], 1))
			break;
		msleep(200);
	}
	if (i == 5)
		dev_warn(dev, "no answer to the chip ID read\n");
	ts->chip_id = info[0];
	dev_info(dev, "chip 0x%02x, firmware 0x%02x, vendor 0x%02x\n", info[0], info[1], info[2]);

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	ts->input = input;
	input->name = CST8XX_NAME;
	input->id.bustype = BUS_I2C;

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 479, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 799, 0, 0);
	touchscreen_parse_properties(input, true, &ts->props);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_PRESSURE, 0, 255, 0, 0);
	ret = input_mt_init_slots(input, CST8XX_MAX_CONTACTS, INPUT_MT_DIRECT);
	if (ret)
		return ret;
	ret = input_register_device(input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, cst8xx_irq, IRQF_ONESHOT,
					CST8XX_NAME, ts);
	if (ret)
		return dev_err_probe(dev, ret, "interrupt %d not taken\n", client->irq);

	ret = devm_add_action_or_reset(dev, cst8xx_cancel_resume, ts);
	if (ret)
		return ret;
	ts->blank_lcd = devm_lcd_device_register(dev, "cst8xx-blank", dev, ts,
						 &cst8xx_blank_ops);
	if (IS_ERR(ts->blank_lcd))
		dev_warn(dev, "no blank hook (%ld): the panel stays on while blanked\n",
			 PTR_ERR(ts->blank_lcd));
	return 0;
}

static int cst8xx_suspend(struct device *dev)
{
	struct cst8xx *ts = i2c_get_clientdata(to_i2c_client(dev));

	cancel_work_sync(&ts->resume_work);
	cst8xx_sleep(ts);
	return 0;
}

static int cst8xx_resume(struct device *dev)
{
	struct cst8xx *ts = i2c_get_clientdata(to_i2c_client(dev));

	schedule_work(&ts->resume_work);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cst8xx_pm_ops, cst8xx_suspend, cst8xx_resume);

static const struct of_device_id cst8xx_of_match[] = {
	{ .compatible = "hynitron,cst8xx" },
	{ }
};
MODULE_DEVICE_TABLE(of, cst8xx_of_match);

static const struct i2c_device_id cst8xx_id[] = {
	{ "cst8xx" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cst8xx_id);

static struct i2c_driver cst8xx_driver = {
	.driver = {
		.name = "hiby-cst8xx",
		.of_match_table = cst8xx_of_match,
		.pm = pm_sleep_ptr(&cst8xx_pm_ops),
	},
	.probe = cst8xx_probe,
	.id_table = cst8xx_id,
};
module_i2c_driver(cst8xx_driver);

MODULE_DESCRIPTION("Hynitron CST8xx touch panel of the HiBy R1");
MODULE_LICENSE("GPL");
