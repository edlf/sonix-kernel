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
//   monitored-battery = <&battery>  a simple-battery node: its
//                                  constant-charge-voltage-max-microvolt
//                                  is the most the battery is charged to
//                                  (4000 to 4400 mV)
//   x-powers,charge-voltage-mv     the same, without monitored-battery
//                                  (default 4200)
//
// The charger's and the gauge's setup, each optional, written at every load
// (a power loss resets them to the PMIC's own defaults):
//
//   x-powers,input-current-limit-ma    REG16h: 100, 500, 900, 1000, 1500 or
//                                      2000 (the step at or below)
//   x-powers,precharge-current-ma      REG61h: 0 to 200, 25 mA steps
//   x-powers,charge-term-current-ma    REG63h: 0 to 200, 25 mA steps,
//                                      termination on
//   x-powers,low-battery-warning-percent = <W2 W1>
//                                      REG1Ah: warning level 2, 5 to 20 %
//                                      (bits 7..4, the capacity level's
//                                      "low"), and level 1, 0 to 15 %
//   x-powers,battery-detection         REG68h bit 0: 1 on, 0 off
//   x-powers,batfet-in-poweroff        REG12h bit 3: 1 keeps the battery FET
//                                      on while off on the battery alone
//   x-powers,ts-pin-control            REG50h bits 4..0, as is: bit 4 the TS
//                                      pin not a thermistor, bits 3..2 its
//                                      current source (3 always on), bits
//                                      1..0 the current (2 = 50 uA)
//   x-powers,ts-charge-limits-mv = <COLD HOT>
//                                      REG54h / REG55h: the TS voltages that
//                                      stop charging, cold (32 mV steps) and
//                                      hot (2 mV steps)
//   x-powers,chgled-control            REG69h bits 2..0, as is: bits 2..1
//                                      the function, bit 0 the pin on
//   x-powers,battery-model = [...]
//                                      the gauge's battery model, loaded only
//                                      when the gauge runs its ROM one
//                                      (REGA2h bit 4 clear: after a power
//                                      loss), as it stops charging for 1 s
//
// The charge current is not among them: /module_driver/charger_setup.sh sets
// it at boot through usb's constant_charge_current_max.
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
// The state is polled every 500 ms, as on 4.4. With an interrupt, the PMIC
// signals VBUS coming and going, which runs the poll at once, VBUS is read
// only for 5 s from then, and the poll slows to every 10 s once it has nothing to settle
// (see axp_poll_ms()):
//
//   interrupts = <...>             the IRQ pin (open drain, low active; use
//                                  a falling edge: it is cleared over I2C,
//                                  which may not be up yet at resume; and a
//                                  pull-up, the SoC's if the board has none)
//   wakeup-source                  VBUS coming or going wakes the system
//                                  from a suspend (power/wakeup in sysfs)
//
// The end of charge voltage is axp_battery's constant_charge_voltage,
// writable from 4000000 uV up to constant_charge_voltage_max, the battery's
// maximum (a higher value is refused); a value between the charger's steps
// (4.00, 4.10, 4.20, 4.35, 4.40 V) takes the step below. It starts as the
// PMIC holds it (kept over a restart and power off, 4.20 V after a power
// loss), brought down to the maximum if above it.
// Below the maximum, the charger is held off while the battery is at or
// above the target and not being charged, until it is 100 mV below (see
// axp_hold_check()); the battery's charge_held file says so.
//
// Loading writes the board's power setup (the power key, PWROK, VOFF, DCDC4
// from the SoC ID, DCDC3 in PWM), and of the charger and the gauge the
// device tree's setup above: the rest is read
// as the PMIC has it, and written only when asked (the power supplies'
// writable properties, the regulators' consumers) and by the hold. Nothing
// is written at shutdown.

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/workqueue.h>

#include <mfd/hiby-axp2101.h>

// Registers.
#define AXP_STATUS1		0x00	// bit 5 VBUS good, bit 3 battery present
#define AXP_STATUS2		0x01	// bits 6..5 current direction, 2..0 charging state
#define AXP_CHIP_ID		0x03
#define AXP_MARK		0x07	// data buffer byte, kept while the PMIC has power
#define AXP_COMM_CFG		0x10	// bit 3 PWROK low restarts, bit 2 16 s power key off, bit 0 power off
#define AXP_BATFET_CTRL		0x12
#define AXP_IIN_LIM		0x16	// input current limit, bits 2..0
#define AXP_GAUGE_RESET		0x17	// bit 2 resets the fuel gauge
#define AXP_MODULE_EN		0x18	// bit 1 charges the battery
#define AXP_LOW_WARN		0x1a	// battery low warning levels: 7..4 level 2 (5 + N %), 3..0 level 1 (N %)
#define AXP_PWRON_STATUS	0x20	// what powered the PMIC on: bit 0 the power key
#define AXP_PWROFF_EN		0x22	// bit 2 powers off at die over-temperature
#define AXP_VOFF		0x24	// power off voltage, 2.6 V + N * 0.1 V
#define AXP_PWROK_SEQ		0x25	// bits 1..0 PWROK delay
#define AXP_IRQ_LEVEL		0x27	// bits 1..0 power key press that turns the PMIC on
#define AXP_ADC_EN		0x30	// 2 bytes
#define AXP_VBAT_H		0x34	// battery voltage, 14 bits, mV
#define AXP_TS_H		0x36	// TS pin voltage, 14 bits
#define AXP_TDIE_H		0x3c	// die temperature, 2 bytes
#define AXP_IRQ_EN0		0x40	// 3 bytes, interrupt enable (most on at reset)
#define AXP_IRQ_STATUS0		0x48	// 3 bytes, interrupt status, write 1 to clear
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
#define IRQ1_VBUS_INSERT	BIT(7)	// REG41h / REG49h
#define IRQ1_VBUS_REMOVE	BIT(6)

#define AXP2101_CHIP_A		0x47	// REG03h with bits 5..4 cleared
#define AXP2101_CHIP_B		0x4a

#define AXP_ICC_MAX_MA		1000	// REG62h 16; 17 to 31 are reserved
#define AXP_IIN_MAX_SEL		5	// 2000 mA; 6 and 7 are reserved

// Until the PMIC is read; the stock axp2101.sh and the 4.4 module set these.
#define CHARGE_CURRENT_MA	780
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

#define POLL_MS			500
#define POLL_SLOW_MS		10000	// with the VBUS interrupt, when settled
#define PLUG_SETTLE		10	// polls on VBUS before the charge current is set (5 s)
#define VBUS_READS		10	// polls reading VBUS after the interrupt (5 s)

// --- the SoC ID --------------------------------------------------------------

static unsigned int detected_soc_id;
static bool detected_soc_id_valid;
module_param(detected_soc_id, uint, 0444);
module_param(detected_soc_id_valid, bool, 0444);

// The charger held off at the end of charge voltage is on again this far
// below it. The hold is looked at on the poll every HOLD_CHECK_MS at most
// (every poll once it is slow), and at once when the cable comes or goes:
// the battery only reaches the target with the cable in, and only drops
// 100 mV in minutes.
#define HOLD_RESUME_DROP_MV	100
#define HOLD_CHECK_MS		5000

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

static int axp2101_bldo_disable(struct regulator_dev *rdev);

static const struct regulator_ops axp2101_ops_bldo = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.enable = regulator_enable_regmap,
	.disable = axp2101_bldo_disable,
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
	AXP_DESC_OPS(_id, _name, _min, _step, _n, _vreg, _vmask, _ereg, _emask,	\
		     &axp2101_ops)

#define AXP_DESC_OPS(_id, _name, _min, _step, _n, _vreg, _vmask, _ereg, _emask, _ops) \
	[_id] = {								\
		AXP_DESC_COMMON(_id, _name),					\
		.n_voltages = (_n),						\
		.min_uV = (_min),						\
		.uV_step = (_step),						\
		.vsel_reg = (_vreg),						\
		.vsel_mask = (_vmask),						\
		.enable_reg = (_ereg),						\
		.enable_mask = (_emask),					\
		.ops = (_ops),							\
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
	AXP_DESC_OPS(AXP_BLDO1, "bldo1", 500000, 100000, 31, AXP_BLDO1_V, 0x1f, AXP_LDO_EN0,
		     BIT(4), &axp2101_ops_bldo),
	AXP_DESC_OPS(AXP_BLDO2, "bldo2", 500000, 100000, 31, AXP_BLDO2_V, 0x1f, AXP_LDO_EN0,
		     BIT(5), &axp2101_ops_bldo),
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
	bool charge_current_set;	// set from user space: put back on each plug
	int input_limit;		// mA, charge_control_limit_max
	bool charge_blocked;		// charge_control_limit_max = 100
	bool charging_off;		// "charger" = 0
	bool dcdc3_pwm;
	bool chgled_on;			// the device tree's REG69h bit 0
	unsigned int cv_sel;		// REG64h, constant_charge_voltage
	unsigned int cv_max_sel;	// the battery's maximum, from the device tree
	int vmax_design;		// uV, the battery's voltage-max-design-microvolt

	u16 vbat;			// mV, the last voltage in range
	u8 soc;				// percent
	u8 warn_level;			// REG1Ah bits 7..4

	u8 usb_online;
	u8 plug_count;			// polls on VBUS, up to PLUG_SETTLE

	struct power_supply *bat;
	struct power_supply *ac;
	struct power_supply *usb;

	struct delayed_work work;
	bool has_irq;			// the VBUS interrupt: the poll may slow down
	unsigned int vbus_reads;	// polls left that read VBUS since it fired
	int present;			// a battery is there
	int full;			// charging done for more than a second
	ktime_t full_last;
	int gauge_ok;			// the gauge has run with its model
	ktime_t present_changed;
	bool vbat_ok[3];
	unsigned int vbat_index;
	bool held;			// the charger off: the battery at its target
	bool held_unknown;		// held at probe without a battery voltage
	ktime_t hold_last;		// when the hold was looked at
	u8 hold_usb_online;		// usb_online then

	enum {
		BLDO_SINGLE,		// each rail by its own bit
		BLDO_PAIR,		// the next one off takes the other with it
		BLDO_PAIR_CUT,		// done: the other one is already off
	} bldo_off;			// axp2101_disable_bldo_pair()
};

// BLDO1 and BLDO2 are the LCD panel's supplies. Firmware 2.1 of the R1 takes
// both away in the same instant (its axp2101_r1_disable): one write that
// clears both bits, for the first of the two, and nothing for the second.
static int axp2101_bldo_disable(struct regulator_dev *rdev)
{
	struct axp2101 *axp = rdev_get_drvdata(rdev);
	int ret;

	if (axp->bldo_off == BLDO_SINGLE)
		return regulator_disable_regmap(rdev);
	if (axp->bldo_off == BLDO_PAIR_CUT)
		return 0;
	ret = regmap_update_bits(axp->regmap, AXP_LDO_EN0, BIT(4) | BIT(5), 0);
	if (!ret)
		axp->bldo_off = BLDO_PAIR_CUT;
	return ret;
}

// Through the regulator core, so that its use counts stay right. The caller
// keeps two calls from running at once.
int axp2101_disable_bldo_pair(struct regulator *bldo1, struct regulator *bldo2)
{
	struct axp2101 *axp = regulator_get_drvdata(bldo1);
	int ret;

	if (axp != regulator_get_drvdata(bldo2))
		return -EINVAL;

	axp->bldo_off = BLDO_PAIR;
	ret = regulator_disable(bldo1);
	if (!ret)
		ret = regulator_disable(bldo2);
	axp->bldo_off = BLDO_SINGLE;
	return ret;
}
EXPORT_SYMBOL_GPL(axp2101_disable_bldo_pair);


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

// REG64h's steps, mV; 0, 6 and 7 are not used.
static const unsigned int axp_cv_mv[] = { 0, 4000, 4100, 4200, 4350, 4400 };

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

// Writes the battery charge enable bit from charge_blocked and the hold at
// the end of charge voltage. Called with axp->lock held.
static int axp_charge_enable_write(struct axp2101 *axp)
{
	return regmap_update_bits(axp->regmap, AXP_MODULE_EN, MODULE_EN_CHARGE,
				  axp->charge_blocked || axp->held ? 0 : MODULE_EN_CHARGE);
}

// The battery voltage in mV, or -1.
static int axp_vbat_mv(struct axp2101 *axp)
{
	u8 buf[2];

	if (axp_read(axp, AXP_VBAT_H, buf, 2) < 0)
		return -1;
	return ((buf[0] & 0x3f) << 8) | buf[1];
}

// The battery voltage channel (REG30h bit 0) on, which the hold reads: true
// when it already was, so REG34h/35h hold a fresh value; false when it has
// just been turned on (the next reading is fresh).
static bool axp_vbat_on(struct axp2101 *axp)
{
	unsigned int adc;

	if (regmap_read(axp->regmap, AXP_ADC_EN, &adc))
		return false;
	if (adc & BIT(0))
		return true;
	regmap_update_bits(axp->regmap, AXP_ADC_EN, BIT(0), BIT(0));
	return false;
}

// True in the charging states of REG01h: precharge, constant current and
// constant voltage.
static bool axp_charging(u8 status)
{
	return (status & 0x07) >= 1 && (status & 0x07) <= 3;
}

// The hold at the end of charge voltage, every poll. The charger on with its
// target below the battery makes the PMIC cut the power when VBUS comes (a
// reset on plugging USB in), so with the battery at or above the target and
// not being charged (charging done, or a battery charged higher before the
// target went down) the charger is off, and on again 100 mV below, where the
// target is above the battery. While it charges (precharge, constant current
// or voltage) the battery reads the target from the start of the constant
// voltage phase: no hold then, or the charge would end short of it. Only
// this driver writes the target and the enable bit.
static void axp_hold_check(struct axp2101 *axp)
{
	unsigned int target;
	u8 status;
	bool charging;
	int mv;

	// Charging to the maximum, the target is never below the battery.
	if (READ_ONCE(axp->cv_sel) >= axp->cv_max_sel && !READ_ONCE(axp->held))
		return;
	if (!axp->held_unknown && axp->usb_online == axp->hold_usb_online &&
	    ktime_ms_delta(ktime_get(), axp->hold_last) < HOLD_CHECK_MS)
		return;
	axp->hold_last = ktime_get();
	axp->hold_usb_online = axp->usb_online;

	if (!axp_vbat_on(axp)) {
		// A reading next time.
		axp->held_unknown = axp->held;
		return;
	}
	mv = axp_vbat_mv(axp);
	if (mv < 0 || axp_read(axp, AXP_STATUS2, &status, 1) < 0)
		return;
	charging = axp_charging(status);

	mutex_lock(&axp->lock);
	target = axp_cv_mv[axp->cv_sel];
	if (axp->held_unknown) {
		// Held at probe for want of a reading: decided on this one.
		axp->held_unknown = false;
		if (mv < target) {
			axp->held = false;
			axp_charge_enable_write(axp);
		} else {
			dev_info(axp->dev, "battery at %d mV: charger off at the %u mV target\n",
				 mv, target);
		}
	} else if (!axp->held && !charging && mv >= target) {
		axp->held = true;
		dev_info(axp->dev, "battery at %d mV: charger off at the %u mV target\n", mv,
			 target);
	} else if (axp->held && mv < target - HOLD_RESUME_DROP_MV) {
		// The target first, then the charger on.
		regmap_update_bits(axp->regmap, AXP_CV, 0x07, axp->cv_sel);
		axp->held = false;
		axp_charge_enable_write(axp);
		dev_info(axp->dev, "battery at %d mV: charging to %u mV\n", mv, target);
	}
	mutex_unlock(&axp->lock);
}

// A new end of charge voltage, constant_charge_voltage: from 4000000 uV up
// to the battery's maximum, at the step at or below it. Going down to or
// below the battery, the charger goes off before the target does; going up,
// a held charger comes on at the next check, once the battery is 100 mV
// below the new target.
static int axp_set_charge_voltage(struct axp2101 *axp, int uv)
{
	unsigned int sel;
	int mv;

	if (uv < 4000000 || uv > (int)axp_cv_mv[axp->cv_max_sel] * 1000)
		return -EINVAL;
	sel = axp_cv_sel(axp->dev, uv / 1000);
	if (sel == READ_ONCE(axp->cv_sel))
		return 0;
	// Without the battery voltage channel on before, no reading to trust.
	mv = sel < axp->cv_sel && axp_vbat_on(axp) ? axp_vbat_mv(axp) : -1;

	mutex_lock(&axp->lock);
	if (sel < axp->cv_sel && (mv < 0 || mv >= (int)axp_cv_mv[sel])) {
		axp->held = true;
		axp->held_unknown = mv < 0;
		axp_charge_enable_write(axp);
	}
	dev_info(axp->dev, "charging to %u mV\n", axp_cv_mv[sel]);
	WRITE_ONCE(axp->cv_sel, sel);
	regmap_update_bits(axp->regmap, AXP_CV, 0x07, sel);
	mutex_unlock(&axp->lock);
	return 0;
}

static int axp_reset_gauge(struct axp2101 *axp)
{
	int ret;

	ret = regmap_update_bits(axp->regmap, AXP_GAUGE_RESET, BIT(2), BIT(2));
	if (ret < 0)
		return ret;
	return regmap_update_bits(axp->regmap, AXP_GAUGE_RESET, BIT(2), 0);
}

// The chip as it is, read only: the battery voltage, the gauge's level and
// warning level, and whether the gauge has its battery model (loaded by an
// earlier kernel; it stays while the battery is connected).
static int axp_read_chip(struct axp2101 *axp)
{
	unsigned int val;
	u8 buf[2];
	int ret;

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
	ret = regmap_read(axp->regmap, AXP_GAUGE_CFG, &val);
	if (ret < 0)
		return ret;
	axp->gauge_ok = !!(val & GAUGE_CFG_SRAM);
	return 0;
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
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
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
		if (axp->held && axp->usb_online) {
			// Held at the end of charge voltage with a cable in.
			val->intval = POWER_SUPPLY_STATUS_FULL;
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
		val->intval = axp->vmax_design;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = axp_cv_mv[READ_ONCE(axp->cv_sel)] * 1000;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		val->intval = axp_cv_mv[axp->cv_max_sel] * 1000;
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
		// The gauge without its battery model (none in the device tree,
		// or the load failed): no level from the ROM model.
		if (axp_read(axp, AXP_GAUGE_CFG, buf, 1) < 0 || !(buf[0] & GAUGE_CFG_SRAM)) {
			val->intval = -1;
			return 0;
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
// CONSTANT_CHARGE_VOLTAGE: the end of charge voltage, axp_set_charge_voltage().
static int axp_bat_set_property(struct power_supply *psy, enum power_supply_property psp,
				const union power_supply_propval *val)
{
	struct axp2101 *axp = power_supply_get_drvdata(psy);

	if (psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE)
		return axp_set_charge_voltage(axp, val->intval);
	if (psp != POWER_SUPPLY_PROP_CAPACITY_ALERT_MIN || val->intval < 0 || val->intval > 20)
		return -EINVAL;
	return regmap_update_bits(axp->regmap, AXP_LOW_WARN, 0xf0, val->intval << 4);
}

static int axp_bat_property_writeable(struct power_supply *psy, enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE;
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
		axp->charge_current_set = true;
		if (val->intval > 500) {
			axp->plug_count = 0;
			// The settle counts fast polls (has_irq: the work is set
			// up, and may be slow).
			if (axp->has_irq)
				mod_delayed_work(system_freezable_wq, &axp->work,
						 msecs_to_jiffies(POLL_MS));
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

// "charge_held": 1 while the charger is held off at the end of charge
// voltage.
static ssize_t charge_held_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%d\n", READ_ONCE(axp->held));
}
static DEVICE_ATTR_RO(charge_held);

// "boot_mark": REG07h, one byte of the PMIC's data buffer. It keeps its value
// across a restart for as long as the PMIC has power; the player marks there
// whether the next start is its charging screen.
static ssize_t boot_mark_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));
	unsigned int val;
	int ret;

	ret = regmap_read(axp->regmap, AXP_MARK, &val);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u\n", val);
}

static ssize_t boot_mark_store(struct device *dev, struct device_attribute *attr, const char *buf,
			       size_t count)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));
	u8 val;
	int ret;

	ret = kstrtou8(buf, 0, &val);
	if (ret)
		return ret;
	ret = regmap_write(axp->regmap, AXP_MARK, val);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(boot_mark);

// "vbus_good": REG00h bit 5, read at once (usb/online follows it on the poll).
static ssize_t vbus_good_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));
	unsigned int val;
	int ret;

	ret = regmap_read(axp->regmap, AXP_STATUS1, &val);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", !!(val & BIT(5)));
}
static DEVICE_ATTR_RO(vbus_good);

// "power_on_status": REG20h, what powered the PMIC on (bit 0 the power key).
static ssize_t power_on_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));
	unsigned int val;
	int ret;

	ret = regmap_read(axp->regmap, AXP_PWRON_STATUS, &val);
	if (ret)
		return ret;
	return sysfs_emit(buf, "0x%02x\n", val);
}
static DEVICE_ATTR_RO(power_on_status);

// "irq_status": REG48h to REG4Ah, the interrupt status, as it stands. Read
// only: nothing here clears it.
static ssize_t irq_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct axp2101 *axp = power_supply_get_drvdata(dev_get_drvdata(dev));
	u8 irq[3];
	int ret;

	ret = axp_read(axp, AXP_IRQ_STATUS0, irq, sizeof(irq));
	if (ret)
		return ret;
	return sysfs_emit(buf, "0x%02x 0x%02x 0x%02x\n", irq[0], irq[1], irq[2]);
}
static DEVICE_ATTR_RO(irq_status);

static struct attribute *axp2101_bat_attrs[] = {
	&dev_attr_charger.attr,
	&dev_attr_charge_held.attr,
	&dev_attr_boot_mark.attr,
	&dev_attr_vbus_good.attr,
	&dev_attr_power_on_status.attr,
	&dev_attr_irq_status.attr,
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
	.property_is_writeable = axp_bat_property_writeable,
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

// Follows VBUS for the "usb" and "ac" supplies, and puts back a charge
// current set from user space PLUG_SETTLE polls after it comes.
// With the interrupt VBUS is read only for VBUS_READS polls after it fired
// (and at probe): the PMIC signals VBUS inserted before VBUS good is set, so
// one read at once can miss it. Otherwise the poll only counts the settle.
static void axp_check_vbus(struct axp2101 *axp)
{
	unsigned int reads = READ_ONCE(axp->vbus_reads);
	u8 status, online = axp->usb_online;

	if (!axp->has_irq || reads) {
		// One less, unless the interrupt has just set them again.
		if (reads)
			cmpxchg(&axp->vbus_reads, reads, reads - 1);
		if (axp_read(axp, AXP_STATUS1, &status, 1) < 0)
			return;
		online = !!(status & STATUS1_VBUS_GOOD);
	}
	if (online != axp->usb_online) {
		axp->usb_online = online;
		axp->plug_count = 0;
		power_supply_changed(axp->ac);
		power_supply_changed(axp->usb);
		power_supply_changed(axp->bat);
	} else if (online && axp->plug_count < PLUG_SETTLE) {
		if (++axp->plug_count == PLUG_SETTLE && !axp->charging_off &&
		    axp->charge_current_set)
			axp_set_charge_current(axp, axp->charge_current);
	}
}

// The next poll: POLL_MS without the interrupt, and with it while something
// settles, counted or timed in polls: VBUS after the interrupt (VBUS_READS),
// the charge current after a plug (PLUG_SETTLE), a battery found or the
// gauge started after one came.
// POLL_SLOW_MS otherwise: VBUS comes in by the interrupt, the rest (charging
// done, the hold) is not in a hurry.
static unsigned int axp_poll_ms(struct axp2101 *axp)
{
	if (!axp->has_irq || READ_ONCE(axp->vbus_reads))
		return POLL_MS;
	if (axp->usb_online && axp->plug_count < PLUG_SETTLE)
		return POLL_MS;
	if (!axp->present || !axp->gauge_ok)
		return POLL_MS;
	return POLL_SLOW_MS;
}

// The battery check, every axp_poll_ms(): the charger state and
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
		regmap_update_bits(axp->regmap, AXP_CHGLED, BIT(0),
				   present && axp->chgled_on ? BIT(0) : 0);
		power_supply_changed(axp->bat);
	}

	if (axp->present && ktime_ms_delta(ktime_get(), axp->present_changed) > 1000)
		axp->gauge_ok = 1;

	axp_hold_check(axp);

requeue:
	queue_delayed_work(system_freezable_wq, &axp->work, msecs_to_jiffies(axp_poll_ms(axp)));
}

// Writes LEN registers from REG one at a time, as axp_read() reads them: a
// bulk write left the IRQ enable and status registers after the first as
// they were.
static int axp_write(struct axp2101 *axp, u8 reg, const u8 *buf, u8 len)
{
	int i, ret;

	for (i = 0; i < len; i++) {
		ret = regmap_write(axp->regmap, reg + i, buf[i]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

// The IRQ pin: VBUS came or went. The status is cleared until none is left,
// as the pin, low while any status bit is set, gives an edge only when all
// are clear; then the poll runs at once. A failed read leaves it to the
// resume (axp2101_resume() clears the status too).
static irqreturn_t axp2101_irq(int irq, void *data)
{
	struct axp2101 *axp = data;
	u8 status[3];
	int i;

	for (i = 0; i < 4; i++) {
		if (axp_read(axp, AXP_IRQ_STATUS0, status, sizeof(status)) < 0)
			break;
		if (!(status[0] | status[1] | status[2]))
			break;
		if (axp_write(axp, AXP_IRQ_STATUS0, status, sizeof(status)) < 0)
			break;
	}

	WRITE_ONCE(axp->vbus_reads, VBUS_READS);
	pm_wakeup_event(axp->dev, 0);
	mod_delayed_work(system_freezable_wq, &axp->work, 0);
	return IRQ_HANDLED;
}

// Only VBUS insert and remove raise the IRQ pin; the old status is cleared,
// so that the pin is high before the interrupt is requested.
static void axp2101_setup_irq(struct axp2101 *axp)
{
	static const u8 enable[3] = { 0, IRQ1_VBUS_INSERT | IRQ1_VBUS_REMOVE, 0 };
	static const u8 clear[3] = { 0xff, 0xff, 0xff };

	axp_write(axp, AXP_IRQ_EN0, enable, sizeof(enable));
	axp_write(axp, AXP_IRQ_STATUS0, clear, sizeof(clear));
}

// Turns charging on again if charge_control_limit_max had it off.
static void axp_charge_release(struct axp2101 *axp)
{
	mutex_lock(&axp->lock);
	if (axp->charge_blocked) {
		axp->charge_blocked = false;
		axp_charge_enable_write(axp);
	}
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

// One device tree setting: the bits of MASK in REG set to VAL, written even
// when they hold it already; a change is logged.
static void axp_dt_reg(struct axp2101 *axp, const char *what, u8 reg, u8 mask, unsigned int val)
{
	unsigned int old;

	if (regmap_read(axp->regmap, reg, &old) < 0 ||
	    regmap_write_bits(axp->regmap, reg, mask, val) < 0)
		return;
	if ((old & mask) != (val & mask))
		dev_info(axp->dev, "%s: REG%02Xh 0x%02x -> 0x%02x\n", what, reg, old,
			 (old & ~mask) | (val & mask));
}

// The charger's and the gauge's registers from the device tree (see the top).
static void axp2101_setup_dt(struct axp2101 *axp)
{
	struct device_node *np = axp->dev->of_node;
	unsigned int sel;
	u32 v, w[2];

	axp->chgled_on = true;
	if (!of_property_read_u32(np, "x-powers,input-current-limit-ma", &v)) {
		for (sel = 1; sel <= AXP_IIN_MAX_SEL && iin_lim_tbl[sel] <= v; sel++)
			;
		axp_dt_reg(axp, "input current limit", AXP_IIN_LIM, 0x07, sel - 1);
	}
	if (!of_property_read_u32(np, "x-powers,precharge-current-ma", &v))
		axp_dt_reg(axp, "precharge current", AXP_IPRECHG, 0x0f, min(v, 200u) / 25);
	if (!of_property_read_u32(np, "x-powers,charge-term-current-ma", &v))
		axp_dt_reg(axp, "termination current", AXP_ITERM, 0x1f, BIT(4) | min(v, 200u) / 25);
	if (!of_property_read_u32_array(np, "x-powers,low-battery-warning-percent", w, 2))
		axp_dt_reg(axp, "low battery warning", AXP_LOW_WARN, 0xff,
			   (clamp(w[0], 5u, 20u) - 5) << 4 | min(w[1], 15u));
	if (!of_property_read_u32(np, "x-powers,battery-detection", &v))
		axp_dt_reg(axp, "battery detection", AXP_BAT_DET, BIT(0), v ? BIT(0) : 0);
	if (!of_property_read_u32(np, "x-powers,batfet-in-poweroff", &v))
		axp_dt_reg(axp, "BATFET in power off", AXP_BATFET_CTRL, BIT(3), v ? BIT(3) : 0);
	if (!of_property_read_u32(np, "x-powers,ts-pin-control", &v))
		axp_dt_reg(axp, "TS pin", AXP_TS_CTRL, 0x1f, v);
	if (!of_property_read_u32_array(np, "x-powers,ts-charge-limits-mv", w, 2)) {
		axp_dt_reg(axp, "TS cold limit", AXP_TS_VLTF_CHG, 0xff, min(w[0] / 32, 255u));
		axp_dt_reg(axp, "TS hot limit", AXP_TS_VHTF_CHG, 0xff, min(w[1] / 2, 255u));
	}
	if (!of_property_read_u32(np, "x-powers,chgled-control", &v)) {
		axp->chgled_on = v & BIT(0);
		axp_dt_reg(axp, "CHGLED", AXP_CHGLED, 0x07, v);
	}
}

// Opens the gauge's model memory (REGA2h bit 0 low then high).
static int axp_brom_open(struct axp2101 *axp)
{
	int ret;

	ret = regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM, 0);
	if (ret < 0)
		return ret;
	return regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM, GAUGE_CFG_BROM);
}

// The device tree's battery model into the gauge, when the gauge runs its
// ROM one: after a power loss, which clears REGA2h. The vendor sequence:
// charging off for a second, the gauge reset, the model written into the
// opened memory, the memory opened again and the gauge switched to it, and
// reset. Charging is put back as it was.
static void axp_load_model(struct axp2101 *axp)
{
	const u8 *model;
	unsigned int cfg, en = MODULE_EN_CHARGE;
	int i, len, ret;

	model = of_get_property(axp->dev->of_node, "x-powers,battery-model", &len);
	if (!model || len <= 0)
		return;
	if (regmap_read(axp->regmap, AXP_GAUGE_CFG, &cfg) < 0 || (cfg & GAUGE_CFG_SRAM))
		return;

	dev_info(axp->dev, "the gauge runs its ROM model: loading the battery model\n");
	regmap_read(axp->regmap, AXP_MODULE_EN, &en);
	ret = regmap_update_bits(axp->regmap, AXP_MODULE_EN, MODULE_EN_CHARGE, 0);
	if (ret < 0)
		goto out;
	msleep(1000);

	ret = axp_reset_gauge(axp);
	if (ret >= 0)
		ret = axp_brom_open(axp);
	for (i = 0; ret >= 0 && i < len; i++)
		ret = regmap_write(axp->regmap, AXP_BROM, model[i]);
	if (ret >= 0)
		ret = axp_brom_open(axp);
	if (ret >= 0)
		ret = regmap_update_bits(axp->regmap, AXP_GAUGE_CFG,
					 GAUGE_CFG_BROM | GAUGE_CFG_SRAM, GAUGE_CFG_SRAM);
	if (ret >= 0)
		ret = axp_reset_gauge(axp);
	if (ret < 0) {
		dev_warn(axp->dev, "battery model not loaded: %d\n", ret);
		regmap_update_bits(axp->regmap, AXP_GAUGE_CFG, GAUGE_CFG_BROM, 0);
		axp_reset_gauge(axp);
	}
out:
	regmap_update_bits(axp->regmap, AXP_MODULE_EN, MODULE_EN_CHARGE, en & MODULE_EN_CHARGE);
}

static void axp2101_read_charger(struct axp2101 *axp)
{
	struct device_node *np = axp->dev->of_node;
	struct device_node *bat;
	struct regmap *map = axp->regmap;
	unsigned int reg = 0;
	u32 cv = 4200, uv;

	// The battery's maximum: monitored-battery's
	// constant-charge-voltage-max-microvolt, or x-powers,charge-voltage-mv.
	axp->vmax_design = BAT_VOLTAGE_MAX_DESIGN;
	bat = of_parse_phandle(np, "monitored-battery", 0);
	if (bat && !of_property_read_u32(bat, "constant-charge-voltage-max-microvolt", &uv))
		cv = uv / 1000;
	else
		of_property_read_u32(np, "x-powers,charge-voltage-mv", &cv);
	if (bat && !of_property_read_u32(bat, "voltage-max-design-microvolt", &uv))
		axp->vmax_design = uv;
	of_node_put(bat);
	if (cv < 4000) {
		dev_warn(axp->dev, "charge voltage %u mV is below 4000 mV, charging to 4000 mV\n", cv);
		cv = 4000;
	}
	axp->cv_max_sel = axp_cv_sel(axp->dev, cv);

	// The end of charge voltage as the PMIC holds it (4.20 V, its own,
	// after a power loss); one above the maximum is lowered once the
	// supplies are up (axp_load_target()).
	regmap_read(map, AXP_CV, &reg);
	reg &= 0x07;
	axp->cv_sel = reg >= 1 && reg < ARRAY_SIZE(axp_cv_mv) ? reg : 3;

	// The currents as they are.
	if (!regmap_read(map, AXP_ICC, &reg)) {
		reg &= 0x1f;
		axp->charge_current = reg <= 8 ? reg * 25 : 200 + (reg - 8) * 100;
	}
	if (!regmap_read(map, AXP_IIN_LIM, &reg) && (reg & 0x07) < ARRAY_SIZE(iin_lim_tbl))
		axp->input_limit = iin_lim_tbl[reg & 0x07];

	// A charger left off by the hold of an earlier run stays held, until
	// the battery is 100 mV below the target (axp_hold_check()).
	if (!regmap_read(map, AXP_MODULE_EN, &reg) && !(reg & MODULE_EN_CHARGE)) {
		axp->held = true;
		axp->held_unknown = true;
	}
	dev_info(axp->dev, "charging to %u mV, at most %u mV%s\n", axp_cv_mv[axp->cv_sel],
		 axp_cv_mv[axp->cv_max_sel], axp->held ? ", charger off" : "");
}

// The maximum, when the PMIC charges above it: the only charger write of the
// load.
static void axp_load_target(struct axp2101 *axp)
{
	unsigned int sel = min(axp->cv_sel, axp->cv_max_sel);

	if (sel != axp->cv_sel)
		axp_set_charge_voltage(axp, axp_cv_mv[sel] * 1000);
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

	if (axp->dcdc3_pwm)
		regmap_update_bits(axp->regmap, AXP_DCDC_PWM, BIT(4), BIT(4));
	axp2101_setup_dt(axp);
	axp_load_model(axp);
	axp2101_read_charger(axp);
	ret = axp_read_chip(axp);
	if (ret < 0)
		return dev_err_probe(dev, ret, "charger not read\n");

	psy_cfg.fwnode = dev_fwnode(dev);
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

	axp_load_target(axp);

	INIT_DELAYED_WORK(&axp->work, axp_battery_check);
	ret = devm_add_action_or_reset(dev, axp2101_cancel_work, axp);
	if (ret)
		return ret;
	queue_delayed_work(system_freezable_wq, &axp->work, msecs_to_jiffies(POLL_MS));

	if (client->irq > 0) {
		axp->vbus_reads = VBUS_READS;	// the state at probe
		axp->has_irq = true;
		axp2101_setup_irq(axp);
		ret = devm_request_threaded_irq(dev, client->irq, NULL, axp2101_irq,
						IRQF_ONESHOT, "axp2101", axp);
		if (ret)
			return dev_err_probe(dev, ret, "IRQ %d not requested\n", client->irq);
	}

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

// At power off and restart: the poll stops; the PMIC is left as it is (the
// charge voltage, the currents and a charger held off at the target stay
// for while the player is off and for the next boot).
static void axp2101_shutdown(struct i2c_client *client)
{
	struct axp2101 *axp = i2c_get_clientdata(client);

	if (client->irq > 0)
		disable_irq(client->irq);
	cancel_delayed_work_sync(&axp->work);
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
	struct i2c_client *client = to_i2c_client(dev);

	// A status the interrupt could not clear keeps the pin low: no edge.
	if (client->irq > 0)
		axp2101_setup_irq(axp);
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
