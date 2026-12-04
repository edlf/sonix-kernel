// SPDX-License-Identifier: GPL-2.0
//
// axp2101 -- the X-Powers AXP2101 power management IC of the HiBy R1 and
// R3 Pro II: its regulators, the battery charger and fuel gauge, and power
// off.
//
// A port of the 4.4 kernel's open axp2101 module (Sonix) to the device tree:
//
//   compatible = "x-powers,axp2101";  reg = <0x34>;
//
//   regulators { dcdc1 ... dcdc5, aldo1 ... aldo4, bldo1, bldo2, dldo1,
//                dldo2, cpusldo }
//        standard regulator nodes; a rail without a node is left as the
//        boot loader set it (the core has no constraints to change it with)
//
//   x-powers,charge-voltage-mv     end of charge voltage (4000 to 4400)
//   x-powers,charge-term-current-ma
//                                  charge termination current (default 100)
//   x-powers,dcdc3-forced-pwm      DCDC3 in PWM mode while the system runs
//   x-powers,dcdc4-by-soc-id       DCDC4 set from the SoC ID in the efuse:
//                                  1.8 V on an X1600EN or HN, 1.2 V on an
//                                  X1600E; an unknown ID or a failed read
//                                  leaves it as it is
//
// As on 4.4, the SoC ID is in /sys/module/axp2101/parameters/detected_soc_id
// (and detected_soc_id_valid), for the stock r1_wireless_select.sh, and the
// power supplies are "axp_battery", "usb" and "ac". The battery has the
// "charger" file (0 sets the charge current to 0 mA).
//
// The interrupt is not used: the state is polled every 500 ms, as on 4.4.

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/workqueue.h>

// Registers.
#define AXP_STATUS1		0x00	// bit 5 VBUS good, bit 3 battery present
#define AXP_STATUS2		0x01	// bits 6..5 current direction, 2..0 charging state
#define AXP_CHIP_ID		0x03
#define AXP_COMM_CFG		0x10	// bit 3 PWROK low restarts, bit 2 16 s power key off, bit 0 power off
#define AXP_BATFET_CTRL		0x12
#define AXP_IIN_LIM		0x16	// input current limit, bits 2..0
#define AXP_GAUGE_RESET		0x17	// bit 2 resets the fuel gauge
#define AXP_MODULE_EN		0x18	// bit 1 charges the battery
#define AXP_LOW_WARN		0x1a	// battery low warning levels: 7..4 level 1 (5 + N %), 3..0 level 2
#define AXP_PWROFF_EN		0x22	// bit 2 powers off at die over-temperature
#define AXP_VOFF		0x24	// power off voltage, 2.6 V + N * 0.1 V
#define AXP_PWROK_SEQ		0x25	// bits 1..0 PWROK delay
#define AXP_IRQ_LEVEL		0x27	// bits 1..0 power key press that turns the PMIC on
#define AXP_ADC_EN		0x30	// 2 bytes
#define AXP_VBAT_H		0x34	// battery voltage, 14 bits, mV
#define AXP_TS_H		0x36	// TS pin voltage, 14 bits
#define AXP_TDIE_H		0x3c	// die temperature, 2 bytes
#define AXP_TS_CTRL		0x50
#define AXP_TS_VLTF_CHG		0x54	// TS cold threshold while charging
#define AXP_TS_VHTF_CHG		0x55	// TS hot threshold while charging
#define AXP_IPRECHG		0x61	// precharge current, 25 mA steps
#define AXP_ICC			0x62	// constant charge current, bits 4..0
#define AXP_ITERM		0x63	// bit 4 termination on, bits 3..0 current, 25 mA steps
#define AXP_CV			0x64	// end of charge voltage, bits 2..0
#define AXP_BAT_DET		0x68
#define AXP_CHGLED		0x69	// bit 0 CHGLED on, bits 2..1 its function
#define AXP_BTN_CHG_CV		0x6a	// coin cell charge voltage, bits 2..0
#define AXP_DCDC_EN		0x80
#define AXP_DCDC_PWM		0x81	// bit 4 keeps DCDC3 in PWM
#define AXP_DCDC1_V		0x82
#define AXP_DCDC2_V		0x83
#define AXP_DCDC3_V		0x84
#define AXP_DCDC4_V		0x85
#define AXP_DCDC5_V		0x86
#define AXP_LDO_EN0		0x90
#define AXP_LDO_EN1		0x91
#define AXP_ALDO1_V		0x92
#define AXP_ALDO2_V		0x93
#define AXP_ALDO3_V		0x94
#define AXP_ALDO4_V		0x95
#define AXP_BLDO1_V		0x96
#define AXP_BLDO2_V		0x97
#define AXP_CPUSLDO_V		0x98
#define AXP_DLDO1_V		0x99
#define AXP_DLDO2_V		0x9a
#define AXP_BROM		0xa1	// the gauge's battery model, written one byte at a time
#define AXP_GAUGE_CFG		0xa2	// bit 0 opens the model for writing, bit 4 runs it from SRAM
#define AXP_SOC			0xa4	// battery level, %
#define AXP_TTE			0xa6	// time to empty, 2 bytes, minutes
#define AXP_TTF			0xa8	// time to full, 2 bytes, minutes

#define STATUS1_VBUS_GOOD	BIT(5)
#define STATUS1_BAT_PRESENT	BIT(3)
#define MODULE_EN_CHARGE	BIT(1)
#define GAUGE_CFG_BROM		BIT(0)
#define GAUGE_CFG_SRAM		BIT(4)

#define AXP2101_CHIP_A		0x47	// REG03h with bits 5..4 cleared
#define AXP2101_CHIP_B		0x4a

#define AXP_ICC_MAX_MA		1000	// REG62h 16; 17 to 31 are reserved
#define AXP_IIN_MAX_SEL		5	// 2000 mA; 6 and 7 are reserved

// What the stock axp2101.sh and the 4.4 module set.
#define CHARGE_CURRENT_MA	780
#define SHUTDOWN_CURRENT_MA	780
#define INPUT_LIMIT_MA		500
#define PWRON_TIME_MS		1000

// Fixed values the properties report, as on 4.4.
#define BAT_ENERGY_FULL_DESIGN	1600
#define BAT_VOLTAGE_MAX_DESIGN	4350000
#define BAT_VOLTAGE_MIN_DESIGN	3400000
#define BAT_CURRENT_NOW		200000
#define BAT_TEMP_ALERT_MIN	85
#define AC_VOLTAGE_NOW		4600
#define AC_CURRENT_NOW		1200
#define USB_VOLTAGE_NOW		4400
#define LOW_WARN1		15	// percent
#define LOW_WARN2		0

#define POLL_MS			500
#define PLUG_SETTLE		10	// polls on VBUS before the charge current is set (5 s)

// The battery check: what the work does on its next run.
enum {
	CHECK_START,		// requeue
	CHECK_ENABLE,		// reset the gauge, enable charging
	CHECK_RUN,		// follow the battery
};

// --- the SoC ID --------------------------------------------------------------

static unsigned int detected_soc_id;
static bool detected_soc_id_valid;
module_param(detected_soc_id, uint, 0444);
module_param(detected_soc_id_valid, bool, 0444);

// The SoC ID in the efuse, as the vendor module reads it: 3 bytes from byte
// 0x2b, the ID in the low 16 bits of the first data word.
#define EFUSE_CTRL		0x00
#define EFUSE_CFG		0x04
#define EFUSE_STATE		0x08
#define EFUSE_DATA0		0x0c
#define EFUSE_CFG_SOC_ID	0x00250000	// read timings
#define EFUSE_CTRL_SOC_ID	((0x2b << 21) | (2 << 16) | BIT(0))
#define EFUSE_STATE_RD_DONE	BIT(0)
#define EFUSE_POLLS		100000

#define SOC_ID_X1600E		0x0a00
#define SOC_ID_X1600EN		0x4a00
#define SOC_ID_X1600HN		0x4900

// DCDC4 selectors: 0.5 V + 10 mV steps to 0x46, then 1.22 V + 20 mV steps.
#define DCDC4_SEL_1V2		0x46
#define DCDC4_SEL_1V8		0x64

static int axp_read_soc_id(unsigned int *id)
{
	struct device_node *np;
	void __iomem *base;
	struct clk *clk;
	int ret, n;

	np = of_find_compatible_node(NULL, NULL, "ingenic,x1600-efuse");
	if (!np)
		return -ENODEV;
	base = of_iomap(np, 0);
	of_node_put(np);
	if (!base)
		return -ENOMEM;

	clk = clk_get(NULL, "gate_efuse");
	if (IS_ERR(clk)) {
		ret = PTR_ERR(clk);
		goto unmap;
	}
	ret = clk_prepare_enable(clk);
	if (ret)
		goto put;

	writel(EFUSE_CFG_SOC_ID, base + EFUSE_CFG);
	writel(0, base + EFUSE_CTRL);
	writel(0, base + EFUSE_STATE);
	writel(EFUSE_CTRL_SOC_ID, base + EFUSE_CTRL);
	ret = -ETIMEDOUT;
	for (n = EFUSE_POLLS; n; n--) {
		if (readl(base + EFUSE_STATE) & EFUSE_STATE_RD_DONE) {
			*id = readl(base + EFUSE_DATA0) & 0xffff;
			ret = 0;
			break;
		}
		udelay(1);
	}
	writel(0, base + EFUSE_CTRL);
	writel(0, base + EFUSE_STATE);
	clk_disable_unprepare(clk);
put:
	clk_put(clk);
unmap:
	iounmap(base);
	return ret;
}

// Reads the SoC ID for detected_soc_id and, with x-powers,dcdc4-by-soc-id,
// sets DCDC4 from it. Unlike 4.4, an unknown ID or a failed read leaves DCDC4
// as the boot loader set it rather than at 1.2 V.
static void axp_soc_id(struct device *dev, struct regmap *map, bool set_dcdc4)
{
	unsigned int id = 0, sel;
	const char *soc;
	int ret;

	ret = axp_read_soc_id(&id);
	if (ret) {
		dev_warn(dev, "SoC ID not read (%d), DCDC4 left as it is\n", ret);
		return;
	}
	detected_soc_id = id;
	detected_soc_id_valid = true;

	switch (id) {
	case SOC_ID_X1600E:
		soc = "X1600E";
		sel = DCDC4_SEL_1V2;
		break;
	case SOC_ID_X1600EN:
		soc = "X1600EN";
		sel = DCDC4_SEL_1V8;
		break;
	case SOC_ID_X1600HN:
		soc = "X1600HN";
		sel = DCDC4_SEL_1V8;
		break;
	default:
		dev_warn(dev, "unknown SoC ID 0x%04x, DCDC4 left as it is\n", id);
		return;
	}

	if (!set_dcdc4) {
		dev_info(dev, "SoC %s (0x%04x)\n", soc, id);
		return;
	}
	regmap_update_bits(map, AXP_DCDC4_V, 0x7f, sel);
	dev_info(dev, "SoC %s (0x%04x), DCDC4 %s V\n", soc, id,
		 sel == DCDC4_SEL_1V8 ? "1.8" : "1.2");
}

// --- the regulators ----------------------------------------------------------

static const struct regulator_ops axp2101_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
};

static const struct regulator_ops axp2101_ops_range = {
	.list_voltage = regulator_list_voltage_linear_range,
	.map_voltage = regulator_map_voltage_linear_range,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
};

static const struct linear_range axp2101_dcdc2_ranges[] = {
	REGULATOR_LINEAR_RANGE(500000, 0x00, 0x46, 10000),
	REGULATOR_LINEAR_RANGE(1220000, 0x47, 0x57, 20000),
};

static const struct linear_range axp2101_dcdc3_ranges[] = {
	REGULATOR_LINEAR_RANGE(500000, 0x00, 0x46, 10000),
	REGULATOR_LINEAR_RANGE(1220000, 0x47, 0x57, 20000),
	REGULATOR_LINEAR_RANGE(1600000, 0x58, 0x6a, 100000),
};

static const struct linear_range axp2101_dcdc4_ranges[] = {
	REGULATOR_LINEAR_RANGE(500000, 0x00, 0x46, 10000),
	REGULATOR_LINEAR_RANGE(1220000, 0x47, 0x66, 20000),
};

static const struct linear_range axp2101_dcdc5_ranges[] = {
	REGULATOR_LINEAR_RANGE(1400000, 0x00, 0x17, 100000),
	REGULATOR_LINEAR_RANGE(1200000, 0x19, 0x19, 0),
};

enum {
	AXP_DCDC1, AXP_DCDC2, AXP_DCDC3, AXP_DCDC4, AXP_DCDC5,
	AXP_ALDO1, AXP_ALDO2, AXP_ALDO3, AXP_ALDO4,
	AXP_BLDO1, AXP_BLDO2,
	AXP_DLDO1, AXP_DLDO2, AXP_CPUSLDO,
	AXP2101_NR_RAILS,
};

#define AXP_DESC_COMMON(_id, _name)			\
	.name = (_name),				\
	.of_match = of_match_ptr(_name),		\
	.regulators_node = of_match_ptr("regulators"),	\
	.type = REGULATOR_VOLTAGE,			\
	.id = (_id),					\
	.owner = THIS_MODULE

#define AXP_DESC(_id, _name, _min, _step, _n, _vreg, _vmask, _ereg, _emask)	\
	[_id] = {								\
		AXP_DESC_COMMON(_id, _name),					\
		.n_voltages = (_n),						\
		.min_uV = (_min),						\
		.uV_step = (_step),						\
		.vsel_reg = (_vreg),						\
		.vsel_mask = (_vmask),						\
		.enable_reg = (_ereg),						\
		.enable_mask = (_emask),					\
		.ops = &axp2101_ops,						\
	}

#define AXP_DESC_RANGES(_id, _name, _ranges, _n, _vreg, _vmask, _ereg, _emask)	\
	[_id] = {								\
		AXP_DESC_COMMON(_id, _name),					\
		.n_voltages = (_n),						\
		.vsel_reg = (_vreg),						\
		.vsel_mask = (_vmask),						\
		.enable_reg = (_ereg),						\
		.enable_mask = (_emask),					\
		.linear_ranges = (_ranges),					\
		.n_linear_ranges = ARRAY_SIZE(_ranges),				\
		.ops = &axp2101_ops_range,					\
	}

// dldo1 stops at 3.3 V, selector 28; 29 to 31 are reserved.
static const struct regulator_desc axp2101_regulators[AXP2101_NR_RAILS] = {
	AXP_DESC(AXP_DCDC1, "dcdc1", 1500000, 100000, 20, AXP_DCDC1_V, 0x1f, AXP_DCDC_EN, BIT(0)),
	AXP_DESC_RANGES(AXP_DCDC2, "dcdc2", axp2101_dcdc2_ranges, 0x58, AXP_DCDC2_V, 0x7f,
			AXP_DCDC_EN, BIT(1)),
	AXP_DESC_RANGES(AXP_DCDC3, "dcdc3", axp2101_dcdc3_ranges, 0x6b, AXP_DCDC3_V, 0x7f,
			AXP_DCDC_EN, BIT(2)),
	AXP_DESC_RANGES(AXP_DCDC4, "dcdc4", axp2101_dcdc4_ranges, 0x67, AXP_DCDC4_V, 0x7f,
			AXP_DCDC_EN, BIT(3)),
	AXP_DESC_RANGES(AXP_DCDC5, "dcdc5", axp2101_dcdc5_ranges, 0x1a, AXP_DCDC5_V, 0x1f,
			AXP_DCDC_EN, BIT(4)),
	AXP_DESC(AXP_ALDO1, "aldo1", 500000, 100000, 31, AXP_ALDO1_V, 0x1f, AXP_LDO_EN0, BIT(0)),
	AXP_DESC(AXP_ALDO2, "aldo2", 500000, 100000, 31, AXP_ALDO2_V, 0x1f, AXP_LDO_EN0, BIT(1)),
	AXP_DESC(AXP_ALDO3, "aldo3", 500000, 100000, 31, AXP_ALDO3_V, 0x1f, AXP_LDO_EN0, BIT(2)),
	AXP_DESC(AXP_ALDO4, "aldo4", 500000, 100000, 31, AXP_ALDO4_V, 0x1f, AXP_LDO_EN0, BIT(3)),
	AXP_DESC(AXP_BLDO1, "bldo1", 500000, 100000, 31, AXP_BLDO1_V, 0x1f, AXP_LDO_EN0, BIT(4)),
	AXP_DESC(AXP_BLDO2, "bldo2", 500000, 100000, 31, AXP_BLDO2_V, 0x1f, AXP_LDO_EN0, BIT(5)),
	AXP_DESC(AXP_DLDO1, "dldo1", 500000, 100000, 29, AXP_DLDO1_V, 0x1f, AXP_LDO_EN0, BIT(7)),
	AXP_DESC(AXP_DLDO2, "dldo2", 500000, 50000, 19, AXP_DLDO2_V, 0x1f, AXP_LDO_EN1, BIT(0)),
	AXP_DESC(AXP_CPUSLDO, "cpusldo", 500000, 50000, 19, AXP_CPUSLDO_V, 0x1f, AXP_LDO_EN0, BIT(6)),
};

// --- the charger and fuel gauge ---------------------------------------------

struct axp2101 {
	struct device *dev;
	struct regmap *regmap;
	struct mutex lock;		// charge_blocked and the enable bit
	bool chip_b;			// REG03h 0x4a: battery presence from REG00h

	int charge_current;		// mA, constant_charge_current_max
	int input_limit;		// mA, charge_control_limit_max
	bool charge_blocked;		// charge_control_limit_max = 100
	bool charging_off;		// "charger" = 0
	bool dcdc3_pwm;
	unsigned int cv_sel;		// REG64h, x-powers,charge-voltage-mv

	u16 vbat;			// mV, the last voltage in range
	u8 soc;				// percent
	u8 warn_level;			// REG1Ah bits 7..4

	u8 usb_online;
	u8 plug_count;			// polls on VBUS, up to PLUG_SETTLE

	struct power_supply *bat;
	struct power_supply *ac;
	struct power_supply *usb;

	struct delayed_work work;
	int check;			// CHECK_*
	int present;			// a battery is there
	int full;			// charging done for more than a second
	ktime_t full_last;
	int gauge_ok;			// the gauge has run with its model
	ktime_t present_changed;
	bool vbat_ok[3];
	unsigned int vbat_index;
};

static const u8 axp2101_model[128] = {
	0x01, 0xf5, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x1e, 0x32, 0x01, 0x14, 0x04, 0xd8, 0x04,
	0x74, 0xfd, 0x58, 0x0b, 0xb3, 0x10, 0x3f, 0xfb, 0xc8, 0x00, 0xbe, 0x03, 0x4e, 0x06, 0x3f, 0x06,
	0x02, 0x0a, 0xd3, 0x0f, 0x74, 0x0f, 0x31, 0x09, 0xe5, 0x0e, 0xb9, 0x0e, 0xc0, 0x04, 0xbe, 0x04,
	0xbb, 0x09, 0xb4, 0x0e, 0xa0, 0x0e, 0x92, 0x09, 0x79, 0x0e, 0x4c, 0x0e, 0x27, 0x03, 0xfc, 0x03,
	0xd5, 0x08, 0xbc, 0x0d, 0x9c, 0x0d, 0x55, 0x06, 0xb8, 0x2e, 0x24, 0x2e, 0x2e, 0x24, 0x2e, 0x24,
	0xc5, 0x98, 0x7e, 0x66, 0x4e, 0x44, 0x38, 0x1a, 0x12, 0x0a, 0xf6, 0x00, 0x00, 0xf6, 0x00, 0xf6,
	0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xf6, 0x00, 0x00, 0xf6, 0x00, 0xf6,
	0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xf6, 0x00, 0x00, 0xf6, 0x00, 0xf6,
};

// The TS pin as a resistance, ohm, to tenths of a degree Celsius.
static const struct {
	int ohm;
	int temp;
} ohm_to_temp_table[] = {
	{ 74353, -200 }, { 57626, -150 }, { 45067, -100 }, { 32550, -50 }, { 28267, 0 },
	{ 22649, 50 }, { 18280, 100 }, { 14855, 150 }, { 12150, 200 }, { 10000, 250 },
	{ 8278, 300 }, { 6891, 350 }, { 5768, 400 }, { 4852, 450 }, { 4101, 500 },
	{ 3482, 550 }, { 2970, 600 }, { 0, 650 },
};

// Input current limits, mA, of REG16h 0 to 5.
static const unsigned int iin_lim_tbl[] = { 100, 500, 900, 1000, 1500, 2000 };

static int axp_read(struct axp2101 *axp, u8 reg, u8 *buf, u8 len)
{
	unsigned int val;
	int i, ret;

	for (i = 0; i < len; i++) {
		ret = regmap_read(axp->regmap, reg + i, &val);
		if (ret < 0)
			return ret;
		buf[i] = val;
	}
	return 0;
}

static int axp_write(struct axp2101 *axp, u8 reg, u8 val)
{
	return regmap_write(axp->regmap, reg, val);
}

// REG62h: 25 mA steps up to 200 mA, then 100 mA steps.
static void axp_set_charge_current(struct axp2101 *axp, int ma)
{
	unsigned int sel;

	ma = clamp(ma, 0, AXP_ICC_MAX_MA);
	sel = ma <= 200 ? ma / 25 : (ma - 200) / 100 + 8;
	regmap_update_bits(axp->regmap, AXP_ICC, 0x1f, sel);
}

static void axp_set_input_current_limit(struct axp2101 *axp, unsigned int ma)
{
	unsigned int sel;

	for (sel = 0; sel < ARRAY_SIZE(iin_lim_tbl); sel++)
		if (ma < iin_lim_tbl[sel])
			break;
	sel = sel ? sel - 1 : 0;
	regmap_update_bits(axp->regmap, AXP_IIN_LIM, 0x07, min_t(unsigned int, sel, AXP_IIN_MAX_SEL));
}

// REG64h for an end of charge voltage in mV: the step at or below it, 4.10
// to 4.40 V, and 4.00 V below 4100 mV. From 4600 mV up it is 4.20 V.
static unsigned int axp_cv_sel(struct device *dev, unsigned int mv)
{
	if (mv < 4100)
		return 1;
	if (mv < 4200)
		return 2;
	if (mv < 4350)
		return 3;
	if (mv < 4400)
		return 4;
	if (mv < 4600)
		return 5;
	dev_warn(dev, "charge voltage %u mV is out of the charger's range, charging to 4200 mV\n", mv);
	return 3;
}

// Writes the battery charge enable bit from charge_blocked. Called with
// axp->lock held.
static int axp_charge_enable_write(struct axp2101 *axp)
{
	return regmap_update_bits(axp->regmap, AXP_MODULE_EN, MODULE_EN_CHARGE,
				  axp->charge_blocked ? 0 : MODULE_EN_CHARGE);
}

static int axp_reset_gauge(struct axp2101 *axp)
{
	int ret;

	ret = regmap_update_bits(axp->regmap, AXP_GAUGE_RESET, BIT(2), BIT(2));
	if (ret < 0)
		return ret;
	return regmap_update_bits(axp->regmap, AXP_GAUGE_RESET, BIT(2), 0);
}

// Sets the TS pin up as the battery temperature input (REG50h 0x0e), reads
// the gauge's state, and turns CHGLED off.
static int axp_reg_update(struct axp2101 *axp)
{
	u8 buf[2];
	int ret;

	ret = axp_write(axp, AXP_TS_CTRL, 0x0e);
	if (ret < 0)
		return ret;
	ret = axp_read(axp, AXP_VBAT_H, buf, 2);
	if (ret < 0)
		return ret;
	axp->vbat = ((buf[0] & 0x3f) << 8) + buf[1];
	ret = axp_read(axp, AXP_SOC, buf, 1);
	if (ret < 0)
		return ret;
	axp->soc = buf[0];
	ret = axp_read(axp, AXP_LOW_WARN, buf, 1);
	if (ret < 0)
		return ret;
	axp->warn_level = buf[0] >> 4;

	return regmap_update_bits(axp->regmap, AXP_CHGLED, BIT(0), 0);
}

// Opens the gauge's model memory (GAUGE_CFG bit 0 low then high).
static int axp_brom_open(struct axp2101 *axp)
{
	int ret;

	ret = regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM, 0);
	if (ret < 0)
		return ret;
	return regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM, GAUGE_CFG_BROM);
}

// Loads the battery model into the gauge, with charging off; the battery
// check turns it on again.
static int axp_model_update(struct axp2101 *axp)
{
	unsigned int i;
	int ret;

	mutex_lock(&axp->lock);
	ret = regmap_update_bits(axp->regmap, AXP_MODULE_EN, MODULE_EN_CHARGE, 0);
	mutex_unlock(&axp->lock);
	if (ret < 0)
		goto err;
	msleep(1000);

	ret = axp_reset_gauge(axp);
	if (ret < 0)
		goto err;

	ret = axp_brom_open(axp);
	if (ret < 0)
		goto err;
	for (i = 0; i < ARRAY_SIZE(axp2101_model); i++) {
		ret = axp_write(axp, AXP_BROM, axp2101_model[i]);
		if (ret < 0)
			goto err;
	}

	// Reopened, as the vendor sequence does, then run from SRAM.
	ret = axp_brom_open(axp);
	if (ret < 0)
		goto err;
	ret = regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM | GAUGE_CFG_SRAM,
				 GAUGE_CFG_SRAM);
	if (ret < 0)
		goto err;

	ret = axp_reset_gauge(axp);
	if (ret >= 0)
		return 0;

err:
	regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM, 0);
	axp_reset_gauge(axp);
	return ret;
}

// Sets the gauge and the ADC up; loads the battery model when the gauge does
// not run one.
static int axp_init_chip(struct axp2101 *axp)
{
	unsigned int val;
	int ret;

	ret = axp_reg_update(axp);
	if (ret < 0)
		return ret;

	ret = regmap_read(axp->regmap, AXP_GAUGE_CFG, &val);
	if (ret >= 0 && (val & GAUGE_CFG_SRAM)) {
		axp->gauge_ok = 1;
	} else {
		regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM, 0);
		axp_reset_gauge(axp);
		axp->check = CHECK_START;
		ret = axp_model_update(axp);
		if (ret < 0)
			return ret;
	}

	ret = axp_reg_update(axp);
	if (ret < 0)
		return ret;

	ret = axp_write(axp, AXP_ADC_EN, 0x02);
	if (ret >= 0)
		ret = axp_write(axp, AXP_ADC_EN + 1, 0x08);
	if (ret >= 0)
		ret = axp_write(axp, AXP_TS_H, 0);
	if (ret >= 0)
		ret = axp_write(axp, AXP_BAT_DET, 0x04);
	if (ret >= 0)
		ret = axp_write(axp, AXP_TS_VLTF_CHG, 0x2c);
	if (ret >= 0)
		ret = axp_write(axp, AXP_TS_VHTF_CHG, 0x66);
	if (ret >= 0)
		ret = axp_write(axp, AXP_BATFET_CTRL, 0);
	return ret;
}

// The median of three readings of a 2-byte value; HI_MASK is applied to the
// first byte.
static int axp_read_median(struct axp2101 *axp, u8 reg, u8 hi_mask, u16 *out)
{
	u16 v[3];
	u8 buf[2];
	int i, ret;

	for (i = 0; i < 3; i++) {
		ret = axp_read(axp, reg, buf, 2);
		if (ret < 0)
			return ret;
		v[i] = ((buf[0] & hi_mask) << 8) | buf[1];
	}
	if (v[1] < v[0])
		swap(v[0], v[1]);
	if (v[2] < v[1])
		v[1] = v[2];
	if (v[1] < v[0])
		v[1] = v[0];
	*out = v[1];
	return 0;
}

static int axp_ts_to_temp(int ohm)
{
	unsigned int i;

	if (ohm >= ohm_to_temp_table[0].ohm)
		return -250;
	for (i = 0; i < ARRAY_SIZE(ohm_to_temp_table) - 1; i++) {
		int o0 = ohm_to_temp_table[i].ohm, o1 = ohm_to_temp_table[i + 1].ohm;
		int t0 = ohm_to_temp_table[i].temp, t1 = ohm_to_temp_table[i + 1].temp;

		if (ohm >= o1)
			return (t1 - t0) * (o0 - ohm) / (o0 - o1) + t0;
	}
	return 0;
}

static enum power_supply_property axp2101_bat_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CAPACITY_ALERT_MIN,
	POWER_SUPPLY_PROP_TEMP_ALERT_MIN,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
};

static enum power_supply_property axp2101_usb_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX,
};

static enum power_supply_property axp2101_ac_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
};

// "usb" and "ac" supply both batteries: the fuel gauge's status (Charging,
// Full) comes from their online state, as the 4.4 cw2015 driver did.
static char *axp2101_supplied_to[] = {
	"axp_battery",
	"cw2015-battery",
};

static int axp_bat_get_property(struct power_supply *psy, enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct axp2101 *axp = power_supply_get_drvdata(psy);
	u8 buf[2] = { 0, 0 };
	u16 v;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if (!axp->present) {
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
			return 0;
		}
		ret = axp_read(axp, AXP_STATUS2, buf, 1);
		if (ret)
			return ret;
		switch (buf[0] & 0x07) {
		case 0:		// trickle
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			break;
		case 1:		// precharge
		case 2:		// constant current
		case 3:		// constant voltage
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
			break;
		case 4:		// done
			val->intval = axp->full ? POWER_SUPPLY_STATUS_FULL : POWER_SUPPLY_STATUS_CHARGING;
			break;
		case 5:		// not charging: by the current direction
			val->intval = ((buf[0] >> 5) & 0x03) == 1 ? POWER_SUPPLY_STATUS_CHARGING :
								     POWER_SUPPLY_STATUS_DISCHARGING;
			break;
		default:
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
			break;
		}
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = axp->present;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = BAT_VOLTAGE_MAX_DESIGN;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = BAT_VOLTAGE_MIN_DESIGN;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = BAT_CURRENT_NOW;
		return 0;
	case POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN:
		val->intval = BAT_ENERGY_FULL_DESIGN;
		return 0;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MIN:
		val->intval = BAT_TEMP_ALERT_MIN;
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = psy->desc->name;
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "X-POWERS";
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		// A reading outside 2 to 8 V gives the last one inside.
		ret = axp_read_median(axp, AXP_VBAT_H, 0x3f, &v);
		if (ret < 0)
			return ret;
		if (v >= 2000 && v <= 8000)
			axp->vbat = v;
		val->intval = axp->vbat * 1000;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (!axp->present || !axp->gauge_ok) {
			val->intval = -1;
			return 0;
		}
		axp_read(axp, AXP_GAUGE_CFG, buf, 1);
		if (!(buf[0] & GAUGE_CFG_SRAM)) {
			dev_warn(axp->dev, "something reset the gauge\n");
			axp_init_chip(axp);
			msleep(500);
		}
		ret = axp_read(axp, AXP_SOC, buf, 1);
		if (ret < 0)
			return ret;
		axp->soc = min_t(u8, buf[0], 100);
		val->intval = axp->soc;
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		ret = axp_read(axp, AXP_TS_H, buf, 2);
		if (ret < 0)
			return ret;
		val->intval = axp_ts_to_temp((((buf[0] & 0x3f) << 8) + buf[1]) * 10);
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY_ALERT_MIN:
		// The register as read: level 1 in bits 7..4, level 2 in 3..0.
		ret = axp_read(axp, AXP_LOW_WARN, buf, 1);
		if (ret < 0)
			return ret;
		axp->warn_level = buf[0] >> 4;
		val->intval = buf[0];
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		if (axp->soc == 100)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
		else if (axp->soc > 80)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
		else if (axp->soc > axp->warn_level)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (axp->soc < axp->warn_level)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
		else if (axp->soc < 2)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
		else
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_UNKNOWN;
		return 0;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW:
		ret = axp_read_median(axp, AXP_TTE, 0xff, &v);
		if (ret < 0)
			return ret;
		val->intval = v * 60;
		return 0;
	case POWER_SUPPLY_PROP_TIME_TO_FULL_NOW:
		ret = axp_read_median(axp, AXP_TTF, 0xff, &v);
		if (ret < 0)
			return ret;
		val->intval = v * 60;
		return 0;
	default:
		return -EINVAL;
	}
}

// CAPACITY_ALERT_MIN: the level 1 warning, 5 + N %, N up to 20. Not
// writeable from sysfs, as on 4.4.
static int axp_bat_set_property(struct power_supply *psy, enum power_supply_property psp,
				const union power_supply_propval *val)
{
	struct axp2101 *axp = power_supply_get_drvdata(psy);

	if (psp != POWER_SUPPLY_PROP_CAPACITY_ALERT_MIN || val->intval < 0 || val->intval > 20)
		return -EINVAL;
	return regmap_update_bits(axp->regmap, AXP_LOW_WARN, 0xf0, val->intval << 4);
}

static int axp_ac_get_property(struct power_supply *psy, enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct axp2101 *axp = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = psy->desc->name;
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = axp->usb_online;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = AC_VOLTAGE_NOW;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = AC_CURRENT_NOW;
		return 0;
	default:
		return -EINVAL;
	}
}

static int axp_usb_get_property(struct power_supply *psy, enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct axp2101 *axp = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = psy->desc->name;
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = axp->usb_online;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = USB_VOLTAGE_NOW;
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = axp->charge_current;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX:
		val->intval = axp->input_limit;
		return 0;
	default:
		return -EINVAL;
	}
}

// CONSTANT_CHARGE_CURRENT_MAX: the charge current, mA. Up to 500 mA it is set
// at once, above it after PLUG_SETTLE polls on VBUS.
// CHARGE_CONTROL_LIMIT_MAX: the input current limit, mA, 0 for 2000; 100
// also stops charging, any other value lets it run.
static int axp_usb_set_property(struct power_supply *psy, enum power_supply_property psp,
				const union power_supply_propval *val)
{
	struct axp2101 *axp = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		if (val->intval < 0)
			return -EINVAL;
		axp->charge_current = val->intval;
		if (val->intval > 500) {
			axp->plug_count = 0;
			return 0;
		}
		axp->plug_count = PLUG_SETTLE;
		axp_set_charge_current(axp, val->intval);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX:
		if (val->intval < 0)
			return -EINVAL;
		axp->input_limit = val->intval ? val->intval : 2000;
		mutex_lock(&axp->lock);
		axp->charge_blocked = val->intval == 100;
		axp_charge_enable_write(axp);
		mutex_unlock(&axp->lock);
		axp_set_input_current_limit(axp, axp->input_limit);
		return 0;
	default:
		return -EINVAL;
	}
}

static int axp_usb_property_writeable(struct power_supply *psy, enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX ||
	       psp == POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX;
}

// "charger": 0 sets the charge current to 0 mA, any other value back to
// constant_charge_current_max.
static ssize_t charger_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%d\n", !axp->charging_off);
}

static ssize_t charger_store(struct device *dev, struct device_attribute *attr, const char *buf,
			     size_t count)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));
	long val;
	int ret;

	ret = kstrtol(buf, 0, &val);
	if (ret)
		return ret;
	axp->charging_off = !val;
	axp_set_charge_current(axp, val ? axp->charge_current : 0);
	return count;
}
static DEVICE_ATTR_RW(charger);

static struct attribute *axp2101_bat_attrs[] = {
	&dev_attr_charger.attr,
	NULL,
};
ATTRIBUTE_GROUPS(axp2101_bat);

static const struct power_supply_desc axp2101_bat_desc = {
	.name = "axp_battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = axp2101_bat_props,
	.num_properties = ARRAY_SIZE(axp2101_bat_props),
	.get_property = axp_bat_get_property,
	.set_property = axp_bat_set_property,
};

static const struct power_supply_desc axp2101_usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = axp2101_usb_props,
	.num_properties = ARRAY_SIZE(axp2101_usb_props),
	.get_property = axp_usb_get_property,
	.set_property = axp_usb_set_property,
	.property_is_writeable = axp_usb_property_writeable,
};

static const struct power_supply_desc axp2101_ac_desc = {
	.name = "ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = axp2101_ac_props,
	.num_properties = ARRAY_SIZE(axp2101_ac_props),
	.get_property = axp_ac_get_property,
};

// Follows VBUS for the "usb" and "ac" supplies and sets the charge current
// PLUG_SETTLE polls after it comes.
static void axp_check_vbus(struct axp2101 *axp)
{
	u8 status, online;

	if (axp_read(axp, AXP_STATUS1, &status, 1) < 0)
		return;

	online = !!(status & STATUS1_VBUS_GOOD);
	if (online != axp->usb_online) {
		axp->usb_online = online;
		axp->plug_count = 0;
		power_supply_changed(axp->ac);
		power_supply_changed(axp->usb);
		power_supply_changed(axp->bat);
	} else if (online && axp->plug_count < PLUG_SETTLE) {
		if (++axp->plug_count == PLUG_SETTLE && !axp->charging_off)
			axp_set_charge_current(axp, axp->charge_current);
	}
}

// The battery check, every POLL_MS. CHECK_ENABLE resets the gauge with VBUS
// there and turns charging on. CHECK_RUN follows the charger state and
// whether a battery is there: three battery voltages of 2 V or more in a row
// (chip 0x47), or REG00h bit 3 (chip 0x4a). A battery coming or going resets
// the gauge, turns CHGLED on or off and restarts the second the gauge needs
// before its level is read.
static void axp_battery_check(struct work_struct *work)
{
	struct axp2101 *axp = container_of(work, struct axp2101, work.work);
	u8 buf[2] = { 0, 0 };
	bool present;

	axp_check_vbus(axp);

	if (axp->check == CHECK_START) {
		axp->check = CHECK_ENABLE;
		goto requeue;
	}

	if (axp->check == CHECK_ENABLE) {
		axp->check = CHECK_RUN;
		axp_read(axp, AXP_STATUS1, buf, 1);
		if (buf[0] & STATUS1_VBUS_GOOD) {
			if (axp_reset_gauge(axp) < 0) {
				axp->check = CHECK_ENABLE;
				goto requeue;
			}
			msleep(10);
		}
		axp->gauge_ok = 1;
		mutex_lock(&axp->lock);
		axp_charge_enable_write(axp);
		mutex_unlock(&axp->lock);
		goto requeue;
	}

	if (axp_read(axp, AXP_STATUS2, buf, 1) < 0)
		goto requeue;
	if ((buf[0] & 0x07) == 4) {
		// Done for more than a second.
		if (ktime_ms_delta(ktime_get(), axp->full_last) > 1000)
			axp->full = 1;
		axp->full_last = ktime_get();
	} else {
		axp->full = 0;
	}

	if (axp->chip_b) {
		if (axp_read(axp, AXP_STATUS1, buf, 1) < 0)
			goto requeue;
		present = buf[0] & STATUS1_BAT_PRESENT;
	} else {
		if (axp_read(axp, AXP_VBAT_H, buf, 2) < 0)
			goto requeue;
		axp->vbat_ok[axp->vbat_index] = (((buf[0] & 0x3f) << 8) | buf[1]) >= 2000;
		axp->vbat_index = (axp->vbat_index + 1) % 3;
		present = axp->vbat_ok[0] && axp->vbat_ok[1] && axp->vbat_ok[2];
	}

	if (present != !!axp->present) {
		axp->present = present;
		if (!present)
			axp->gauge_ok = 0;
		axp_reset_gauge(axp);
		axp->present_changed = ktime_get();
		regmap_update_bits(axp->regmap, AXP_CHGLED, BIT(0), present ? BIT(0) : 0);
		power_supply_changed(axp->bat);
	}

	if (axp->present && ktime_ms_delta(ktime_get(), axp->present_changed) > 1000)
		axp->gauge_ok = 1;

requeue:
	queue_delayed_work(system_freezable_wq, &axp->work, msecs_to_jiffies(POLL_MS));
}

// Turns charging on, whatever charge_control_limit_max had it at.
static void axp_charge_release(struct axp2101 *axp)
{
	mutex_lock(&axp->lock);
	axp->charge_blocked = false;
	axp_charge_enable_write(axp);
	mutex_unlock(&axp->lock);
}

// --- the device ---------------------------------------------------------------

static const struct regmap_config axp2101_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
	.cache_type = REGCACHE_NONE,
};

static int axp2101_power_off(struct sys_off_data *data)
{
	struct axp2101 *axp = data->cb_data;

	regmap_update_bits(axp->regmap, AXP_COMM_CFG, BIT(0), BIT(0));
	mdelay(500);
	return NOTIFY_DONE;
}

static void axp2101_cancel_work(void *data)
{
	struct axp2101 *axp = data;

	cancel_delayed_work_sync(&axp->work);
	axp_charge_release(axp);
}

// The system and power key settings of the 4.4 module's dts_parse.
static void axp2101_setup_system(struct axp2101 *axp)
{
	struct regmap *map = axp->regmap;

	// PWROK low restarts; holding the power key 16 s powers off.
	regmap_update_bits(map, AXP_COMM_CFG, BIT(3) | BIT(2), BIT(3) | BIT(2));
	regmap_update_bits(map, AXP_PWROFF_EN, BIT(2),
			   of_property_read_bool(axp->dev->of_node, "x-powers,over-temperature-off") ?
			   BIT(2) : 0);
	regmap_write(map, AXP_VOFF, 0);
	regmap_update_bits(map, AXP_PWROK_SEQ, 0x03, 0);
	// A 1 s power key press turns the PMIC on; bits 7..6 cleared, as on 4.4.
	regmap_update_bits(map, AXP_IRQ_LEVEL, 0xc3, 2);
}

static void axp2101_setup_charger(struct axp2101 *axp)
{
	struct device_node *np = axp->dev->of_node;
	struct regmap *map = axp->regmap;
	u32 cv = 4200, iterm = 100;

	of_property_read_u32(np, "x-powers,charge-voltage-mv", &cv);
	of_property_read_u32(np, "x-powers,charge-term-current-ma", &iterm);
	iterm = clamp_val(iterm, 25, 375);

	regmap_update_bits(map, AXP_TS_CTRL, 0x0a, 0);
	axp->cv_sel = axp_cv_sel(axp->dev, cv);
	regmap_update_bits(map, AXP_CV, 0x07, axp->cv_sel);
	regmap_update_bits(map, AXP_BTN_CHG_CV, 0x07, 3);
	regmap_update_bits(map, AXP_CHGLED, 0x07, 0);
	regmap_write(map, AXP_LOW_WARN, (LOW_WARN1 - 5) << 4 | LOW_WARN2);
	regmap_update_bits(map, AXP_IPRECHG, 0x0f, 4);
	regmap_update_bits(map, AXP_ITERM, 0x1f, BIT(4) | iterm / 25);
	if (axp->dcdc3_pwm)
		regmap_update_bits(map, AXP_DCDC_PWM, BIT(4), BIT(4));
	axp_set_input_current_limit(axp, axp->input_limit);
	axp_set_charge_current(axp, axp->charge_current);
	regmap_write(map, AXP_BAT_DET, 1);
}

static int axp2101_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = {};
	struct regulator_config rcfg = {};
	struct regulator_dev *rdev;
	struct axp2101 *axp;
	unsigned int chip_id;
	int i, ret;

	axp = devm_kzalloc(dev, sizeof(*axp), GFP_KERNEL);
	if (!axp)
		return -ENOMEM;
	axp->dev = dev;
	mutex_init(&axp->lock);
	axp->charge_current = CHARGE_CURRENT_MA;
	axp->input_limit = INPUT_LIMIT_MA;
	axp->present = 1;
	axp->check = CHECK_RUN;
	axp->vbat_ok[0] = axp->vbat_ok[1] = axp->vbat_ok[2] = true;
	axp->dcdc3_pwm = of_property_read_bool(dev->of_node, "x-powers,dcdc3-forced-pwm");
	i2c_set_clientdata(client, axp);

	axp->regmap = devm_regmap_init_i2c(client, &axp2101_regmap_config);
	if (IS_ERR(axp->regmap))
		return dev_err_probe(dev, PTR_ERR(axp->regmap), "regmap init failed\n");

	ret = regmap_read(axp->regmap, AXP_CHIP_ID, &chip_id);
	if (ret)
		return dev_err_probe(dev, ret, "chip ID not read\n");
	chip_id &= 0xcf;
	if (chip_id != AXP2101_CHIP_A && chip_id != AXP2101_CHIP_B)
		return dev_err_probe(dev, -ENODEV, "unknown chip ID 0x%02x\n", chip_id);
	axp->chip_b = chip_id == AXP2101_CHIP_B;

	axp2101_setup_system(axp);
	axp_soc_id(dev, axp->regmap, of_property_read_bool(dev->of_node,
							   "x-powers,dcdc4-by-soc-id"));

	rcfg.dev = dev;
	rcfg.regmap = axp->regmap;
	rcfg.driver_data = axp;
	for (i = 0; i < AXP2101_NR_RAILS; i++) {
		rdev = devm_regulator_register(dev, &axp2101_regulators[i], &rcfg);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev), "%s not registered\n",
					     axp2101_regulators[i].name);
	}

	axp2101_setup_charger(axp);
	ret = axp_init_chip(axp);
	if (ret < 0) {
		// The model load may have turned charging off.
		axp_charge_release(axp);
		return dev_err_probe(dev, ret, "charger setup failed\n");
	}

	psy_cfg.of_node = dev->of_node;
	psy_cfg.drv_data = axp;
	psy_cfg.attr_grp = axp2101_bat_groups;
	axp->bat = devm_power_supply_register(dev, &axp2101_bat_desc, &psy_cfg);
	if (IS_ERR(axp->bat))
		goto err_psy;

	psy_cfg.attr_grp = NULL;
	psy_cfg.supplied_to = axp2101_supplied_to;
	psy_cfg.num_supplicants = ARRAY_SIZE(axp2101_supplied_to);
	axp->usb = devm_power_supply_register(dev, &axp2101_usb_desc, &psy_cfg);
	if (IS_ERR(axp->usb)) {
		axp->bat = axp->usb;
		goto err_psy;
	}
	axp->ac = devm_power_supply_register(dev, &axp2101_ac_desc, &psy_cfg);
	if (IS_ERR(axp->ac)) {
		axp->bat = axp->ac;
		goto err_psy;
	}

	INIT_DELAYED_WORK(&axp->work, axp_battery_check);
	ret = devm_add_action_or_reset(dev, axp2101_cancel_work, axp);
	if (ret)
		return ret;
	queue_delayed_work(system_freezable_wq, &axp->work, msecs_to_jiffies(POLL_MS));

	// Before the SoC's own power off (the RTC's hibernate), which would
	// leave the PMIC on.
	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF, SYS_OFF_PRIO_HIGH,
					    axp2101_power_off, axp);
	if (ret)
		dev_warn(dev, "power off handler not registered: %d\n", ret);

	dev_info(dev, "AXP2101 (chip 0x%02x)\n", chip_id);
	return 0;

err_psy:
	axp_charge_release(axp);
	return dev_err_probe(dev, PTR_ERR(axp->bat), "power supply not registered\n");
}

// At power off and restart: the ADC in its low-rate mode for the battery
// alone (REG36h bit 7), charging on, and the charge current for while the
// player is off. The charge voltage goes back to the device tree's first:
// userspace may have lowered it below the battery (a charge limit), and the
// charger on with its target below the battery makes the PMIC cut the power
// when VBUS comes.
static void axp2101_shutdown(struct i2c_client *client)
{
	struct axp2101 *axp = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&axp->work);
	regmap_write(axp->regmap, AXP_VBAT_H, 0);
	axp_write(axp, AXP_TS_H, 0x80);
	regmap_update_bits(axp->regmap, AXP_CV, 0x07, axp->cv_sel);
	axp_charge_release(axp);
	axp_set_charge_current(axp, SHUTDOWN_CURRENT_MA);
}

// DCDC3 leaves forced PWM for the suspend.
static int axp2101_suspend(struct device *dev)
{
	struct axp2101 *axp = dev_get_drvdata(dev);

	if (axp->dcdc3_pwm)
		regmap_update_bits(axp->regmap, AXP_DCDC_PWM, BIT(4), 0);
	cancel_delayed_work_sync(&axp->work);
	return 0;
}

static int axp2101_resume(struct device *dev)
{
	struct axp2101 *axp = dev_get_drvdata(dev);

	if (axp->dcdc3_pwm)
		regmap_update_bits(axp->regmap, AXP_DCDC_PWM, BIT(4), BIT(4));
	queue_delayed_work(system_freezable_wq, &axp->work, msecs_to_jiffies(POLL_MS));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(axp2101_pm_ops, axp2101_suspend, axp2101_resume);

static const struct of_device_id axp2101_of_match[] = {
	{ .compatible = "x-powers,axp2101" },
	{ }
};
MODULE_DEVICE_TABLE(of, axp2101_of_match);

static struct i2c_driver axp2101_driver = {
	.driver = {
		.name = "axp2101",
		.of_match_table = axp2101_of_match,
		.pm = pm_sleep_ptr(&axp2101_pm_ops),
	},
	.probe = axp2101_probe,
	.shutdown = axp2101_shutdown,
};
module_i2c_driver(axp2101_driver);

MODULE_DESCRIPTION("X-Powers AXP2101 PMIC: regulators, charger, fuel gauge");
MODULE_LICENSE("GPL");
