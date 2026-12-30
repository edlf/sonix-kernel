// SPDX-License-Identifier: GPL-2.0
/*
 * HiBy X1600 players' LCD panels for the Ingenic framebuffer: parallel RGB,
 * set up over a bit-banged 3-wire SPI (SCK, MOSI, CS; write only).
 *
 * "hiby,r1-panel": 480x800, an LG35583 or an ST7701S, told apart by the
 * voltage on a SADC channel (below 1000 mV: the LG35583); 16-bit SPI words
 * for the LG35583, 9-bit (D/C first) for the ST7701S. Power as the R1's
 * lcd_lg35583, soc_fb and axp2101 modules in firmware 2.1 run it, which
 * HiBy changed against display glitches:
 *  - LG35583, 3.0 V: VCCIO, CS high, VCC, 1 ms, reset; off, Display Off,
 *    Sleep In, reset and CS low, VCC and VCCIO in the same instant; at
 *    least 610 ms off before the next power-up;
 *  - ST7701S, 2.8 V: as the R3 Pro II's below, but for the reset's timing;
 *  - the LCD bus held low whenever the panel is off, until it is set up.
 *    Firmware 2.1 does that for the LG35583 alone, and stops the controller
 *    before the ST7701S goes off; here the controller stops after the panel.
 *
 * "hiby,r3proii-panel": 480x720 ST7701S (SBTC033001), 9-bit SPI. Power as
 * the R3 Pro II's lcd_st7701_sbtc033001 module: VCCIO, 5 ms, VCC, 5 ms,
 * reset, the set-up, 120 ms, Display On; off, reset low, VCCIO, VCC, no
 * commands.
 *
 * Ported from the mainline U-Boot port (drivers/video/hiby-panel.c, checked
 * on an R1), itself from the vendor U-Boot and the open replacements of
 * HiBy's modules. The supplies (the AXP2101's BLDO1/BLDO2) are optional:
 * without them the panel runs on whatever the boot loader left on.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/lcd.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

#include "../include/ingenicfb.h"

#define LCD_ID_ST7701S_MV	1000	/* at or above: the ST7701S */
#define LG35583_MIN_OFF_MS	610	/* firmware 2.1 */
#define LG35583_UV		3000000
#define R1_ST7701S_UV		2800000
#define SLEEP_IN_OUT_MS		120	/* both ICs: Sleep In to Sleep Out */

/*
 * R1: a screen blank leaves the panel in Sleep In with its supplies up,
 * instead of powering it down, and the unblank needs only Sleep Out and
 * Display On -- about 150 ms less than the power-up, reset and set-up. A
 * suspend and the shutdown still power it down. The stock firmware always
 * powers the panel down; the sleep costs nothing measurable: screen off while
 * playing, 0.23-0.30 W from USB either way (on an inline meter), the panel
 * asleep being well under 1 mW of it. Read at each blank, so it can be
 * changed at run time (/sys/module/panel_hiby/parameters/blank_sleep), or
 * at boot with panel_hiby.blank_sleep=0.
 */
static bool blank_sleep = true;
module_param(blank_sleep, bool, 0644);
MODULE_PARM_DESC(blank_sleep, "R1: a blank puts the panel to sleep instead of powering it down");

#include <mfd/hiby-axp2101.h>
#include <mfd/ingenic-adc-aux.h>

enum hiby_panel_model {
	PANEL_R1,
	PANEL_R3PROII,
};

struct hiby_panel {
	struct device *dev;
	enum hiby_panel_model model;
	bool st7701s;			/* else the LG35583, on some R1 */

	struct gpio_desc *reset, *cs, *sck, *mosi;
	struct regulator *vcc, *vccio;	/* NULL: left to the boot loader */
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_default, *pins_sleep;

	struct lcd_device *lcd;
	struct backlight_device *backlight;	/* NULL: none in the DT */
	struct lcd_panel lcd_panel;
	struct mutex lock;
	int power;			/* FB_BLANK_* */
	int power_at_suspend;
	bool supplies_on;		/* LG35583: both enabled, by this driver */
	bool shut_down;			/* system going down: stays off */
	bool asleep;			/* blanked, but in Sleep In, powered */
	unsigned long asleep_since;	/* jiffies */
};

/* --- bit-banged SPI ---------------------------------------------------- */

/* One 16-bit word, MSB first (the LG35583) */
static void spi_write16(struct hiby_panel *p, u16 val)
{
	int i;

	gpiod_set_value(p->sck, 0);
	gpiod_set_value(p->cs, 0);
	udelay(1);
	for (i = 0; i < 16; i++) {
		gpiod_set_value(p->mosi, !!(val & 0x8000));
		val <<= 1;
		gpiod_set_value(p->sck, 1);
		gpiod_set_value(p->sck, 0);
	}
	udelay(1);
	gpiod_set_value(p->cs, 1);
	gpiod_set_value(p->mosi, 0);
	udelay(1);
}

/* One 9-bit word, MSB first, bit 8 set for data (the ST7701S) */
static void spi_write9(struct hiby_panel *p, u16 val)
{
	int i;

	gpiod_set_value(p->sck, 0);
	gpiod_set_value(p->cs, 0);
	udelay(1);
	for (i = 0; i < 9; i++) {
		gpiod_set_value(p->mosi, !!(val & 0x100));
		val <<= 1;
		gpiod_set_value(p->sck, 0);
		udelay(1);
		gpiod_set_value(p->sck, 1);
		udelay(1);
	}
	udelay(1);
	gpiod_set_value(p->cs, 1);
	gpiod_set_value(p->mosi, 0);
	udelay(1);
}

/* --- LG35583 ----------------------------------------------------------- */

#define LG_ADDR_HI	0x2000
#define LG_ADDR_LO	0x0000
#define LG_DATA		0x4000

struct lg_write {
	u16 reg;	/* 0: a delay of val ms */
	s16 val;	/* -1: no data */
};

#define LG_REG(r, v)	{ (r), (v) }
#define LG_CMD(r)	{ (r), -1 }
#define LG_DELAY(ms)	{ 0, (ms) }

/* From reset to Display On and Memory Write */
static const struct lg_write lg35583_init_seq[] = {
	LG_REG(0xb100, 0x06), LG_REG(0xb101, 0x01), LG_REG(0xb102, 0x54),
	LG_REG(0xb104, 0x07), LG_REG(0xb105, 0x06), LG_REG(0xb106, 0x06),
	LG_REG(0xb107, 0x4a), LG_REG(0xb108, 0x21), LG_REG(0xb109, 0x08),
	LG_REG(0xf101, 0xc0), LG_REG(0xf103, 0x01),
	LG_DELAY(5),
	LG_REG(0xb400, 0x01), LG_REG(0xb600, 0x10), LG_REG(0x3a00, 0x77),
	LG_REG(0x3b00, 0x03), LG_REG(0x5e04, 0x02), LG_REG(0x3600, 0x08),
	LG_DELAY(5),
	LG_REG(0xe000, 0x00), LG_REG(0xe001, 0x2f), LG_REG(0xe002, 0x3f),
	LG_REG(0xe003, 0x1f), LG_REG(0xe004, 0x21), LG_REG(0xe005, 0x2c),
	LG_REG(0xe006, 0x2c), LG_REG(0xe007, 0x61), LG_REG(0xe008, 0x1c),
	LG_REG(0xe009, 0x18), LG_REG(0xe00a, 0xbc), LG_REG(0xe00b, 0x27),
	LG_REG(0xe00c, 0x59), LG_REG(0xe00d, 0x6a), LG_REG(0xe00e, 0xbb),
	LG_REG(0xe00f, 0xbe), LG_REG(0xe010, 0x3e), LG_REG(0xe011, 0x48),
	LG_REG(0xe100, 0x00), LG_REG(0xe101, 0x32), LG_REG(0xe102, 0x45),
	LG_REG(0xe103, 0x26), LG_REG(0xe104, 0x21), LG_REG(0xe105, 0x2c),
	LG_REG(0xe106, 0x5c), LG_REG(0xe107, 0x63), LG_REG(0xe108, 0x1c),
	LG_REG(0xe109, 0x19), LG_REG(0xe10a, 0xd3), LG_REG(0xe10b, 0x28),
	LG_REG(0xe10c, 0x59), LG_REG(0xe10d, 0x6b), LG_REG(0xe10e, 0xdb),
	LG_REG(0xe10f, 0xde), LG_REG(0xe110, 0x5f), LG_REG(0xe111, 0x6b),
	LG_REG(0xe200, 0x7f), LG_REG(0xe201, 0x7d), LG_REG(0xe202, 0x86),
	LG_REG(0xe203, 0x89), LG_REG(0xe204, 0x10), LG_REG(0xe205, 0x1e),
	LG_REG(0xe206, 0x41), LG_REG(0xe207, 0x77), LG_REG(0xe208, 0x0d),
	LG_REG(0xe209, 0x1d), LG_REG(0xe20a, 0xc8), LG_REG(0xe20b, 0x30),
	LG_REG(0xe20c, 0x5f), LG_REG(0xe20d, 0x71), LG_REG(0xe20e, 0xc3),
	LG_REG(0xe20f, 0xbe), LG_REG(0xe210, 0x3e), LG_REG(0xe211, 0x48),
	LG_REG(0xe300, 0x7f), LG_REG(0xe301, 0x7f), LG_REG(0xe302, 0x86),
	LG_REG(0xe303, 0x93), LG_REG(0xe304, 0x10), LG_REG(0xe305, 0x1e),
	LG_REG(0xe306, 0x41), LG_REG(0xe307, 0x89), LG_REG(0xe308, 0x0d),
	LG_REG(0xe309, 0x1d), LG_REG(0xe30a, 0xe0), LG_REG(0xe30b, 0x30),
	LG_REG(0xe30c, 0x5f), LG_REG(0xe30d, 0x70), LG_REG(0xe30e, 0xe4),
	LG_REG(0xe30f, 0xdf), LG_REG(0xe310, 0x5f), LG_REG(0xe311, 0x6b),
	LG_REG(0xe400, 0x00), LG_REG(0xe401, 0x43), LG_REG(0xe402, 0x6f),
	LG_REG(0xe403, 0x60), LG_REG(0xe404, 0x21), LG_REG(0xe405, 0x2c),
	LG_REG(0xe406, 0x5a), LG_REG(0xe407, 0x6d), LG_REG(0xe408, 0x1c),
	LG_REG(0xe409, 0x18), LG_REG(0xe40a, 0xc6), LG_REG(0xe40b, 0x27),
	LG_REG(0xe40c, 0x59), LG_REG(0xe40d, 0x6a), LG_REG(0xe40e, 0xbb),
	LG_REG(0xe40f, 0xbe), LG_REG(0xe410, 0x3e), LG_REG(0xe411, 0x48),
	LG_REG(0xe500, 0x00), LG_REG(0xe501, 0x46), LG_REG(0xe502, 0x75),
	LG_REG(0xe503, 0x67), LG_REG(0xe504, 0x21), LG_REG(0xe505, 0x2c),
	LG_REG(0xe506, 0x5a), LG_REG(0xe507, 0x7e), LG_REG(0xe508, 0x1c),
	LG_REG(0xe509, 0x19), LG_REG(0xe50a, 0xdd), LG_REG(0xe50b, 0x28),
	LG_REG(0xe50c, 0x59), LG_REG(0xe50d, 0x6b), LG_REG(0xe50e, 0xdb),
	LG_REG(0xe50f, 0xde), LG_REG(0xe510, 0x5f), LG_REG(0xe511, 0x6b),
	LG_DELAY(5),
	LG_REG(0xc200, 0x70), LG_REG(0xc202, 0x70), LG_REG(0xc203, 0x44),
	LG_DELAY(20),
	LG_REG(0xc200, 0x51), LG_REG(0xc201, 0x06), LG_REG(0xc202, 0x51),
	LG_REG(0xc203, 0x66),
	LG_DELAY(20),
	LG_REG(0xc100, 0x45),
	LG_DELAY(5),
	LG_REG(0xc700, 0x46), LG_REG(0xc000, 0xa3), LG_REG(0xc002, 0x8a),
	LG_DELAY(5),
	LG_CMD(0x1100),
	LG_DELAY(130),
	LG_CMD(0x2900),
	LG_CMD(0x2c00),
};

static void lg_writecomm(struct hiby_panel *p, u16 reg)
{
	spi_write16(p, LG_ADDR_HI | (reg >> 8));
	spi_write16(p, LG_ADDR_LO | (reg & 0xff));
}

static void lg35583_init(struct hiby_panel *p)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(lg35583_init_seq); i++) {
		const struct lg_write *w = &lg35583_init_seq[i];

		if (!w->reg) {
			msleep(w->val);
			continue;
		}
		lg_writecomm(p, w->reg);
		if (w->val >= 0)
			spi_write16(p, LG_DATA | w->val);
	}
}

/* --- ST7701S ----------------------------------------------------------- */

#define CMD(c)		(c)
#define DAT(d)		(0x100 | (d))
#define DELAY(ms)	(0x8000 | (ms))

/* R1, ST7701S version: from reset to Display On */
static const u16 r1_st7701s_init_seq[] = {
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x13),
	CMD(0xef), DAT(0x08),
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x10),
	CMD(0xc0), DAT(0x63), DAT(0x00),
	CMD(0xc1), DAT(0x09), DAT(0x0c),
	CMD(0xc2), DAT(0x07), DAT(0x08),
	CMD(0xcc), DAT(0x30),
	CMD(0xb0), DAT(0x00), DAT(0x0d), DAT(0x14), DAT(0x0d), DAT(0x11),
		 DAT(0x07), DAT(0x04), DAT(0x08), DAT(0x08), DAT(0x20),
		 DAT(0x05), DAT(0x14), DAT(0x12), DAT(0x25), DAT(0x2d),
		 DAT(0x1c),
	CMD(0xb1), DAT(0x00), DAT(0x0c), DAT(0x14), DAT(0x0d), DAT(0x11),
		 DAT(0x06), DAT(0x03), DAT(0x08), DAT(0x08), DAT(0x1f),
		 DAT(0x05), DAT(0x14), DAT(0x12), DAT(0x25), DAT(0x2e),
		 DAT(0x1c),
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x11),
	CMD(0xb0), DAT(0x58),
	CMD(0xb1), DAT(0x4a),
	CMD(0xb2), DAT(0x87),
	CMD(0xb3), DAT(0x80),
	CMD(0xb5), DAT(0x4c),
	CMD(0xb7), DAT(0x8a),
	CMD(0xb8), DAT(0x21),
	CMD(0xc0), DAT(0x03),
	CMD(0xc1), DAT(0x78),
	CMD(0xc2), DAT(0x78),
	CMD(0xd0), DAT(0x88),
	CMD(0xe0), DAT(0x00), DAT(0x00), DAT(0x02),
	CMD(0xe1), DAT(0x01), DAT(0xa0), DAT(0x03), DAT(0xa0), DAT(0x02),
		 DAT(0xa0), DAT(0x04), DAT(0xa0), DAT(0x00), DAT(0x44),
		 DAT(0x44),
	CMD(0xe2), DAT(0x00), DAT(0x00), DAT(0x00), DAT(0x00), DAT(0x00),
		 DAT(0x00), DAT(0x00), DAT(0x00), DAT(0x00), DAT(0x00),
		 DAT(0x00), DAT(0x00),
	CMD(0xe3), DAT(0x00), DAT(0x00), DAT(0x33), DAT(0x33),
	CMD(0xe4), DAT(0x44), DAT(0x44),
	CMD(0xe5), DAT(0x01), DAT(0x26), DAT(0xa0), DAT(0xa0), DAT(0x03),
		 DAT(0x28), DAT(0xa0), DAT(0xa0), DAT(0x05), DAT(0x2a),
		 DAT(0xa0), DAT(0xa0), DAT(0x07), DAT(0x2c), DAT(0xa0),
		 DAT(0xa0),
	CMD(0xe6), DAT(0x00), DAT(0x00), DAT(0x33), DAT(0x33),
	CMD(0xe7), DAT(0x44), DAT(0x44),
	CMD(0xe8), DAT(0x02), DAT(0x26), DAT(0xa0), DAT(0xa0), DAT(0x04),
		 DAT(0x28), DAT(0xa0), DAT(0xa0), DAT(0x06), DAT(0x2a),
		 DAT(0xa0), DAT(0xa0), DAT(0x08), DAT(0x2c), DAT(0xa0),
		 DAT(0xa0),
	CMD(0xeb), DAT(0x00), DAT(0x00), DAT(0xe4), DAT(0xe4), DAT(0x44),
		 DAT(0x00), DAT(0x40),
	CMD(0xed), DAT(0xff), DAT(0xf7), DAT(0x65), DAT(0x4f), DAT(0x0b),
		 DAT(0xa1), DAT(0xcf), DAT(0xff), DAT(0xff), DAT(0xfc),
		 DAT(0x1a), DAT(0xb0), DAT(0xf4), DAT(0x56), DAT(0x7f),
		 DAT(0xff),
	CMD(0xef), DAT(0x08), DAT(0x08), DAT(0x08), DAT(0x45), DAT(0x3f),
		 DAT(0x54),
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x13),
	CMD(0xe8), DAT(0x00), DAT(0x0e),
	CMD(0x3a), DAT(0x66),
	CMD(0x36), DAT(0x08),
	CMD(0x11),
	DELAY(120),
	CMD(0xe8), DAT(0x00), DAT(0x0c),
	DELAY(20),
	CMD(0xe8), DAT(0x00), DAT(0x00),
	CMD(0xe6), DAT(0x16), DAT(0x7c),
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x00),
	CMD(0x29),
};

/* R3 Pro II: up to Sleep Out (0x11); Display On follows 120 ms later */
static const u16 r3proii_init_seq[] = {
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x13),
	CMD(0xef), DAT(0x08),
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x10),
	CMD(0xc0), DAT(0x59), DAT(0x00),
	CMD(0xc1), DAT(0x10), DAT(0x0c),
	CMD(0xc2), DAT(0x17), DAT(0x0a),
	CMD(0xc3), DAT(0x02),
	CMD(0xcc), DAT(0x10),
	CMD(0xb0), DAT(0x0f), DAT(0x15), DAT(0x1d), DAT(0x10), DAT(0x13),
		 DAT(0x07), DAT(0x0b), DAT(0x08), DAT(0x08), DAT(0x26),
		 DAT(0x05), DAT(0x11), DAT(0x0f), DAT(0x2b), DAT(0x32),
		 DAT(0x1f),
	CMD(0xb1), DAT(0x0f), DAT(0x1c), DAT(0x21), DAT(0x0b), DAT(0x0f),
		 DAT(0x05), DAT(0x0c), DAT(0x09), DAT(0x08), DAT(0x24),
		 DAT(0x04), DAT(0x13), DAT(0x11), DAT(0x28), DAT(0x30),
		 DAT(0x1f),
	CMD(0xff), DAT(0x77), DAT(0x01), DAT(0x00), DAT(0x00), DAT(0x11),
	CMD(0xb0), DAT(0x4d),
	CMD(0xb1), DAT(0x4b),
	CMD(0xb2), DAT(0x81),
	CMD(0xb3), DAT(0x80),
	CMD(0xb5), DAT(0x4e),
	CMD(0xb7), DAT(0x85),
	CMD(0xb8), DAT(0x20),
	CMD(0xc1), DAT(0x78),
	CMD(0xc2), DAT(0x78),
	CMD(0xd0), DAT(0x88),
	CMD(0xc0), DAT(0x07),
	CMD(0xe0), DAT(0x00), DAT(0x00), DAT(0x02),
	CMD(0xe1), DAT(0x06), DAT(0x30), DAT(0x08), DAT(0x30), DAT(0x05),
		 DAT(0x30), DAT(0x07), DAT(0x30), DAT(0x00), DAT(0x33),
		 DAT(0x33),
	CMD(0xe2), DAT(0x22), DAT(0x22), DAT(0x33), DAT(0x33), DAT(0xe4),
		 DAT(0x00), DAT(0x00), DAT(0x00), DAT(0xe4), DAT(0x00),
		 DAT(0x00), DAT(0x00),
	CMD(0xe3), DAT(0x00), DAT(0x00), DAT(0x22), DAT(0x22),
	CMD(0xe4), DAT(0x44), DAT(0x44),
	CMD(0xe5), DAT(0x0d), DAT(0xe3), DAT(0x30), DAT(0xe6), DAT(0x0f),
		 DAT(0xe5), DAT(0x30), DAT(0xe6), DAT(0x09), DAT(0xdf),
		 DAT(0x30), DAT(0xe6), DAT(0x0b), DAT(0xe1), DAT(0x30),
		 DAT(0xe6),
	CMD(0xe6), DAT(0x00), DAT(0x00), DAT(0x22), DAT(0x22),
	CMD(0xe7), DAT(0x44), DAT(0x44),
	CMD(0xe8), DAT(0x0c), DAT(0xe2), DAT(0x30), DAT(0xe6), DAT(0x0e),
		 DAT(0xe4), DAT(0x30), DAT(0xe6), DAT(0x08), DAT(0xde),
		 DAT(0x30), DAT(0xe6), DAT(0x0a), DAT(0xe0), DAT(0x30),
		 DAT(0xe6),
	CMD(0xe9), DAT(0x36), DAT(0x01),
	CMD(0xeb), DAT(0x00), DAT(0x01), DAT(0xe4), DAT(0xe4), DAT(0x44),
		 DAT(0x88), DAT(0x40),
	CMD(0xed), DAT(0xff), DAT(0x56), DAT(0x7f), DAT(0xab), DAT(0x01),
		 DAT(0x42), DAT(0xcf), DAT(0xff), DAT(0xff), DAT(0xfc),
		 DAT(0x24), DAT(0x10), DAT(0xba), DAT(0xf7), DAT(0x65),
		 DAT(0xff),
	CMD(0xef), DAT(0x10), DAT(0x0d), DAT(0x04), DAT(0x08), DAT(0x3f),
		 DAT(0x1f),
	CMD(0x35), DAT(0x00),
	CMD(0x3a), DAT(0x66),
	CMD(0x11),
};

static void send9(struct hiby_panel *p, const u16 *seq, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		if (seq[i] & 0x8000)
			msleep(seq[i] & 0x7fff);
		else
			spi_write9(p, seq[i]);
	}
}

/* --- power ------------------------------------------------------------- */

static int supply_set(struct hiby_panel *p, struct regulator *reg, bool on)
{
	int ret;

	if (!reg)
		return 0;
	ret = on ? regulator_enable(reg) : regulator_disable(reg);
	if (ret)
		dev_err(p->dev, "supply %s: %d\n", on ? "on" : "off", ret);
	return ret;
}

static void pins_select(struct hiby_panel *p, struct pinctrl_state *state)
{
	if (!IS_ERR_OR_NULL(p->pinctrl) && !IS_ERR_OR_NULL(state))
		pinctrl_select_state(p->pinctrl, state);
}

/* Reset pulse: high 50 ms (R3 Pro II: 5), low 50 ms, high, 50 ms (30) */
static void panel_reset(struct hiby_panel *p)
{
	bool r1 = p->model == PANEL_R1;

	gpiod_set_value(p->reset, 1);
	msleep(r1 ? 50 : 5);
	gpiod_set_value(p->reset, 0);
	msleep(50);
	gpiod_set_value(p->reset, 1);
	msleep(r1 ? 50 : 30);
}

static void spi_lines_low(struct hiby_panel *p)
{
	gpiod_set_value(p->mosi, 0);
	gpiod_set_value(p->sck, 0);
	gpiod_set_value(p->cs, 0);
}

/*
 * When the LG35583 may have its supplies again. On the boot-time clock, which
 * runs through a suspend. The boot loader turned the panel off before it
 * started Linux; if not, hiby_panel_probe() finds the supplies on. Not in
 * struct hiby_panel, to hold for a second probe too.
 */
static ktime_t lg35583_ready = LG35583_MIN_OFF_MS * NSEC_PER_MSEC;

/* VCC and VCCIO off in one write to the PMIC, and the off time starts */
static int lg35583_supplies_off(struct hiby_panel *p)
{
	int ret = 0, tries;

	if (!p->supplies_on)
		return 0;

	for (tries = 0; tries < 3; tries++) {
		if (tries)
			usleep_range(1000, 2000);
		ret = axp2101_disable_bldo_pair(p->vcc, p->vccio);
		if (!ret)
			break;
	}
	if (ret) {
		dev_err(p->dev, "supplies off: %d\n", ret);
		return ret;
	}
	p->supplies_on = false;
	lg35583_ready = ktime_add_ms(ktime_get_boottime(), LG35583_MIN_OFF_MS);
	return 0;
}

/* VCCIO, CS high, VCC, 1 ms, then reset and the set-up */
static int lg35583_power_on(struct hiby_panel *p)
{
	s64 wait;
	int ret;

	/* still on: the boot loader left them so, or the last cut failed */
	ret = lg35583_supplies_off(p);
	if (ret)
		return ret;
	while ((wait = ktime_us_delta(lg35583_ready, ktime_get_boottime())) > 0)
		fsleep(wait);

	pins_select(p, p->pins_sleep);
	ret = supply_set(p, p->vccio, true);
	if (ret)
		return ret;
	gpiod_set_value(p->cs, 1);
	ret = supply_set(p, p->vcc, true);
	if (ret) {
		gpiod_set_value(p->cs, 0);
		supply_set(p, p->vccio, false);
		lg35583_ready = ktime_add_ms(ktime_get_boottime(),
					     LG35583_MIN_OFF_MS);
		return ret;
	}
	p->supplies_on = p->vcc && p->vccio;
	usleep_range(1000, 2000);
	panel_reset(p);

	lg35583_init(p);
	pins_select(p, p->pins_default);
	return 0;
}

/* The bus low, Display Off, Sleep In, reset and CS low, both supplies */
static void lg35583_power_off(struct hiby_panel *p)
{
	pins_select(p, p->pins_sleep);
	lg_writecomm(p, 0x2800);
	usleep_range(1000, 2000);
	lg_writecomm(p, 0x1000);
	usleep_range(1000, 2000);
	gpiod_set_value(p->reset, 0);
	gpiod_set_value(p->cs, 0);
	lg35583_supplies_off(p);
	spi_lines_low(p);
}

/* CS high, VCCIO, 5 ms, VCC, 5 ms, reset, the set-up */
static int st7701s_power_on(struct hiby_panel *p)
{
	int ret;

	gpiod_set_value(p->cs, 1);
	ret = supply_set(p, p->vccio, true);
	if (ret)
		return ret;
	msleep(5);
	ret = supply_set(p, p->vcc, true);
	if (ret) {
		supply_set(p, p->vccio, false);
		return ret;
	}
	msleep(5);
	panel_reset(p);

	if (p->model == PANEL_R3PROII) {
		send9(p, r3proii_init_seq, ARRAY_SIZE(r3proii_init_seq));
		msleep(120);
		spi_write9(p, CMD(0x29));
	} else {
		send9(p, r1_st7701s_init_seq, ARRAY_SIZE(r1_st7701s_init_seq));
	}
	pins_select(p, p->pins_default);
	return 0;
}

/* Reset low, VCCIO, VCC: no commands */
static void st7701s_power_off(struct hiby_panel *p)
{
	pins_select(p, p->pins_sleep);
	gpiod_set_value(p->reset, 0);
	supply_set(p, p->vccio, false);
	supply_set(p, p->vcc, false);
	spi_lines_low(p);
}

static int hiby_panel_power_on(struct hiby_panel *p)
{
	return p->st7701s ? st7701s_power_on(p) : lg35583_power_on(p);
}

static void hiby_panel_power_off(struct hiby_panel *p)
{
	if (p->st7701s)
		st7701s_power_off(p);
	else
		lg35583_power_off(p);
}

/* R1, supplies up: Display Off, a frame, Sleep In, the LCD bus low */
static void r1_sleep(struct hiby_panel *p)
{
	if (p->st7701s) {
		spi_write9(p, CMD(0x28));
		msleep(20);
		spi_write9(p, CMD(0x10));
	} else {
		lg_writecomm(p, 0x2800);
		msleep(20);
		lg_writecomm(p, 0x1000);
	}
	msleep(5);
	pins_select(p, p->pins_sleep);
	p->asleep_since = jiffies;
}

/*
 * R1 out of r1_sleep(): the LCD bus back first, then Sleep Out, the
 * set-up's own wait after it, and Display On. The registers kept their
 * values through the sleep.
 */
static void r1_wake(struct hiby_panel *p)
{
	unsigned long ready = p->asleep_since + msecs_to_jiffies(SLEEP_IN_OUT_MS);

	if (time_before(jiffies, ready))
		msleep(jiffies_to_msecs(ready - jiffies));

	pins_select(p, p->pins_default);
	if (p->st7701s) {
		spi_write9(p, CMD(0x11));
		msleep(120);
		spi_write9(p, CMD(0x29));
	} else {
		lg_writecomm(p, 0x1100);
		msleep(130);
		lg_writecomm(p, 0x2900);
		lg_writecomm(p, 0x2c00);
	}
}

#define POWER_IS_ON(pwr)	((pwr) <= FB_BLANK_NORMAL)

/*
 * The panel owns its backlight (the DT's "backlight" phandle), as panels do
 * in mainline: out before the panel powers down, whoever asks for it -- the
 * framebuffer's blank, a suspend, the shutdown -- so nothing lit shows the
 * picture breaking up as the pixel clock stops and the supplies go; and on
 * only once the panel is up. With that phandle pwm-backlight probes with
 * its power property off unless the PWM was already running, and only
 * backlight_enable() turns it on: the core's FB_EVENT_BLANK handler just
 * toggles the blank bit. The level stays whatever was last written.
 */
static int panel_power(struct hiby_panel *p, int power, bool may_sleep)
{
	int ret = 0;

	may_sleep = may_sleep && p->model == PANEL_R1;

	mutex_lock(&p->lock);
	if (POWER_IS_ON(power) && p->shut_down) {
		ret = -ESHUTDOWN;
	} else if (POWER_IS_ON(power) && !POWER_IS_ON(p->power)) {
		if (p->asleep) {
			r1_wake(p);
			p->asleep = false;
		} else {
			ret = hiby_panel_power_on(p);
		}
		if (!ret)
			backlight_enable(p->backlight);
	} else if (!POWER_IS_ON(power) && POWER_IS_ON(p->power)) {
		backlight_disable(p->backlight);
		if (may_sleep) {
			r1_sleep(p);
			p->asleep = true;
		} else {
			hiby_panel_power_off(p);
		}
	} else if (!POWER_IS_ON(power) && p->asleep && !may_sleep) {
		/* asleep, and now a suspend or the shutdown: all the way down */
		hiby_panel_power_off(p);
		p->asleep = false;
	}
	if (!ret)
		p->power = power;
	mutex_unlock(&p->lock);
	return ret;
}

/* The lcd_power node, the suspend and the shutdown: on, or powered down */
static int hiby_panel_set_power(struct lcd_device *lcd, int power)
{
	return panel_power(lcd_get_data(lcd), power, false);
}

static int hiby_panel_get_power(struct lcd_device *lcd)
{
	struct hiby_panel *p = lcd_get_data(lcd);

	return p->power;
}

/*
 * The framebuffer powers the panel itself (hiby_panel_blank), so the lcd
 * class's blank call (fb_blank() -> lcd_notify_blank_all(), after the
 * backlight's) must not: the backlight would light the panel during its
 * ~300 ms power-up. The lcd_power node still works through set_power.
 */
static bool hiby_panel_controls_device(struct lcd_device *lcd,
				       struct device *display_dev)
{
	return false;
}

static struct lcd_ops hiby_panel_lcd_ops = {
	.set_power = hiby_panel_set_power,
	.get_power = hiby_panel_get_power,
	.controls_device = hiby_panel_controls_device,
};

/* --- the Ingenic framebuffer side --------------------------------------- */

/*
 * The controller only reads these; enable being set selects its RDMA
 * output, as for the other X1600 RGB panels.
 */
static void hiby_panel_enable(struct lcd_panel *panel)
{
}

static void hiby_panel_disable(struct lcd_panel *panel)
{
}

/* From inside ingenicfb's fb_blank, before the backlight hears of it */
static void hiby_panel_blank(struct lcd_panel *panel, int blank_mode)
{
	struct hiby_panel *p = container_of(panel, struct hiby_panel,
					    lcd_panel);

	panel_power(p, blank_mode, READ_ONCE(blank_sleep));
}

static struct lcd_panel_ops hiby_panel_ops = {
	.enable = (void *)hiby_panel_enable,
	.disable = (void *)hiby_panel_disable,
	.blank = (void *)hiby_panel_blank,
};

/*
 * Timings from the stock panel modules' lcdc_data; refresh 0 makes the
 * framebuffer take the pixel clock as given and work out the rate.
 */
static struct fb_videomode r1_modes[] = {
	{
		.name		= "hiby-r1",
		.xres		= 480,
		.yres		= 800,
		.pixclock	= KHZ2PICOS(28304),	/* 62 Hz, 552 x 827 */
		.left_margin	= 24,
		.right_margin	= 24,
		.hsync_len	= 24,
		.upper_margin	= 8,
		.lower_margin	= 14,
		.vsync_len	= 5,
		.vmode		= FB_VMODE_NONINTERLACED,
	},
};

static struct fb_videomode r3proii_modes[] = {
	{
		.name		= "hiby-r3proii",
		.xres		= 480,
		.yres		= 720,
		.pixclock	= KHZ2PICOS(30634),	/* 62 Hz, 610 x 810 */
		.left_margin	= 40,
		.right_margin	= 80,
		.hsync_len	= 10,
		.upper_margin	= 40,
		.lower_margin	= 40,
		.vsync_len	= 10,
		.vmode		= FB_VMODE_NONINTERLACED,
	},
};

/*
 * Parallel 24-bit bus of which the panels see the top 6 bits of each
 * colour (RGB666 wiring), data on the rising edge. The R1's panel takes
 * the colours in BGR order (soc_fb color order 2), the R3 Pro II's in RGB.
 */
static struct tft_config r1_tft_cfg = {
	.color_even	= TFT_LCD_COLOR_EVEN_BGR,
	.color_odd	= TFT_LCD_COLOR_ODD_BGR,
	.mode		= TFT_LCD_MODE_PARALLEL_888,
};

static struct tft_config r3proii_tft_cfg = {
	.color_even	= TFT_LCD_COLOR_EVEN_RGB,
	.color_odd	= TFT_LCD_COLOR_ODD_RGB,
	.mode		= TFT_LCD_MODE_PARALLEL_888,
};

static void hiby_panel_fill(struct hiby_panel *p)
{
	struct lcd_panel *lp = &p->lcd_panel;

	if (p->model == PANEL_R3PROII) {
		lp->name = "hiby-r3proii";
		lp->modes = r3proii_modes;
		lp->num_modes = ARRAY_SIZE(r3proii_modes);
		lp->tft_config = &r3proii_tft_cfg;
	} else {
		lp->name = "hiby-r1";
		lp->modes = r1_modes;
		lp->num_modes = ARRAY_SIZE(r1_modes);
		lp->tft_config = &r1_tft_cfg;
	}
	lp->lcd_type = LCD_TYPE_TFT;
	lp->bpp = 32;
	lp->ops = &hiby_panel_ops;
}

/* --- probe ------------------------------------------------------------- */

static struct regulator *get_supply(struct device *dev, const char *id)
{
	struct regulator *reg = devm_regulator_get_optional(dev, id);

	if (IS_ERR(reg) && PTR_ERR(reg) == -ENODEV)
		return NULL;
	return reg;
}

/* R1: which panel, from "hiby,panel-ic" or the ID voltage */
static int r1_detect(struct hiby_panel *p)
{
	struct device_node *np = p->dev->of_node;
	const char *ic;
	u32 channel;
	int mv;

	if (!of_property_read_string(np, "hiby,panel-ic", &ic)) {
		p->st7701s = !strcmp(ic, "st7701s");
		dev_info(p->dev, "panel %s (device tree)\n",
			 p->st7701s ? "ST7701S" : "LG35583");
		return 0;
	}

	if (of_property_read_u32(np, "hiby,id-adc-channel", &channel)) {
		dev_warn(p->dev, "no panel ID channel, taking the LG35583\n");
		return 0;
	}
	mv = ingenic_adc_aux_read_mv(channel);
	if (mv == -EPROBE_DEFER)
		return mv;
	if (mv < 0) {
		dev_warn(p->dev, "panel ID: %d, taking the LG35583\n", mv);
		return 0;
	}
	p->st7701s = mv >= LCD_ID_ST7701S_MV;
	dev_info(p->dev, "panel ID %d mV: %s\n", mv,
		 p->st7701s ? "ST7701S" : "LG35583");
	return 0;
}

/*
 * R1: the supplies' voltage for the panel found, and whether the boot loader
 * left them on. An LG35583 then gets its whole off time before the power-up,
 * which takes them as its own to switch off.
 */
static void r1_setup_supplies(struct hiby_panel *p)
{
	int uv = p->st7701s ? R1_ST7701S_UV : LG35583_UV;
	int ret;

	if (!p->vcc || !p->vccio)
		return;

	ret = regulator_set_voltage(p->vccio, uv, uv);
	if (!ret)
		ret = regulator_set_voltage(p->vcc, uv, uv);
	if (ret)
		dev_warn(p->dev, "supplies not set to %d uV: %d\n", uv, ret);

	if (p->st7701s || (regulator_is_enabled(p->vccio) <= 0 &&
			   regulator_is_enabled(p->vcc) <= 0))
		return;
	if (supply_set(p, p->vccio, true))
		return;
	if (supply_set(p, p->vcc, true)) {
		supply_set(p, p->vccio, false);
		return;
	}
	p->supplies_on = true;
}

static int hiby_panel_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hiby_panel *p;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	p->model = (enum hiby_panel_model)of_device_get_match_data(dev);
	mutex_init(&p->lock);
	platform_set_drvdata(pdev, p);

	/* all low until the power-up sequence: the panel has no supplies yet */
	p->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(p->reset))
		return dev_err_probe(dev, PTR_ERR(p->reset), "reset gpio\n");
	p->cs = devm_gpiod_get(dev, "spi-cs", GPIOD_OUT_LOW);
	if (IS_ERR(p->cs))
		return dev_err_probe(dev, PTR_ERR(p->cs), "cs gpio\n");
	p->sck = devm_gpiod_get(dev, "spi-sck", GPIOD_OUT_LOW);
	if (IS_ERR(p->sck))
		return dev_err_probe(dev, PTR_ERR(p->sck), "sck gpio\n");
	p->mosi = devm_gpiod_get(dev, "spi-mosi", GPIOD_OUT_LOW);
	if (IS_ERR(p->mosi))
		return dev_err_probe(dev, PTR_ERR(p->mosi), "mosi gpio\n");

	p->vcc = get_supply(dev, "vcc");
	if (IS_ERR(p->vcc))
		return dev_err_probe(dev, PTR_ERR(p->vcc), "vcc supply\n");
	p->vccio = get_supply(dev, "vccio");
	if (IS_ERR(p->vccio))
		return dev_err_probe(dev, PTR_ERR(p->vccio), "vccio supply\n");
	if (!p->vcc || !p->vccio)
		dev_info(dev, "no panel supplies: relying on the boot loader\n");

	/* "default": the LCD pins; "sleep": low (R3 Pro II: the pixel clock) */
	p->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(p->pinctrl)) {
		p->pins_default = pinctrl_lookup_state(p->pinctrl, "default");
		p->pins_sleep = pinctrl_lookup_state(p->pinctrl, "sleep");
	}

	if (p->model == PANEL_R1) {
		ret = r1_detect(p);
		if (ret)
			return ret;
	} else {
		p->st7701s = true;
	}

	p->backlight = devm_of_find_backlight(dev);
	if (IS_ERR(p->backlight))
		return dev_err_probe(dev, PTR_ERR(p->backlight), "backlight\n");

	if (p->model == PANEL_R1)
		r1_setup_supplies(p);

	hiby_panel_fill(p);

	p->lcd = devm_lcd_device_register(dev, "panel_lcd", dev, p,
					  &hiby_panel_lcd_ops);
	if (IS_ERR(p->lcd))
		return dev_err_probe(dev, PTR_ERR(p->lcd), "lcd device\n");

	p->power = FB_BLANK_POWERDOWN;
	ret = hiby_panel_set_power(p->lcd, FB_BLANK_UNBLANK);
	if (ret)
		return ret;

	ret = ingenicfb_register_panel(&p->lcd_panel);
	if (ret) {
		hiby_panel_set_power(p->lcd, FB_BLANK_POWERDOWN);
		return dev_err_probe(dev, ret, "registering with ingenicfb\n");
	}
	return 0;
}

static void hiby_panel_remove(struct platform_device *pdev)
{
	struct hiby_panel *p = platform_get_drvdata(pdev);

	hiby_panel_set_power(p->lcd, FB_BLANK_POWERDOWN);
}

/*
 * Halt and power-off turn the panel off, and nothing turns it on again
 * (soc_fb's reboot notifier in firmware 2.1); here a reboot does too.
 */
static void hiby_panel_shutdown(struct platform_device *pdev)
{
	struct hiby_panel *p = platform_get_drvdata(pdev);

	if (p && p->lcd) {
		mutex_lock(&p->lock);
		p->shut_down = true;
		mutex_unlock(&p->lock);
		hiby_panel_set_power(p->lcd, FB_BLANK_POWERDOWN);
	}
}

static int hiby_panel_suspend(struct device *dev)
{
	struct hiby_panel *p = dev_get_drvdata(dev);

	/* a panel the framebuffer blanked stays off across the suspend */
	p->power_at_suspend = p->power;
	return hiby_panel_set_power(p->lcd, FB_BLANK_POWERDOWN);
}

static int hiby_panel_resume(struct device *dev)
{
	struct hiby_panel *p = dev_get_drvdata(dev);

	return hiby_panel_set_power(p->lcd, p->power_at_suspend);
}

static DEFINE_SIMPLE_DEV_PM_OPS(hiby_panel_pm_ops, hiby_panel_suspend,
				hiby_panel_resume);

static const struct of_device_id hiby_panel_of_match[] = {
	{ .compatible = "hiby,r1-panel", .data = (void *)PANEL_R1 },
	{ .compatible = "hiby,r3proii-panel", .data = (void *)PANEL_R3PROII },
	{ }
};
MODULE_DEVICE_TABLE(of, hiby_panel_of_match);

static struct platform_driver hiby_panel_driver = {
	.probe		= hiby_panel_probe,
	.remove		= hiby_panel_remove,
	.shutdown	= hiby_panel_shutdown,
	.driver		= {
		.name		= "hiby-panel",
		.of_match_table	= hiby_panel_of_match,
		.pm		= pm_sleep_ptr(&hiby_panel_pm_ops),
	},
};
module_platform_driver(hiby_panel_driver);

MODULE_DESCRIPTION("HiBy R1 and R3 Pro II LCD panels");
MODULE_LICENSE("GPL");
