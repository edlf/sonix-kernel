// SPDX-License-Identifier: GPL-2.0
//
// hiby_hbc3000 -- the HBC3000 of the HiBy R3 Pro II: a Gowin GW1N FPGA
// between the I2S controller and the two CS43198 DACs. It makes the audio
// clocks from its two crystals (22.5792 and 24.576 MHz), is the I2S clock and
// frame master, unpacks DoP for the DACs, and drives the analog output
// switches on its GPO pins. A port of the 4.4 kernel's sa_sound_hbc3000,
// with the settings the stock sa_sound_hbc3000.sh loaded it with: SPI on the
// JTAG pins, TDO as the run line, the unused crystal powered down only once
// playback runs, the CS43198 clock table.
//
//   compatible = "hiby,hbc3000";
//   power-gpios = <...>;            the FPGA's supply
//   tck-gpios, tms-gpios, tdi-gpios, tdo-gpios = <...>;   its JTAG pins
//   firmware-name = "hbc3000.fw";   optional, this is the default
//
// The configuration is HiBy's and not part of this source: the FS_data array
// of the stock sa_sound_hbc3000.ko (34304 bytes), as a file the firmware
// loader finds (/lib/firmware/hbc3000.fw). It is read at the first
// hbc3000_enable(), as this driver is built in and probes before the root
// file system is there. It goes into the FPGA's SRAM over JTAG, so it is lost
// whenever the FPGA is powered off; the user code it sets tells whether it is
// still there.
//
// Once configured, the JTAG pins carry a 3-wire SPI: TDI data, TCK clock, TMS
// select, 12-bit words MSB first. Bits 11-10 pick the register:
//   0  clock word: bit 9 crystal (1: 24.576 MHz), bits 8-7 clock mode,
//      bits 6-3 bit clock divider, bits 2-0 mode (0 PCM, 1 S/PDIF, 2 DoP)
//   1  GPO group 0, one bit per pin
//   2  GPO group 1
//   3  misc: bit 9 module power-down, bits 8-7 crystal power-downs, bit 6
//      set once loaded, bit 5 clock output off

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "hiby_hbc3000.h"

#define HBC3000_FIRMWARE	"hbc3000.fw"

// JTAG IDCODEs of the FPGAs the configuration is made for.
#define IDCODE_GW1N_1		0x0900281b
#define IDCODE_GW1N_4		0x0100381b
#define IDCODE_GW1N_9C		0x1100481b	// bit 12 ignored

// Gowin JTAG instructions.
#define JTAG_IDCODE		0x11
#define JTAG_USERCODE		0x13
#define JTAG_CONFIG_ENABLE	0x15
#define JTAG_ERASE_SRAM		0x05
#define JTAG_CONFIG_DISABLE	0x3a
#define JTAG_REPROGRAM		0x3c
#define JTAG_WRITE_SRAM		0x17
#define JTAG_STATUS		0x41
#define JTAG_NOOP		0x02

#define REG_GPO0		0x400
#define REG_GPO1		0x800
#define REG_MISC		0xc00

#define MISC_MODULE_PD		BIT(9)
#define MISC_XTAL1_PD		BIT(8)
#define MISC_XTAL2_PD		BIT(7)
#define MISC_LOADED		BIT(6)
#define MISC_CLK_OFF		BIT(5)

#define PROGRAM_TRIES		3

struct hbc3000 {
	struct device *dev;
	struct gpio_desc *power;	// may sleep (the AW95016)
	struct gpio_desc *tck, *tms, *tdi, *tdo;	// SoC pins
	const char *fw_name;

	struct mutex lock;		// enable, disable, loading
	const u8 *fw;			// whole 256-byte pages
	size_t fw_size;
	u32 usercode;			// set by the configuration; 0: unknown
	u32 idcode;

	spinlock_t spi_lock;		// the SPI and everything below
	bool powered;
	bool loaded;			// configured and the pins set for SPI
	bool spdif;
	unsigned int rate;
	int mode;
	u16 misc;
	u16 gpo[2];
};

// The FPGA pins of the two GPO groups.
static const u8 gpo0_pins_gw1n_9c[] = { 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x1b, 0x27, 0x28 };
static const u8 gpo1_pins_gw1n_9c[] = { 0x29 };
static const u8 gpo0_pins_gw1n_1[] = { 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12 };
static const u8 gpo1_pins_gw1n_1[] = { 0x1b, 0x1c, 0x1d, 0x1e, 0x20, 0x21, 0x22, 0x23 };

struct hbc3000_rate {
	u32 rate;
	u8 xtal;	// bit 9
	u8 mode;	// bits 8-7
	u8 div;		// bits 6-3: 0 /1, 1 /2, 2 /4, 3 /6, 4 /8, 5 x2, 6 /12, 7 x4
};

static const struct hbc3000_rate cs43198_table[] = {
	{ 32000, 1, 1, 6 }, { 44100, 0, 1, 4 }, { 48000, 1, 1, 4 },
	{ 64000, 1, 1, 3 }, { 88200, 0, 1, 2 }, { 96000, 1, 1, 2 },
	{ 176400, 0, 1, 1 }, { 192000, 1, 1, 1 }, { 352800, 0, 1, 0 },
	{ 384000, 1, 1, 0 }, { 705600, 0, 1, 5 }, { 768000, 1, 1, 5 },
	{ 2822400, 0, 0, 4 }, { 5644800, 0, 0, 2 }, { 11289600, 0, 0, 1 },
	{ 22579200, 0, 0, 0 },
};

// For the 22.5792 and 24.576 MHz crystals.
static const struct hbc3000_rate spdif_table[] = {
	{ 32000, 1, 2, 6 }, { 44100, 0, 1, 4 }, { 48000, 1, 1, 4 },
	{ 88200, 0, 0, 2 }, { 96000, 1, 0, 2 }, { 176400, 0, 0, 1 },
	{ 192000, 1, 0, 1 },
};

// ---- JTAG, bit-banged ----

static void jtag_tms(struct hbc3000 *h, int tms)
{
	gpiod_set_value(h->tck, 0);
	gpiod_set_value(h->tms, tms);
	gpiod_set_value(h->tck, 1);
}

static void jtag_clocks(struct hbc3000 *h, int n)
{
	while (n--) {
		gpiod_set_value(h->tck, 0);
		gpiod_set_value(h->tck, 1);
	}
}

static void jtag_idle_to_shift_dr(struct hbc3000 *h)
{
	jtag_tms(h, 1);
	jtag_tms(h, 0);
	jtag_tms(h, 0);
}

static void jtag_exit1_to_idle(struct hbc3000 *h)
{
	jtag_tms(h, 1);
	jtag_tms(h, 0);
	jtag_clocks(h, 1);
}

// Test-Logic-Reset, then Run-Test/Idle.
static void jtag_reset(struct hbc3000 *h)
{
	gpiod_set_value(h->tms, 1);
	jtag_clocks(h, 8);
	jtag_tms(h, 0);
}

// An 8-bit instruction, LSB first, from Run-Test/Idle back to it.
static void jtag_write_inst(struct hbc3000 *h, u8 inst)
{
	int i;

	jtag_tms(h, 1);
	jtag_tms(h, 1);
	jtag_tms(h, 0);
	jtag_tms(h, 0);
	udelay(300);
	gpiod_set_value(h->tms, 0);
	for (i = 0; i < 8; i++) {
		gpiod_set_value(h->tck, 0);
		if (i == 7)
			gpiod_set_value(h->tms, 1);
		gpiod_set_value(h->tdi, (inst >> i) & 1);
		gpiod_set_value(h->tck, 1);
	}
	udelay(500);
	jtag_exit1_to_idle(h);
	udelay(300);
	jtag_clocks(h, 7);
}

// A 32-bit register after an instruction, LSB first.
static u32 jtag_read_code(struct hbc3000 *h, u8 inst)
{
	u32 code = 0;
	int i;

	jtag_write_inst(h, inst);
	jtag_idle_to_shift_dr(h);
	for (i = 0; i < 32; i++) {
		gpiod_set_value(h->tck, 0);
		if (i == 31)
			gpiod_set_value(h->tms, 1);
		gpiod_set_value(h->tck, 1);
		if (gpiod_get_value(h->tdo))
			code |= 1u << i;
	}
	jtag_exit1_to_idle(h);
	return code;
}

static bool hbc3000_id_known(u32 id)
{
	return id == IDCODE_GW1N_1 || id == IDCODE_GW1N_4 || (id & ~0x1000) == IDCODE_GW1N_9C;
}

// Loads the configuration into the FPGA's SRAM unless its user code shows it
// is there already.
static int hbc3000_program(struct hbc3000 *h)
{
	unsigned int bit;
	u32 id, code;
	int last;
	size_t i;
	u8 b;

	jtag_reset(h);
	id = jtag_read_code(h, JTAG_IDCODE);
	if (!hbc3000_id_known(id)) {
		dev_err(h->dev, "unknown JTAG IDCODE 0x%08x\n", id);
		return -ENODEV;
	}
	h->idcode = id;
	code = jtag_read_code(h, JTAG_USERCODE);
	if (h->usercode && code == h->usercode) {
		dev_dbg(h->dev, "configured already (user code 0x%08x)\n", code);
		return 0;
	}

	jtag_reset(h);
	jtag_write_inst(h, JTAG_REPROGRAM);
	jtag_write_inst(h, JTAG_REPROGRAM);
	jtag_write_inst(h, JTAG_CONFIG_ENABLE);
	jtag_write_inst(h, JTAG_ERASE_SRAM);
	jtag_write_inst(h, JTAG_ERASE_SRAM);
	jtag_write_inst(h, JTAG_CONFIG_DISABLE);
	jtag_write_inst(h, JTAG_CONFIG_ENABLE);
	jtag_write_inst(h, JTAG_WRITE_SRAM);
	jtag_idle_to_shift_dr(h);
	udelay(500);

	// MSB first; TDI is written when the bit changes, and once at the
	// start of every 256-byte page.
	gpiod_set_value(h->tms, 0);
	last = -1;
	for (i = 0; i < h->fw_size; i++) {
		if (!(i % 256)) {
			last = -1;
			cond_resched();
		}
		b = h->fw[i];
		for (bit = 0; bit < 8; bit++) {
			gpiod_set_value(h->tck, 0);
			if ((b & 0x80) != last) {
				last = b & 0x80;
				gpiod_set_value(h->tdi, !!last);
			}
			gpiod_set_value(h->tck, 1);
			b <<= 1;
		}
	}
	udelay(500);
	jtag_tms(h, 1);
	jtag_tms(h, 1);
	jtag_tms(h, 0);
	jtag_write_inst(h, JTAG_CONFIG_DISABLE);
	jtag_write_inst(h, JTAG_NOOP);
	jtag_reset(h);

	code = jtag_read_code(h, JTAG_USERCODE);
	if (!h->usercode || code == h->usercode) {
		dev_info(h->dev, "configured, user code 0x%08x\n", code);
		return 0;
	}
	dev_warn(h->dev, "user code 0x%08x, expected 0x%08x, status 0x%08x\n", code,
		 h->usercode, jtag_read_code(h, JTAG_STATUS));
	// The GW1N-1 reports a user code that does not match, and works.
	return id == IDCODE_GW1N_1 ? 0 : -EIO;
}

// ---- The SPI ----

// One 12-bit word, MSB first, data changing with the clock low. Dropped while
// the FPGA is off or loading: hbc3000_enable() writes the state again.
static void hbc3000_spi_write(struct hbc3000 *h, u16 word)
{
	int i;

	lockdep_assert_held(&h->spi_lock);
	if (!h->loaded)
		return;
	gpiod_set_value(h->tdi, 0);
	gpiod_set_value(h->tck, 0);
	gpiod_set_value(h->tms, 0);
	for (i = 0; i < 12; i++) {
		gpiod_set_value(h->tck, 0);
		gpiod_set_value(h->tdi, !!(word & 0x800));
		word <<= 1;
		gpiod_set_value(h->tck, 1);
	}
	gpiod_set_value(h->tdi, 0);
	gpiod_set_value(h->tms, 1);
}

static const struct hbc3000_rate *hbc3000_find_rate(struct hbc3000 *h, unsigned int rate)
{
	const struct hbc3000_rate *t = h->spdif ? spdif_table : cs43198_table;
	size_t n = h->spdif ? ARRAY_SIZE(spdif_table) : ARRAY_SIZE(cs43198_table);
	size_t i;

	for (i = 0; i < n; i++)
		if (t[i].rate == rate)
			return &t[i];
	return NULL;
}

// Stops the FPGA and sets its clocks. Both crystals run while the clocks
// change; the sound card powers the unused one down once playback runs.
static int __hbc3000_set_rate(struct hbc3000 *h, unsigned int rate, int mode)
{
	const struct hbc3000_rate *t;

	lockdep_assert_held(&h->spi_lock);
	t = hbc3000_find_rate(h, rate);
	if (!t)
		return -EINVAL;
	h->rate = rate;
	h->mode = mode;
	if (h->loaded)
		gpiod_set_value(h->tdo, 0);
	h->misc &= ~(MISC_XTAL1_PD | MISC_XTAL2_PD);
	hbc3000_spi_write(h, REG_MISC | h->misc);
	hbc3000_spi_write(h, t->xtal << 9 | (t->mode & 3) << 7 | (t->div & 15) << 3 |
			  (h->spdif ? 1 : mode & 7));
	return t->xtal;
}

// ---- The interface of the sound card ----

void hbc3000_run(struct hbc3000 *h, bool run)
{
	unsigned long flags;

	spin_lock_irqsave(&h->spi_lock, flags);
	if (h->loaded)
		gpiod_set_value(h->tdo, run);
	spin_unlock_irqrestore(&h->spi_lock, flags);
}
EXPORT_SYMBOL_GPL(hbc3000_run);

// The crystal used (1: 24.576 MHz), or -EINVAL for a rate it cannot make.
int hbc3000_set_rate(struct hbc3000 *h, unsigned int rate, int mode)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&h->spi_lock, flags);
	ret = __hbc3000_set_rate(h, rate, mode);
	spin_unlock_irqrestore(&h->spi_lock, flags);
	if (ret < 0)
		dev_err(h->dev, "no clocks for %u Hz%s\n", rate, h->spdif ? " S/PDIF" : "");
	return ret;
}
EXPORT_SYMBOL_GPL(hbc3000_set_rate);

void hbc3000_set_spdif(struct hbc3000 *h, bool spdif)
{
	unsigned long flags;

	spin_lock_irqsave(&h->spi_lock, flags);
	h->spdif = spdif;
	spin_unlock_irqrestore(&h->spi_lock, flags);
}
EXPORT_SYMBOL_GPL(hbc3000_set_spdif);

// One GPO, by FPGA pin; a pin in neither group is ignored.
void hbc3000_set_gpo(struct hbc3000 *h, u8 pin, bool value)
{
	bool gw1n_9c = (h->idcode & ~0x1000) == IDCODE_GW1N_9C;
	const u8 *groups[2] = {
		gw1n_9c ? gpo0_pins_gw1n_9c : gpo0_pins_gw1n_1,
		gw1n_9c ? gpo1_pins_gw1n_9c : gpo1_pins_gw1n_1,
	};
	size_t sizes[2] = {
		gw1n_9c ? ARRAY_SIZE(gpo0_pins_gw1n_9c) : ARRAY_SIZE(gpo0_pins_gw1n_1),
		gw1n_9c ? ARRAY_SIZE(gpo1_pins_gw1n_9c) : ARRAY_SIZE(gpo1_pins_gw1n_1),
	};
	unsigned long flags;
	size_t g, i;

	for (g = 0; g < 2; g++) {
		for (i = 0; i < sizes[g]; i++) {
			if (groups[g][i] != pin)
				continue;
			spin_lock_irqsave(&h->spi_lock, flags);
			if (value)
				h->gpo[g] |= BIT(i);
			else
				h->gpo[g] &= ~BIT(i);
			hbc3000_spi_write(h, (g ? REG_GPO1 : REG_GPO0) | h->gpo[g]);
			spin_unlock_irqrestore(&h->spi_lock, flags);
			return;
		}
	}
}
EXPORT_SYMBOL_GPL(hbc3000_set_gpo);

// The crystal power-down bits of the misc register: 1 bit 8, 2 bit 7.
void hbc3000_xtal_power_down(struct hbc3000 *h, int xtal, bool down)
{
	u16 bit = xtal == 1 ? MISC_XTAL1_PD : MISC_XTAL2_PD;
	unsigned long flags;

	spin_lock_irqsave(&h->spi_lock, flags);
	if (down)
		h->misc |= bit;
	else
		h->misc &= ~bit;
	hbc3000_spi_write(h, REG_MISC | h->misc);
	spin_unlock_irqrestore(&h->spi_lock, flags);
}
EXPORT_SYMBOL_GPL(hbc3000_xtal_power_down);

// The user code is set by the configuration's 0x0a command near its end:
// "0a 00 00 00" and the 32-bit code, then 0xff padding.
static u32 hbc3000_fw_usercode(const u8 *fw, size_t size)
{
	size_t p, from = size > 1024 ? size - 1024 : 0;

	if (size < 8)
		return 0;
	for (p = size - 8; p >= from; p--) {
		if (fw[p] == 0x0a && !fw[p + 1] && !fw[p + 2] && !fw[p + 3] &&
		    (p + 8 == size || fw[p + 8] == 0xff))
			return fw[p + 4] << 24 | fw[p + 5] << 16 | fw[p + 6] << 8 | fw[p + 7];
		if (!p)
			break;
	}
	return 0;
}

static int hbc3000_load_firmware(struct hbc3000 *h)
{
	const struct firmware *fw;
	int ret;

	if (h->fw)
		return 0;
	ret = request_firmware(&fw, h->fw_name, h->dev);
	if (ret) {
		dev_err(h->dev, "no %s (%d): the FS_data of the stock sa_sound_hbc3000.ko\n",
			h->fw_name, ret);
		return ret;
	}
	if (!fw->size || fw->size % 256) {
		dev_err(h->dev, "%s: %zu bytes, not whole 256-byte pages\n", h->fw_name,
			fw->size);
		release_firmware(fw);
		return -EINVAL;
	}
	h->fw = devm_kmemdup(h->dev, fw->data, fw->size, GFP_KERNEL);
	h->fw_size = fw->size;
	release_firmware(fw);
	if (!h->fw)
		return -ENOMEM;
	h->usercode = hbc3000_fw_usercode(h->fw, h->fw_size);
	if (!h->usercode)
		dev_warn(h->dev, "%s has no user code: loaded at every enable\n", h->fw_name);
	return 0;
}

static void hbc3000_power(struct hbc3000 *h, bool on)
{
	gpiod_set_value_cansleep(h->power, on);
	h->powered = on;
}

// Powers the FPGA and loads its configuration, up to three times with a
// power cycle between them, then writes the GPOs, the misc register and the
// clocks again.
int hbc3000_enable(struct hbc3000 *h)
{
	unsigned long flags;
	int i, ret;

	mutex_lock(&h->lock);
	ret = hbc3000_load_firmware(h);
	if (ret)
		goto out;

	if (!h->powered) {
		hbc3000_power(h, true);
		msleep(50);
	}

	spin_lock_irqsave(&h->spi_lock, flags);
	h->loaded = false;
	spin_unlock_irqrestore(&h->spi_lock, flags);

	for (i = 0; i < PROGRAM_TRIES; i++) {
		gpiod_direction_input(h->tdo);
		ret = hbc3000_program(h);
		if (!ret)
			break;
		hbc3000_power(h, false);
		msleep(1000);
		hbc3000_power(h, true);
		msleep(50);
	}
	// TDO is the run line from here on, low: stopped.
	gpiod_direction_output(h->tdo, 0);
	if (ret) {
		hbc3000_power(h, false);
		dev_err(h->dev, "not configured: %d\n", ret);
		goto out;
	}

	spin_lock_irqsave(&h->spi_lock, flags);
	h->loaded = true;
	hbc3000_spi_write(h, REG_GPO0 | h->gpo[0]);
	hbc3000_spi_write(h, REG_GPO1 | h->gpo[1]);
	h->misc &= ~(MISC_XTAL1_PD | MISC_XTAL2_PD | MISC_MODULE_PD | MISC_CLK_OFF);
	h->misc |= MISC_LOADED;
	hbc3000_spi_write(h, REG_MISC | h->misc);
	gpiod_set_value(h->tdo, 1);
	udelay(1000);
	gpiod_set_value(h->tdo, 0);
	__hbc3000_set_rate(h, h->rate, h->mode);
	spin_unlock_irqrestore(&h->spi_lock, flags);
out:
	mutex_unlock(&h->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(hbc3000_enable);

// Powers the FPGA off; its configuration goes with it.
void hbc3000_disable(struct hbc3000 *h)
{
	unsigned long flags;

	mutex_lock(&h->lock);
	spin_lock_irqsave(&h->spi_lock, flags);
	h->loaded = false;
	spin_unlock_irqrestore(&h->spi_lock, flags);
	// The pins low, so they feed nothing into the unpowered FPGA.
	gpiod_set_value(h->tdi, 0);
	gpiod_set_value(h->tck, 0);
	gpiod_set_value(h->tms, 0);
	gpiod_direction_output(h->tdo, 0);
	hbc3000_power(h, false);
	mutex_unlock(&h->lock);
}
EXPORT_SYMBOL_GPL(hbc3000_disable);

static void hbc3000_put_device(void *data)
{
	put_device(data);
}

struct hbc3000 *hbc3000_get(struct device *dev, struct device_node *np)
{
	struct platform_device *pdev;
	struct hbc3000 *h;
	int ret;

	if (!np)
		return ERR_PTR(-EINVAL);
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);
	h = platform_get_drvdata(pdev);
	if (!h) {
		put_device(&pdev->dev);
		return ERR_PTR(-EPROBE_DEFER);
	}
	ret = devm_add_action_or_reset(dev, hbc3000_put_device, &pdev->dev);
	if (ret)
		return ERR_PTR(ret);
	// Suspended after, and unbound with, the sound card.
	if (!device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		dev_warn(dev, "no device link to %s\n", dev_name(&pdev->dev));
	return h;
}
EXPORT_SYMBOL_GPL(hbc3000_get);

// ---- The device ----

static int hbc3000_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hbc3000 *h;

	h = devm_kzalloc(dev, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->dev = dev;
	mutex_init(&h->lock);
	spin_lock_init(&h->spi_lock);
	h->rate = 44100;
	h->mode = HBC3000_MODE_PCM;
	h->idcode = IDCODE_GW1N_1;

	h->power = devm_gpiod_get(dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(h->power))
		return dev_err_probe(dev, PTR_ERR(h->power), "no power GPIO\n");
	h->tck = devm_gpiod_get(dev, "tck", GPIOD_OUT_LOW);
	if (IS_ERR(h->tck))
		return dev_err_probe(dev, PTR_ERR(h->tck), "no tck GPIO\n");
	h->tms = devm_gpiod_get(dev, "tms", GPIOD_OUT_LOW);
	if (IS_ERR(h->tms))
		return dev_err_probe(dev, PTR_ERR(h->tms), "no tms GPIO\n");
	h->tdi = devm_gpiod_get(dev, "tdi", GPIOD_OUT_LOW);
	if (IS_ERR(h->tdi))
		return dev_err_probe(dev, PTR_ERR(h->tdi), "no tdi GPIO\n");
	h->tdo = devm_gpiod_get(dev, "tdo", GPIOD_OUT_LOW);
	if (IS_ERR(h->tdo))
		return dev_err_probe(dev, PTR_ERR(h->tdo), "no tdo GPIO\n");
	if (gpiod_cansleep(h->tck) || gpiod_cansleep(h->tms) || gpiod_cansleep(h->tdi) ||
	    gpiod_cansleep(h->tdo))
		return dev_err_probe(dev, -EINVAL, "the JTAG GPIOs must not sleep\n");

	h->fw_name = HBC3000_FIRMWARE;
	of_property_read_string(dev->of_node, "firmware-name", &h->fw_name);

	platform_set_drvdata(pdev, h);
	return 0;
}

static void hbc3000_shutdown(struct platform_device *pdev)
{
	struct hbc3000 *h = platform_get_drvdata(pdev);

	if (h)
		hbc3000_disable(h);
}

static int hbc3000_suspend(struct device *dev)
{
	hbc3000_disable(dev_get_drvdata(dev));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(hbc3000_pm_ops, hbc3000_suspend, NULL);

static const struct of_device_id hbc3000_of_match[] = {
	{ .compatible = "hiby,hbc3000" },
	{ }
};
MODULE_DEVICE_TABLE(of, hbc3000_of_match);

static struct platform_driver hbc3000_driver = {
	.probe = hbc3000_probe,
	.shutdown = hbc3000_shutdown,
	.driver = {
		.name = "hiby-hbc3000",
		.of_match_table = hbc3000_of_match,
		.pm = pm_sleep_ptr(&hbc3000_pm_ops),
	},
};
module_platform_driver(hbc3000_driver);

MODULE_DESCRIPTION("HBC3000 FPGA of the HiBy R3 Pro II");
MODULE_LICENSE("GPL");
