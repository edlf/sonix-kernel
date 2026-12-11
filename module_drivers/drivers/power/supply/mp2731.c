// SPDX-License-Identifier: GPL-2.0
//
// mp2731 -- the Monolithic Power MP2731 battery charger of the HiBy R3 Pro
// II, as the power supply "mp2731-charger" (type USB), ported from the open
// 4.4 module of the same name.
//
//   compatible = "mps,mp2731";
//   reg = <0x4b>;
//   interrupts = <...>;                 the INT pin, falling edge; wakes
//                                       the system
//   otg-gpios = <...>;                  optional, driven high at probe (PF10)
//   ce-gpios = <...>;                   optional, driven low at probe
//   hiby,source-supply = <&typec>;     optional: the device whose power
//                                       supply says what the cable gives
//                                       (the tcpm port of the fusb302)
//   mps,input-current-limit-microamp    default 500000
//   mps,charge-current-microamp         default 500000
//   monitored-battery = <&battery>;     a simple-battery node: its
//                                       constant-charge-voltage-max-microvolt
//                                       is the most the battery is charged to
//   mps,battery-regulation-microvolt    the same, without monitored-battery;
//                                       default 4200000 (the chip's own)
//   mps,termination-current-microamp    default 120000
//   mps,precharge-current-microamp      default 120000
//   mps,minimum-sys-microvolt           default 3500000
//   mps,input-regulation-microvolt      default 4500000
//   mps,otg-microvolt                   default 5000000
//   mps,otg-current-limit-microamp      default 1000000
//   mps,thermal-regulation-celsius      default 120
//   mps,input-suspend-current-microamp  default 100000
//   usb-otg-vbus { ... };               the OTG boost, as a regulator for
//                                       the fusb302's vbus-supply
//
// and the board's and the battery's, each left as the chip has it when
// absent:
//
//   mps,ilim-pin-enable = <0|1>         EN_ILIM: the ILIM pin's resistor
//                                       limits the input current as well
//   mps,stat-pin-enable = <0|1>         STAT_EN: the STAT pin shows charging
//   mps,usb-detection-enable = <0|1>    USB_DET_EN: the chip's own BC1.2
//                                       detection sets the input limit
//   mps,charge-ntc-enable = <0|1>       EN_CHG_NTC: the thermistor stops
//   mps,otg-ntc-enable = <0|1>          EN_OTG_NTC  charging / the boost
//   mps,ntc-thresholds-celsius = <COLD COOL WARM HOT>
//                                       REG16h, the JEITA thresholds of a
//                                       103AT thermistor: COLD 0 or 5, COOL
//                                       0, 5, 10 or 15, WARM 40, 45, 50 or
//                                       55, HOT 55 or 60
//   mps,system-reset-software = <0|1>   SYSRST_SEL: the battery FET reset by
//                                       software (1) or the DISC pin (0)
//   mps,batfet-reset-off-ms             TDISC_H: 500, 2000, 4000 or 8000
//   mps,disc-low-ms                     TDISC_L: 8000, 10000, 12000 or 16000
//
// Loading writes all of these, the watchdog off and the ADC running, at every
// boot (nothing resets the chip: an earlier boot's settings are overwritten).
// The battery regulation voltage is the exception: it is kept as the chip
// holds it, lowered to the battery's maximum if above it. A worker steps the
// input and charge currents towards what the source can give: the source
// supply's voltage and current limit once it gives both (USB PD or Type-C
// current), otherwise, after 5 s, the limits above with the chip's input
// current optimisation (AICO), 100 mA off both per second while the input
// does not hold.
//
// constant_charge_voltage, the battery regulation voltage, is writable from
// 4000000 uV up to constant_charge_voltage_max, the battery's maximum (a
// higher value is refused), in 10 mV steps. It starts as the chip holds it
// (kept over a restart and power off, 4.20 V after a power loss);
// /module_driver/charger_setup.sh sets it at boot from the player's flag.
//
// On the power supply, beyond the standard properties:
//
//   step_charging_enabled   0 stops charging and leaves the input path on
//                           (CHG_CONFIG = 0); 1 charges. The name of the
//                           4.4 property the player writes.
//   input_suspend           1 caps the input current at the suspend current
//   charge_limit_percent    the battery level (of the power supply
//                           "battery", the fuel gauge) at which charging
//                           stops: 50 to 100, 100 (the default) for none
//   charge_limit_held       1 while charging is stopped at the limit
//
// The gauge reads a few percent lower within seconds of charging stopping:
// charging starts again 3 % below the lowest level of the 5 minutes after it
// stopped (counted at most 10 % below the limit). While the cable is in and a
// limit is set a wakeup source is held, since nothing would watch the level
// in suspend.

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_wakeirq.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/workqueue.h>

#define MP2731_MANUFACTURER	"MonolithicPower"
#define MP2731_ID		0

#define LIMIT_BATTERY		"cw2015-battery"	// the fuel gauge (mainline cw2015 driver)
#define LIMIT_HYSTERESIS	3		// percent below the settled level
#define LIMIT_MIN		50		// percent; a lower limit is refused
#define LIMIT_SETTLE		(300 * HZ)	// the level settling once charging stops
#define LIMIT_SETTLE_DROP	10		// percent; the most the settled level counts below the limit

// The limit the driver starts with; also mp2731.charge_limit_percent= on the
// kernel command line.
static int charge_limit_percent = 100;
module_param(charge_limit_percent, int, 0444);
MODULE_PARM_DESC(charge_limit_percent, "battery level at which charging stops at boot");

enum mp2731_fields {
	F_EN_HIZ, F_EN_ILIM, F_IIN_LIM,				// REG00
	F_REG_RST, F_VIN_MIN,					// REG01
	F_EN_OTG_NTC, F_EN_CHG_NTC, F_TJ_REG, F_AICO_EN,	// REG02
	F_ADC_START, F_ADC_RATE, F_VIN_DSCHG, F_IIN_DSCHG,	// REG03
	F_STAT_EN, F_CHG_CONFIG, F_VSYS_MIN,			// REG04
	F_ICC,							// REG05
	F_IPRE, F_ITERM,					// REG06
	F_VBATT_REG,						// REG07
	F_WATCHDOG, F_WD_TR, F_EN_TIMER,			// REG08
	F_SYSRST_SEL, F_TDISC_H, F_TDISC_L,			// REG0A
	F_USB_DET_EN,						// REG0B
	F_VIN_STAT, F_CHG_STAT, F_R0C_0,			// REG0C
	F_WATCHDOG_FAULT, F_OTG_FAULT,
	F_THERMAL_FAULT,	// reported as overheat
	F_BAT_FAULT,		// reported as overvoltage
	F_NTC_FAULT,						// REG0D
	F_ADC_VBATT,						// REG0E, 20 mV
	F_ADC_VNTC,						// REG10
	F_ADC_VIN,						// REG11, 60 mV
	F_ADC_ICHG,						// REG12, 17.5 mA
	F_ADC_IIN,						// REG13, 13.3 mA
	F_IIN_LIM_NOW,		// the IIN_LIM in force, with AICO	// REG14
	F_R15_6, F_R15_5,					// REG15
	F_R16_5, F_R16_4_3, F_R16_2_1, F_R16_0,			// REG16
	F_TIMER_FAULT, F_PART_NUM,				// REG17

	F_MAX_FIELDS
};

static const struct reg_field mp2731_reg_fields[] = {
	[F_EN_HIZ]		= REG_FIELD(0x00, 7, 7),
	[F_EN_ILIM]		= REG_FIELD(0x00, 6, 6),
	[F_IIN_LIM]		= REG_FIELD(0x00, 0, 5),
	[F_REG_RST]		= REG_FIELD(0x01, 7, 7),
	[F_VIN_MIN]		= REG_FIELD(0x01, 0, 6),
	[F_EN_OTG_NTC]		= REG_FIELD(0x02, 5, 5),
	[F_EN_CHG_NTC]		= REG_FIELD(0x02, 4, 4),
	[F_TJ_REG]		= REG_FIELD(0x02, 2, 3),
	[F_AICO_EN]		= REG_FIELD(0x02, 0, 0),
	[F_ADC_START]		= REG_FIELD(0x03, 7, 7),
	[F_ADC_RATE]		= REG_FIELD(0x03, 6, 6),
	[F_VIN_DSCHG]		= REG_FIELD(0x03, 3, 5),
	[F_IIN_DSCHG]		= REG_FIELD(0x03, 0, 2),
	[F_STAT_EN]		= REG_FIELD(0x04, 6, 6),
	[F_CHG_CONFIG]		= REG_FIELD(0x04, 4, 5),
	[F_VSYS_MIN]		= REG_FIELD(0x04, 1, 3),
	[F_ICC]			= REG_FIELD(0x05, 0, 6),
	[F_IPRE]		= REG_FIELD(0x06, 4, 7),
	[F_ITERM]		= REG_FIELD(0x06, 0, 3),
	[F_VBATT_REG]		= REG_FIELD(0x07, 1, 7),
	[F_WATCHDOG]		= REG_FIELD(0x08, 4, 5),
	[F_WD_TR]		= REG_FIELD(0x08, 3, 3),
	[F_EN_TIMER]		= REG_FIELD(0x08, 0, 0),
	[F_SYSRST_SEL]		= REG_FIELD(0x0a, 4, 4),
	[F_TDISC_H]		= REG_FIELD(0x0a, 2, 3),
	[F_TDISC_L]		= REG_FIELD(0x0a, 0, 1),
	[F_USB_DET_EN]		= REG_FIELD(0x0b, 5, 5),
	[F_VIN_STAT]		= REG_FIELD(0x0c, 5, 7),
	[F_CHG_STAT]		= REG_FIELD(0x0c, 3, 4),
	[F_R0C_0]		= REG_FIELD(0x0c, 0, 0),
	[F_WATCHDOG_FAULT]	= REG_FIELD(0x0d, 7, 7),
	[F_OTG_FAULT]		= REG_FIELD(0x0d, 6, 6),
	[F_THERMAL_FAULT]	= REG_FIELD(0x0d, 4, 4),
	[F_BAT_FAULT]		= REG_FIELD(0x0d, 3, 3),
	[F_NTC_FAULT]		= REG_FIELD(0x0d, 0, 2),
	[F_ADC_VBATT]		= REG_FIELD(0x0e, 0, 7),
	[F_ADC_VNTC]		= REG_FIELD(0x10, 0, 7),
	[F_ADC_VIN]		= REG_FIELD(0x11, 0, 7),
	[F_ADC_ICHG]		= REG_FIELD(0x12, 0, 7),
	[F_ADC_IIN]		= REG_FIELD(0x13, 0, 7),
	[F_IIN_LIM_NOW]		= REG_FIELD(0x14, 0, 5),
	[F_R15_6]		= REG_FIELD(0x15, 6, 6),
	[F_R15_5]		= REG_FIELD(0x15, 5, 5),
	[F_R16_5]		= REG_FIELD(0x16, 5, 5),
	[F_R16_4_3]		= REG_FIELD(0x16, 3, 4),
	[F_R16_2_1]		= REG_FIELD(0x16, 1, 2),
	[F_R16_0]		= REG_FIELD(0x16, 0, 0),
	[F_TIMER_FAULT]		= REG_FIELD(0x17, 7, 7),
	[F_PART_NUM]		= REG_FIELD(0x17, 3, 5),
};

static const struct regmap_range mp2731_readonly_reg_ranges[] = {
	regmap_reg_range(0x0c, 0x14),
	regmap_reg_range(0x17, 0x18),
};

static const struct regmap_access_table mp2731_writeable_regs = {
	.no_ranges = mp2731_readonly_reg_ranges,
	.n_no_ranges = ARRAY_SIZE(mp2731_readonly_reg_ranges),
};

static const struct regmap_config mp2731_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x18,
	.cache_type = REGCACHE_NONE,	// every register volatile, as on 4.4
	.wr_table = &mp2731_writeable_regs,
};

// Value to register conversions: a range (min, max, step) or a table.
enum mp2731_table_ids {
	TBL_IILIM,
	TBL_ICC,
	TBL_ITERM,
	TBL_IPRECHG,
	TBL_VBATT_REG,
	TBL_OTGV,
	TBL_SYSVMIN,
	TBL_VINMIN,
	// lookup tables
	TBL_TREG,
	TBL_OTGI,
};

static const u32 mp2731_treg_tbl[] = { 60, 80, 100, 120 };	// degrees C
static const u32 mp2731_otgi_tbl[] = {				// uA
	500000, 800000, 1100000, 1500000, 1800000, 2100000, 2400000, 3000000
};

static const struct {
	u32 min, max, step;
	const u32 *tbl;
	u32 size;
} mp2731_tables[] = {
	[TBL_IILIM]	= { 100000, 3250000, 50000 },	// uA
	[TBL_ICC]	= { 320000, 4520000, 40000 },	// uA
	[TBL_ITERM]	= { 120000, 720000, 40000 },	// uA
	[TBL_IPRECHG]	= { 150000, 750000, 40000 },	// uA
	[TBL_VBATT_REG]	= { 3400000, 4670000, 10000 },	// uV
	[TBL_OTGV]	= { 4800000, 5500000, 100000 },	// uV
	[TBL_SYSVMIN]	= { 3000000, 3750000, 150000 },	// uV
	[TBL_VINMIN]	= { 3700000, 15200000, 100000 },	// uV
	[TBL_TREG]	= { .tbl = mp2731_treg_tbl, .size = ARRAY_SIZE(mp2731_treg_tbl) },
	[TBL_OTGI]	= { .tbl = mp2731_otgi_tbl, .size = ARRAY_SIZE(mp2731_otgi_tbl) },
};

// The highest setting at or below value, the lowest if there is none.
static u8 mp2731_find_idx(u32 value, enum mp2731_table_ids id)
{
	u32 idx, size;

	if (mp2731_tables[id].tbl) {
		const u32 *tbl = mp2731_tables[id].tbl;

		size = mp2731_tables[id].size;
		for (idx = 1; idx < size && tbl[idx] <= value; idx++)
			;
	} else {
		u32 min = mp2731_tables[id].min, step = mp2731_tables[id].step;

		size = (mp2731_tables[id].max - min) / step + 1;
		for (idx = 1; idx < size && idx * step + min <= value; idx++)
			;
	}

	return idx - 1;
}

// CHG_STAT
enum mp2731_status {
	STATUS_NOT_CHARGING,
	STATUS_PRE_CHARGING,
	STATUS_FAST_CHARGING,
	STATUS_TERMINATION_DONE,
};

struct mp2731_state {
	u8 online;		// VIN_STAT neither 0 (no input) nor 7 (OTG)
	u8 vin_stat;
	u8 chrg_status;
	u8 r0c_0;
	u8 wd_fault;
	u8 otg_fault;
	u8 thermal_fault;
	u8 bat_fault;
	u8 ntc_fault;
	u8 timer_fault;
};

// The worker stages.
enum {
	STAGE_STEP_DOWN = 1,	// fall 100 mA per run until the input holds
	STAGE_DETECT,		// find out what the source is
	STAGE_IDLE,		// currents written; wait for a change
};

struct mp2731_device {
	struct i2c_client *client;
	struct device *dev;
	struct power_supply *charger;
	struct regmap *rmap;
	struct regmap_field *rmap_fields[F_MAX_FIELDS];
	struct device_node *source_np;	// hiby,source-supply, or NULL

	struct notifier_block psy_nb;
	struct delayed_work charge_work;

	// Settings, uA / uV / degrees C.
	int input_limit;
	int charge_limit;
	int vbat_target;	// constant_charge_voltage
	int vbat_max;		// the battery's maximum, from the device tree
	int iterm;
	int iprechg;
	int sysvmin;
	int vinmin;
	int otg_voltage;
	int otg_current;
	int treg;
	int input_suspend_current;

	struct mutex lock;	// everything below
	struct mp2731_state state;
	bool usb_otg;		// the boost is on (the regulator)
	bool charge_enabled;	// step_charging_enabled
	bool input_suspend;
	bool changed;		// something the worker reads has changed
	int temp_errors;	// NTC reads in a row that gave nothing
	int temp;		// last temperature, tenths of degree C

	// The worker's own.
	int stage;
	int online;		// state.online, as the worker last took it
	int retries;
	int iin;		// input current it aims at, uA
	int ichg;		// charge current it aims at, uA
	bool apply;		// it has currents to write
	bool stepped_down;	// a step down is in progress

	int limit_percent;	// charge_limit_percent, 100 for none
	bool limit_held;	// charging stopped at the limit
	bool limit_awake;	// limit_ws held
	struct wakeup_source *limit_ws;
	int limit_at;		// the limit charging is held at
	int limit_floor;	// the lowest level since the hold, while it settles
	unsigned long limit_since;	// jiffies at the hold
};

static int mp2731_field_read(struct mp2731_device *mp, enum mp2731_fields field)
{
	unsigned int val;
	int ret;

	ret = regmap_field_read(mp->rmap_fields[field], &val);
	return ret < 0 ? ret : val;
}

static int mp2731_field_write(struct mp2731_device *mp, enum mp2731_fields field, u8 val)
{
	return regmap_field_write(mp->rmap_fields[field], val);
}

// A field written only when it holds another value.
static int mp2731_update(struct mp2731_device *mp, enum mp2731_fields field, u8 val)
{
	int ret = mp2731_field_read(mp, field);

	if (ret < 0)
		return ret;
	return ret == val ? 0 : mp2731_field_write(mp, field, val);
}

// CHG_CONFIG from the state: 3 boost, 1 charge, 0 neither. Under mp->lock.
static int mp2731_write_chg_config(struct mp2731_device *mp)
{
	u8 val;

	lockdep_assert_held(&mp->lock);
	if (mp->usb_otg)
		val = 3;
	else
		val = mp->charge_enabled && !mp->limit_held ? 1 : 0;
	return mp2731_update(mp, F_CHG_CONFIG, val);
}

static int mp2731_get_chip_state(struct mp2731_device *mp, struct mp2731_state *state)
{
	const struct {
		enum mp2731_fields id;
		u8 *data;
	} fields[] = {
		{ F_VIN_STAT,		&state->vin_stat },
		{ F_CHG_STAT,		&state->chrg_status },
		{ F_R0C_0,		&state->r0c_0 },
		{ F_WATCHDOG_FAULT,	&state->wd_fault },
		{ F_OTG_FAULT,		&state->otg_fault },
		{ F_THERMAL_FAULT,	&state->thermal_fault },
		{ F_BAT_FAULT,		&state->bat_fault },
		{ F_NTC_FAULT,		&state->ntc_fault },
		{ F_TIMER_FAULT,	&state->timer_fault },
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(fields); i++) {
		ret = mp2731_field_read(mp, fields[i].id);
		if (ret < 0)
			return ret;
		*fields[i].data = ret;
	}

	state->online = state->vin_stat != 0 && state->vin_stat != 7;

	// The safety timer ran out: switching it off and on restarts it.
	if (state->timer_fault) {
		mp2731_field_write(mp, F_EN_TIMER, 0);
		mp2731_field_write(mp, F_EN_TIMER, 1);
	}

	return 0;
}

static int mp2731_get_property(struct power_supply *psy, enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct mp2731_device *mp = power_supply_get_drvdata(psy);
	struct mp2731_state state;
	int ret;

	mutex_lock(&mp->lock);
	state = mp->state;
	mutex_unlock(&mp->lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if (!state.online)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (state.chrg_status == STATUS_NOT_CHARGING)
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else if (state.chrg_status == STATUS_TERMINATION_DONE)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		break;

	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		if (!state.online || state.chrg_status == STATUS_NOT_CHARGING ||
		    state.chrg_status == STATUS_TERMINATION_DONE)
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		else if (state.chrg_status == STATUS_PRE_CHARGING)
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
		else
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
		break;

	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = MP2731_MANUFACTURER;
		break;

	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "MP2731";
		break;

	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = state.online;
		break;

	case POWER_SUPPLY_PROP_HEALTH:
		if (state.wd_fault)
			val->intval = POWER_SUPPLY_HEALTH_WATCHDOG_TIMER_EXPIRE;
		else if (state.thermal_fault)
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (state.bat_fault)
			val->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else if (state.ntc_fault == 0)
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		else if (state.ntc_fault == 2)
			val->intval = POWER_SUPPLY_HEALTH_WARM;
		else if (state.ntc_fault == 3)
			val->intval = POWER_SUPPLY_HEALTH_COOL;
		else if (state.ntc_fault == 5)
			val->intval = POWER_SUPPLY_HEALTH_COLD;
		else if (state.ntc_fault == 6)
			val->intval = POWER_SUPPLY_HEALTH_HOT;
		else
			val->intval = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
		break;

	case POWER_SUPPLY_PROP_CURRENT_NOW:	// into the battery, measured
		ret = mp2731_field_read(mp, F_ADC_ICHG);
		if (ret < 0)
			return ret;
		val->intval = ret * 17500;
		break;

	case POWER_SUPPLY_PROP_VOLTAGE_NOW:	// of the battery, measured
		ret = mp2731_field_read(mp, F_ADC_VBATT);
		if (ret < 0)
			return ret;
		val->intval = ret * 20000;
		break;

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = READ_ONCE(mp->charge_limit);
		break;

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX:
		val->intval = mp2731_tables[TBL_ICC].max;
		break;

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = READ_ONCE(mp->vbat_target);
		break;

	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX:
		val->intval = mp->vbat_max;
		break;

	case POWER_SUPPLY_PROP_PRECHARGE_CURRENT:
		val->intval = mp->iprechg;
		break;

	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		val->intval = mp->iterm;
		break;

	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = READ_ONCE(mp->input_limit);
		break;

	case POWER_SUPPLY_PROP_TEMP:
		// Tenths of degree C, from the NTC while charging. Not
		// charging, a fixed 30 C; ten failed reads in a row, 70 C.
		mutex_lock(&mp->lock);
		if (state.chrg_status < STATUS_PRE_CHARGING ||
		    state.chrg_status > STATUS_TERMINATION_DONE) {
			mp->temp_errors = 0;
			val->intval = 300;
		} else {
			ret = mp2731_field_read(mp, F_ADC_VNTC);
			if (ret > 0) {
				mp->temp = ((73000 - ret * 392) / 39 * 65 - 10000) / 1000;
				mp->temp_errors = 0;
			} else {
				mp->temp_errors++;
			}
			val->intval = mp->temp_errors >= 10 ? 700 : mp->temp;
		}
		mutex_unlock(&mp->lock);
		break;

	default:
		return -EINVAL;
	}

	return 0;
}

static void mp2731_mark_changed(struct mp2731_device *mp)
{
	mutex_lock(&mp->lock);
	mp->changed = true;
	mutex_unlock(&mp->lock);
}

// The battery regulation voltage: 4000000 uV up to the battery's maximum,
// at the 10 mV step at or below it.
static int mp2731_set_vbat_target(struct mp2731_device *mp, int uv)
{
	const int min = mp2731_tables[TBL_VBATT_REG].min, step = mp2731_tables[TBL_VBATT_REG].step;
	int ret;

	if (uv < 4000000 || uv > mp->vbat_max)
		return -EINVAL;
	uv = min + (uv - min) / step * step;
	ret = mp2731_update(mp, F_VBATT_REG, mp2731_find_idx(uv, TBL_VBATT_REG));
	if (ret < 0)
		return ret;
	if (uv != READ_ONCE(mp->vbat_target))
		dev_info(mp->dev, "charging to %d uV\n", uv);
	WRITE_ONCE(mp->vbat_target, uv);
	return 0;
}

// The currents are the worker's to write.
static int mp2731_set_property(struct power_supply *psy, enum power_supply_property psp,
			       const union power_supply_propval *val)
{
	struct mp2731_device *mp = power_supply_get_drvdata(psy);
	int ret = 0;

	if (psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE)
		return mp2731_set_vbat_target(mp, val->intval);
	if (val->intval <= 0)
		return -EINVAL;

	mutex_lock(&mp->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		WRITE_ONCE(mp->charge_limit, val->intval);
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		WRITE_ONCE(mp->input_limit, val->intval);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	if (ret >= 0)
		mp->changed = true;
	mutex_unlock(&mp->lock);
	return ret;
}

static int mp2731_property_is_writeable(struct power_supply *psy, enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT ||
	       psp == POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE ||
	       psp == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT;
}

// The battery level, -errno when there is none to read.
static int mp2731_battery_capacity(void)
{
	union power_supply_propval val;
	struct power_supply *psy;
	int ret;

	psy = power_supply_get_by_name(LIMIT_BATTERY);
	if (!psy)
		return -ENODEV;

	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CAPACITY, &val);
	power_supply_put(psy);
	return ret < 0 ? ret : val.intval;
}

// Whether charging is held at the battery level capacity. The lowest level of
// the LIMIT_SETTLE after the hold is the level charging stopped at, at most
// LIMIT_SETTLE_DROP below the limit, and charging starts again
// LIMIT_HYSTERESIS below it. A new limit starts over.
static bool mp2731_limit_hold(struct mp2731_device *mp, int limit, int capacity)
{
	if (!mp->limit_held || limit != mp->limit_at) {
		mp->limit_at = limit;
		mp->limit_floor = capacity;
		mp->limit_since = jiffies;
		return capacity >= limit;
	}
	if (time_before(jiffies, mp->limit_since + LIMIT_SETTLE)) {
		mp->limit_floor = min(mp->limit_floor, capacity);
		return true;
	}
	return capacity > clamp(mp->limit_floor, limit - LIMIT_SETTLE_DROP, limit) - LIMIT_HYSTERESIS;
}

// The charge limit, at every run of the worker. Without a cable, or without a
// limit, charging is never held: the bit would survive the cable going out.
// Without a battery level to judge by, nothing changes.
static void mp2731_charge_limit_update(struct mp2731_device *mp, bool online)
{
	int limit = READ_ONCE(mp->limit_percent);
	bool active = limit < 100 && online;
	bool held = mp->limit_held;

	if (!active) {
		held = false;
	} else {
		int capacity = mp2731_battery_capacity();

		if (capacity >= 0)
			held = mp2731_limit_hold(mp, limit, capacity);
	}

	if (active != mp->limit_awake) {
		mp->limit_awake = active;
		if (active)
			__pm_stay_awake(mp->limit_ws);
		else
			__pm_relax(mp->limit_ws);
	}

	if (held == mp->limit_held)
		return;

	mutex_lock(&mp->lock);
	mp->limit_held = held;
	mp2731_write_chg_config(mp);
	mutex_unlock(&mp->lock);
	dev_info(mp->dev, "charging %s at the %d%% limit\n", held ? "held off" : "released", limit);
	power_supply_changed(mp->charger);
}

// What the source supply gives: true with both its voltage and current limit.
static bool mp2731_source_limits(struct mp2731_device *mp, int *uv, int *ua)
{
	union power_supply_propval voltage = { 0 }, current_max = { 0 };
	struct power_supply *psy;

	if (!mp->source_np)
		return false;
	psy = power_supply_get_by_reference(dev_fwnode(mp->dev), "hiby,source-supply");
	if (IS_ERR_OR_NULL(psy))
		return false;
	power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &voltage);
	power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_MAX, &current_max);
	power_supply_put(psy);

	*uv = voltage.intval;
	*ua = current_max.intval;
	return *uv > 0 && *ua > 0;
}

// The worker: decides the input and charge currents and writes them.
//
// At a change it starts from STAGE_DETECT:
//   - no input: 100 mA, then idle;
//   - otherwise, the source supply's voltage and current limit, if it gives
//     both: its current as input, the power that makes at 4.4 V as charge
//     current, then idle. If it does not answer within 50 runs (5 s): the
//     input and charge current settings, then STAGE_STEP_DOWN.
// STAGE_STEP_DOWN takes 100 mA off both currents per run while there is no
// input, down to 100 mA, and idles once it holds. STAGE_IDLE starts again at
// the next change.
static void mp2731_charge_work(struct work_struct *work)
{
	struct mp2731_device *mp = container_of(to_delayed_work(work), struct mp2731_device,
					       charge_work);
	struct mp2731_state state;
	unsigned int delay = 1000;
	bool changed;
	int uv, ua, ret;

	mutex_lock(&mp->lock);
	changed = mp->changed;
	mp->changed = false;
	if (changed)
		mp->online = mp->state.online;
	state = mp->state;
	mutex_unlock(&mp->lock);

	// The state disagrees with itself (an input but no charging, or the
	// other way round): read it again.
	if ((state.vin_stat != 0 && state.vin_stat != 7) != (state.chrg_status != 0) &&
	    mp2731_get_chip_state(mp, &state) >= 0) {
		mutex_lock(&mp->lock);
		mp->state = state;
		mutex_unlock(&mp->lock);
	}

	switch (mp->stage) {
	case STAGE_DETECT:
		if (!mp->online) {
			mp->apply = true;
			mp->iin = 100000;
			mp->ichg = 100000;
			mp->stage = STAGE_IDLE;
			mp->retries = 0;
			delay = 100;
		} else if (mp2731_source_limits(mp, &uv, &ua)) {
			mp->apply = true;
			mp->iin = ua;
			mp->ichg = uv / 1000 * (ua / 1000) / 4400 * 1000;
			mp->stage = STAGE_IDLE;
			mp->retries = 0;
		} else if (++mp->retries < 50) {
			delay = 100;
		} else {
			mp->apply = true;
			mp->iin = READ_ONCE(mp->input_limit);
			mp->ichg = READ_ONCE(mp->charge_limit);
			mp->stepped_down = true;
			mp->stage = STAGE_STEP_DOWN;
			mp->retries = 0;
		}
		break;

	case STAGE_STEP_DOWN:
		if (!state.vin_stat)
			mp->stepped_down = false;
		if (mp->stepped_down) {
			mp->stage = STAGE_IDLE;
			break;
		}

		mp->stepped_down = true;
		mp->apply = true;
		mp->iin -= 100000;
		mp->ichg -= 100000;
		if (mp->iin <= 100000 || mp->ichg <= 100000) {
			mp->iin = 100000;
			mp->ichg = 100000;
			mp->stage = STAGE_IDLE;
		} else {
			delay = 100;
		}
		break;

	case STAGE_IDLE:
	default:
		if (!changed)
			break;
		mp->apply = true;
		mp->iin = 100000;
		mp->ichg = 100000;
		mp->stage = STAGE_DETECT;
		break;
	}

	if (mp->apply) {
		int limit, iin, ichg;

		mutex_lock(&mp->lock);
		limit = mp->input_suspend ? mp->input_suspend_current : READ_ONCE(mp->input_limit);
		iin = min(mp->iin, limit);
		ichg = min(mp->ichg, READ_ONCE(mp->charge_limit));

		ret = mp2731_field_write(mp, F_IIN_LIM, mp2731_find_idx(iin, TBL_IILIM));
		if (ret < 0)
			dev_err(mp->dev, "cannot write IIN_LIM: %d\n", ret);
		ret = mp2731_field_write(mp, F_ICC, mp2731_find_idx(ichg, TBL_ICC));
		if (ret < 0)
			dev_err(mp->dev, "cannot write ICC: %d\n", ret);

		mp2731_write_chg_config(mp);
		if (!mp->usb_otg && mp->charge_enabled && !mp->limit_held)
			mp2731_field_write(mp, F_AICO_EN, 1);
		mutex_unlock(&mp->lock);

		mp->apply = false;
	}

	mp2731_charge_limit_update(mp, state.online);

	queue_delayed_work(system_freezable_wq, &mp->charge_work, msecs_to_jiffies(delay));
}

// A change of the source supply counts as a change for the worker.
static int mp2731_psy_notifier(struct notifier_block *nb, unsigned long event, void *data)
{
	struct mp2731_device *mp = container_of(nb, struct mp2731_device, psy_nb);
	struct power_supply *psy = data;

	if (event == PSY_EVENT_PROP_CHANGED && mp->source_np && psy->dev.of_node == mp->source_np)
		mp2731_mark_changed(mp);

	return NOTIFY_OK;
}

static irqreturn_t mp2731_irq(int irq, void *data)
{
	struct mp2731_device *mp = data;
	struct mp2731_state state, old;

	// An interrupt on the way into suspend is a wake event too: without
	// this the suspend goes on and the cable is missed.
	if (device_may_wakeup(mp->dev))
		pm_wakeup_event(mp->dev, 0);

	if (mp2731_get_chip_state(mp, &state) < 0)
		return IRQ_HANDLED;

	mutex_lock(&mp->lock);
	old = mp->state;
	if (!memcmp(&old, &state, sizeof(state))) {
		mutex_unlock(&mp->lock);
		return IRQ_HANDLED;
	}
	if (old.online != state.online)
		mp->changed = true;
	mp->state = state;
	mutex_unlock(&mp->lock);

	power_supply_changed(mp->charger);
	return IRQ_HANDLED;
}

static struct mp2731_device *mp2731_from_psy_dev(struct device *dev)
{
	return power_supply_get_drvdata(dev_get_drvdata(dev));
}

static ssize_t step_charging_enabled_show(struct device *dev, struct device_attribute *attr,
					  char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(mp2731_from_psy_dev(dev)->charge_enabled));
}

static ssize_t step_charging_enabled_store(struct device *dev, struct device_attribute *attr,
					   const char *buf, size_t count)
{
	struct mp2731_device *mp = mp2731_from_psy_dev(dev);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	mutex_lock(&mp->lock);
	mp->charge_enabled = val;
	mp->changed = true;
	ret = mp2731_write_chg_config(mp);
	mutex_unlock(&mp->lock);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_RW(step_charging_enabled);

static ssize_t input_suspend_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(mp2731_from_psy_dev(dev)->input_suspend));
}

static ssize_t input_suspend_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct mp2731_device *mp = mp2731_from_psy_dev(dev);
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	mutex_lock(&mp->lock);
	mp->input_suspend = val;
	mp->changed = true;
	mutex_unlock(&mp->lock);
	return count;
}
static DEVICE_ATTR_RW(input_suspend);

// With AICO on, the input current limit the chip settled on; otherwise the
// ADC.
static ssize_t input_current_now_show(struct device *dev, struct device_attribute *attr,
				      char *buf)
{
	struct mp2731_device *mp = mp2731_from_psy_dev(dev);
	int ret;

	ret = mp2731_field_read(mp, F_AICO_EN);
	if (ret > 0) {
		ret = mp2731_field_read(mp, F_IIN_LIM_NOW);
		if (ret < 0)
			return ret;
		return sysfs_emit(buf, "%d\n", ret * 50000 + 100000);
	}
	ret = mp2731_field_read(mp, F_ADC_IIN);
	if (ret < 0)
		return ret;
	return sysfs_emit(buf, "%d\n", ret * 13300);
}
static DEVICE_ATTR_RO(input_current_now);

static ssize_t input_voltage_now_show(struct device *dev, struct device_attribute *attr,
				      char *buf)
{
	int ret = mp2731_field_read(mp2731_from_psy_dev(dev), F_ADC_VIN);

	if (ret < 0)
		return ret;
	return sysfs_emit(buf, "%d\n", ret * 60000);
}
static DEVICE_ATTR_RO(input_voltage_now);

static ssize_t charge_limit_percent_show(struct device *dev, struct device_attribute *attr,
					 char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(mp2731_from_psy_dev(dev)->limit_percent));
}

static ssize_t charge_limit_percent_store(struct device *dev, struct device_attribute *attr,
					  const char *buf, size_t count)
{
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;
	if (val < LIMIT_MIN || val > 100)
		return -EINVAL;

	WRITE_ONCE(mp2731_from_psy_dev(dev)->limit_percent, val);
	return count;
}
static DEVICE_ATTR_RW(charge_limit_percent);

static ssize_t charge_limit_held_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(mp2731_from_psy_dev(dev)->limit_held));
}
static DEVICE_ATTR_RO(charge_limit_held);

static struct attribute *mp2731_psy_attrs[] = {
	&dev_attr_step_charging_enabled.attr,
	&dev_attr_input_suspend.attr,
	&dev_attr_input_current_now.attr,
	&dev_attr_input_voltage_now.attr,
	&dev_attr_charge_limit_percent.attr,
	&dev_attr_charge_limit_held.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mp2731_psy);

static enum power_supply_property mp2731_props[] = {
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_PRECHARGE_CURRENT,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc mp2731_psy_desc = {
	.name = "mp2731-charger",	// the player and the 4.4 fusb302 know it so
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = mp2731_props,
	.num_properties = ARRAY_SIZE(mp2731_props),
	.get_property = mp2731_get_property,
	.set_property = mp2731_set_property,
	.property_is_writeable = mp2731_property_is_writeable,
};

// The OTG boost, for the Type-C port controller to switch.
static int mp2731_otg_set(struct regulator_dev *rdev, bool on)
{
	struct mp2731_device *mp = rdev_get_drvdata(rdev);
	int ret;

	mutex_lock(&mp->lock);
	mp->usb_otg = on;
	mp->changed = true;
	ret = mp2731_write_chg_config(mp);
	mutex_unlock(&mp->lock);
	return ret;
}

static int mp2731_otg_enable(struct regulator_dev *rdev)
{
	return mp2731_otg_set(rdev, true);
}

static int mp2731_otg_disable(struct regulator_dev *rdev)
{
	return mp2731_otg_set(rdev, false);
}

static int mp2731_otg_is_enabled(struct regulator_dev *rdev)
{
	struct mp2731_device *mp = rdev_get_drvdata(rdev);

	return READ_ONCE(mp->usb_otg);
}

static const struct regulator_ops mp2731_otg_ops = {
	.enable = mp2731_otg_enable,
	.disable = mp2731_otg_disable,
	.is_enabled = mp2731_otg_is_enabled,
};

static const struct regulator_desc mp2731_otg_desc = {
	.name = "usb-otg-vbus",
	.of_match = "usb-otg-vbus",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &mp2731_otg_ops,
	.fixed_uV = 5000000,
	.n_voltages = 1,
};

// One optional device tree value into a field: as is (TBL NULL, a 0 or 1), or
// the index of the value in TBL. Absent, or not one of TBL, the field is left.
static int mp2731_dt_field(struct mp2731_device *mp, const char *prop, u32 val,
			   enum mp2731_fields field, const u32 *tbl, unsigned int n)
{
	unsigned int i;

	if (!tbl)
		return mp2731_field_write(mp, field, !!val);
	for (i = 0; i < n; i++)
		if (tbl[i] == val)
			return mp2731_field_write(mp, field, i);
	dev_warn(mp->dev, "%s: %u is not a value the chip has\n", prop, val);
	return 0;
}

static const u32 mp2731_cold_tbl[] = { 0, 5 };			// VTH_COLD
static const u32 mp2731_cool_tbl[] = { 0, 5, 10, 15 };		// VTH_COOL
static const u32 mp2731_warm_tbl[] = { 40, 45, 50, 55 };	// VTH_WARM
static const u32 mp2731_hot_tbl[] = { 60, 55 };			// VTH_HOT
static const u32 mp2731_tdisc_h_tbl[] = { 500, 2000, 4000, 8000 };
static const u32 mp2731_tdisc_l_tbl[] = { 8000, 10000, 12000, 16000 };

// The board's and the battery's settings (see the top).
static int mp2731_dt_setup(struct mp2731_device *mp)
{
	const struct {
		const char *prop;
		enum mp2731_fields field;
		const u32 *tbl;
		unsigned int n;
	} props[] = {
		{ "mps,ilim-pin-enable",	F_EN_ILIM },
		{ "mps,stat-pin-enable",	F_STAT_EN },
		{ "mps,usb-detection-enable",	F_USB_DET_EN },
		{ "mps,charge-ntc-enable",	F_EN_CHG_NTC },
		{ "mps,otg-ntc-enable",		F_EN_OTG_NTC },
		{ "mps,system-reset-software",	F_SYSRST_SEL },
		{ "mps,batfet-reset-off-ms",	F_TDISC_H, mp2731_tdisc_h_tbl,
						ARRAY_SIZE(mp2731_tdisc_h_tbl) },
		{ "mps,disc-low-ms",		F_TDISC_L, mp2731_tdisc_l_tbl,
						ARRAY_SIZE(mp2731_tdisc_l_tbl) },
	};
	const char *ntc = "mps,ntc-thresholds-celsius";
	unsigned int i;
	u32 val, t[4];
	int ret;

	for (i = 0; i < ARRAY_SIZE(props); i++) {
		if (device_property_read_u32(mp->dev, props[i].prop, &val))
			continue;
		ret = mp2731_dt_field(mp, props[i].prop, val, props[i].field, props[i].tbl,
				      props[i].n);
		if (ret < 0)
			return ret;
	}

	if (!device_property_read_u32_array(mp->dev, ntc, t, 4)) {
		ret = mp2731_dt_field(mp, ntc, t[0], F_R16_0, mp2731_cold_tbl,
				      ARRAY_SIZE(mp2731_cold_tbl));
		if (ret >= 0)
			ret = mp2731_dt_field(mp, ntc, t[1], F_R16_2_1, mp2731_cool_tbl,
					      ARRAY_SIZE(mp2731_cool_tbl));
		if (ret >= 0)
			ret = mp2731_dt_field(mp, ntc, t[2], F_R16_4_3, mp2731_warm_tbl,
					      ARRAY_SIZE(mp2731_warm_tbl));
		if (ret >= 0)
			ret = mp2731_dt_field(mp, ntc, t[3], F_R16_5, mp2731_hot_tbl,
					      ARRAY_SIZE(mp2731_hot_tbl));
		if (ret < 0)
			return ret;
	}
	return 0;
}

// The battery regulation voltage as the chip holds it (user space's from
// before the restart or power off, 4.20 V after a power loss), lowered to
// the battery's maximum if above it; the maximum if below 4.00 V.
static int mp2731_read_vbat_target(struct mp2731_device *mp)
{
	int ret, uv;

	ret = mp2731_field_read(mp, F_VBATT_REG);
	if (ret < 0)
		return ret;
	uv = mp2731_tables[TBL_VBATT_REG].min + ret * mp2731_tables[TBL_VBATT_REG].step;
	if (uv > mp->vbat_max)
		dev_info(mp->dev, "the chip charges to %d uV, above the battery's %d uV\n",
			 uv, mp->vbat_max);
	mp->vbat_target = uv < 4000000 ? mp->vbat_max : min(uv, mp->vbat_max);
	dev_info(mp->dev, "charging to %d uV, at most %d uV\n", mp->vbat_target, mp->vbat_max);
	return 0;
}

// Everything but the battery regulation voltage, at every boot, without a
// reset; that one only when it changes.
static int mp2731_hw_init(struct mp2731_device *mp)
{
	const struct {
		enum mp2731_fields id;
		u8 value;
	} init[] = {
		{ F_IIN_LIM,	mp2731_find_idx(mp->input_limit, TBL_IILIM) },
		{ F_ICC,	mp2731_find_idx(mp->charge_limit, TBL_ICC) },
		{ F_ITERM,	mp2731_find_idx(mp->iterm, TBL_ITERM) },
		{ F_IPRE,	mp2731_find_idx(mp->iprechg, TBL_IPRECHG) },
		{ F_VSYS_MIN,	mp2731_find_idx(mp->sysvmin, TBL_SYSVMIN) },
		{ F_VIN_MIN,	mp2731_find_idx(mp->vinmin, TBL_VINMIN) },
		{ F_VIN_DSCHG,	mp2731_find_idx(mp->otg_voltage, TBL_OTGV) },
		{ F_IIN_DSCHG,	mp2731_find_idx(mp->otg_current, TBL_OTGI) },
		{ F_TJ_REG,	mp2731_find_idx(mp->treg, TBL_TREG) },
		{ F_ADC_RATE,	1 },	// the ADC converts continuously once started
		{ F_R15_6,	0 },	// no interrupt in input voltage regulation
		{ F_R15_5,	0 },	// nor in input current regulation
		{ F_CHG_CONFIG,	1 },
		{ F_AICO_EN,	1 },
	};
	unsigned int i;
	int ret;

	// The watchdog off first: when it runs out it puts most registers
	// back to their defaults.
	mp2731_field_write(mp, F_WD_TR, 1);
	ret = mp2731_field_write(mp, F_WATCHDOG, 0);
	if (ret < 0)
		return ret;

	ret = mp2731_read_vbat_target(mp);
	if (ret < 0)
		return ret;
	ret = mp2731_update(mp, F_VBATT_REG, mp2731_find_idx(mp->vbat_target, TBL_VBATT_REG));
	if (ret < 0)
		return ret;

	for (i = 0; i < ARRAY_SIZE(init); i++) {
		ret = mp2731_field_write(mp, init[i].id, init[i].value);
		if (ret < 0)
			return ret;
	}
	ret = mp2731_dt_setup(mp);
	if (ret < 0)
		return ret;

	// The 4.4 driver never set ADC_START here: it left the ADC to the
	// chip's own start. Started, as resume does.
	mp2731_field_write(mp, F_ADC_START, 1);

	return mp2731_get_chip_state(mp, &mp->state);
}

static void mp2731_read_settings(struct mp2731_device *mp)
{
	const struct {
		const char *name;
		int *value;
		int def;
	} props[] = {
		{ "mps,input-current-limit-microamp",	&mp->input_limit, 500000 },
		{ "mps,charge-current-microamp",	&mp->charge_limit, 500000 },
		{ "mps,battery-regulation-microvolt",	&mp->vbat_target, 4200000 },
		{ "mps,termination-current-microamp",	&mp->iterm, 120000 },
		{ "mps,precharge-current-microamp",	&mp->iprechg, 120000 },
		{ "mps,minimum-sys-microvolt",		&mp->sysvmin, 3500000 },
		{ "mps,input-regulation-microvolt",	&mp->vinmin, 4500000 },
		{ "mps,otg-microvolt",			&mp->otg_voltage, 5000000 },
		{ "mps,otg-current-limit-microamp",	&mp->otg_current, 1000000 },
		{ "mps,thermal-regulation-celsius",	&mp->treg, 120 },
		{ "mps,input-suspend-current-microamp",	&mp->input_suspend_current, 100000 },
	};
	struct device_node *bat;
	unsigned int i;
	u32 val;

	for (i = 0; i < ARRAY_SIZE(props); i++)
		*props[i].value = device_property_read_u32(mp->dev, props[i].name, &val) ?
				  props[i].def : val;

	// The battery's maximum: monitored-battery's
	// constant-charge-voltage-max-microvolt, or the regulation voltage
	// above. The target starts there, until mp2731_hw_init() reads the
	// chip.
	bat = of_parse_phandle(mp->dev->of_node, "monitored-battery", 0);
	if (bat && !of_property_read_u32(bat, "constant-charge-voltage-max-microvolt", &val))
		mp->vbat_target = val;
	of_node_put(bat);
	mp->vbat_target = clamp(mp->vbat_target, 4000000, (int)mp2731_tables[TBL_VBATT_REG].max);
	mp->vbat_max = mp->vbat_target;
}

// The charge enable bit as user space left it, without the limit's hold and
// without the boost, and a second for the chip to settle before the power
// goes: a player switched off at its limit must not meet the next cable with
// a charger that does nothing.
static void mp2731_release(struct mp2731_device *mp)
{
	cancel_delayed_work_sync(&mp->charge_work);
	mutex_lock(&mp->lock);
	mp->usb_otg = false;
	mp->limit_held = false;
	mp2731_write_chg_config(mp);
	mutex_unlock(&mp->lock);
	msleep(1000);
}

static void mp2731_stop(void *data)
{
	struct mp2731_device *mp = data;

	power_supply_unreg_notifier(&mp->psy_nb);
	mp2731_release(mp);
	if (mp->limit_awake)
		__pm_relax(mp->limit_ws);
	wakeup_source_unregister(mp->limit_ws);
	of_node_put(mp->source_np);
}

static int mp2731_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = {};
	struct regulator_config reg_cfg = {};
	struct regulator_dev *rdev;
	struct gpio_desc *gpio;
	struct mp2731_device *mp;
	unsigned int i;
	int ret;

	mp = devm_kzalloc(dev, sizeof(*mp), GFP_KERNEL);
	if (!mp)
		return -ENOMEM;

	mp->client = client;
	mp->dev = dev;
	mp->limit_percent = clamp(charge_limit_percent, LIMIT_MIN, 100);
	mp->charge_enabled = true;
	mp->stage = STAGE_DETECT;
	mp->changed = true;
	mutex_init(&mp->lock);
	INIT_DELAYED_WORK(&mp->charge_work, mp2731_charge_work);
	i2c_set_clientdata(client, mp);
	mp2731_read_settings(mp);

	mp->rmap = devm_regmap_init_i2c(client, &mp2731_regmap_config);
	if (IS_ERR(mp->rmap))
		return dev_err_probe(dev, PTR_ERR(mp->rmap), "no regmap\n");

	for (i = 0; i < ARRAY_SIZE(mp2731_reg_fields); i++) {
		mp->rmap_fields[i] = devm_regmap_field_alloc(dev, mp->rmap, mp2731_reg_fields[i]);
		if (IS_ERR(mp->rmap_fields[i]))
			return PTR_ERR(mp->rmap_fields[i]);
	}

	ret = mp2731_field_read(mp, F_PART_NUM);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read the chip ID\n");
	if (ret != MP2731_ID)
		return dev_err_probe(dev, -ENODEV, "chip ID %d, not an MP2731\n", ret);

	// Both as the 4.4 driver: OTG high, CE low, for good.
	gpio = devm_gpiod_get_optional(dev, "otg", GPIOD_OUT_HIGH);
	if (IS_ERR(gpio))
		return dev_err_probe(dev, PTR_ERR(gpio), "no OTG enable pin\n");
	gpio = devm_gpiod_get_optional(dev, "ce", GPIOD_OUT_LOW);
	if (IS_ERR(gpio))
		return dev_err_probe(dev, PTR_ERR(gpio), "no charge enable pin\n");

	ret = mp2731_hw_init(mp);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot initialise the chip\n");

	mp->source_np = of_parse_phandle(dev->of_node, "hiby,source-supply", 0);
	mp->limit_ws = wakeup_source_register(dev, "mp2731-charge-limit");
	mp->psy_nb.notifier_call = mp2731_psy_notifier;
	ret = power_supply_reg_notifier(&mp->psy_nb);
	if (ret < 0) {
		wakeup_source_unregister(mp->limit_ws);
		of_node_put(mp->source_np);
		return ret;
	}
	// Runs after the power supply, the regulator and the interrupt are
	// gone (devm order); the worker is stopped in remove().
	ret = devm_add_action_or_reset(dev, mp2731_stop, mp);
	if (ret)
		return ret;

	psy_cfg.drv_data = mp;
	psy_cfg.fwnode = dev_fwnode(dev);
	psy_cfg.attr_grp = mp2731_psy_groups;
	mp->charger = devm_power_supply_register(dev, &mp2731_psy_desc, &psy_cfg);
	if (IS_ERR(mp->charger))
		return dev_err_probe(dev, PTR_ERR(mp->charger), "cannot register the power supply\n");

	reg_cfg.dev = dev;
	reg_cfg.driver_data = mp;
	rdev = devm_regulator_register(dev, &mp2731_otg_desc, &reg_cfg);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "cannot register the OTG regulator\n");

	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");
	ret = devm_request_threaded_irq(dev, client->irq, NULL, mp2731_irq,
					IRQF_ONESHOT, dev_name(dev), mp);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request the interrupt\n");

	// The cable wakes the system from suspend.
	device_init_wakeup(dev, true);
	ret = dev_pm_set_wake_irq(dev, client->irq);
	if (ret)
		dev_warn(dev, "the interrupt cannot wake the system: %d\n", ret);

	queue_delayed_work(system_freezable_wq, &mp->charge_work, 1);
	return 0;
}

static void mp2731_remove(struct i2c_client *client)
{
	struct mp2731_device *mp = i2c_get_clientdata(client);

	// The worker calls power_supply_changed(): stopped before the devm
	// actions unregister the supply.
	cancel_delayed_work_sync(&mp->charge_work);
	dev_pm_clear_wake_irq(&client->dev);
	device_init_wakeup(&client->dev, false);
}

static void mp2731_shutdown(struct i2c_client *client)
{
	mp2731_release(i2c_get_clientdata(client));
}

static int mp2731_suspend(struct device *dev)
{
	struct mp2731_device *mp = dev_get_drvdata(dev);

	// The ADC off in suspend.
	return mp2731_field_write(mp, F_ADC_START, 0);
}

static int mp2731_resume(struct device *dev)
{
	struct mp2731_device *mp = dev_get_drvdata(dev);
	struct mp2731_state state;
	int ret;

	ret = mp2731_get_chip_state(mp, &state);
	if (ret < 0)
		return ret;

	mutex_lock(&mp->lock);
	if (mp->state.online != state.online)
		mp->changed = true;
	mp->state = state;
	mutex_unlock(&mp->lock);

	ret = mp2731_field_write(mp, F_ADC_START, 1);
	if (ret < 0)
		return ret;

	// The state may have changed while suspended.
	power_supply_changed(mp->charger);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mp2731_pm, mp2731_suspend, mp2731_resume);

static const struct of_device_id mp2731_of_match[] = {
	{ .compatible = "mps,mp2731" },
	{ }
};
MODULE_DEVICE_TABLE(of, mp2731_of_match);

static const struct i2c_device_id mp2731_i2c_ids[] = {
	{ "mp2731" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mp2731_i2c_ids);

static struct i2c_driver mp2731_driver = {
	.driver = {
		.name = "mp2731-charger",
		.of_match_table = mp2731_of_match,
		.pm = pm_sleep_ptr(&mp2731_pm),
	},
	.probe = mp2731_probe,
	.remove = mp2731_remove,
	.shutdown = mp2731_shutdown,
	.id_table = mp2731_i2c_ids,
};
module_i2c_driver(mp2731_driver);

MODULE_DESCRIPTION("MP2731 battery charger of the HiBy R3 Pro II");
MODULE_LICENSE("GPL");
