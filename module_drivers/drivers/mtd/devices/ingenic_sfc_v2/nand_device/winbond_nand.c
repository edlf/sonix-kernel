#include <linux/init.h>
#include <linux/module.h>
#include <linux/errno.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mtd/partitions.h>
#include "../spinand.h"
#include "../ingenic_sfc_common.h"
#include "nand_common.h"

#define WINBOND_DEVICES_NUM         4
#define TSETUP      5
#define THOLD       5
#define TSHSL_R     10
#define TSHSL_W     50

#define TRD     60
#define TPP     700
#define TBE     10

static struct ingenic_sfcnand_device *winbond_nand;

static struct ingenic_sfcnand_base_param winbond_param[WINBOND_DEVICES_NUM] = {
	[0] = {
		.pagesize = 2 * 1024,
		.blocksize = 2 * 1024 * 64,
		.oobsize = 64,
		.flashsize = 2 * 1024 * 64 * 1024,

		.tSETUP = TSETUP,
		.tHOLD  = THOLD,
		.tSHSL_R = TSHSL_R,
		.tSHSL_W = TSHSL_W,

		.tRD = TRD,
		.tPP = TPP,
		.tBE = TBE,

		.plane_select = 0,
		.ecc_max = 0x4,
		.need_quad = 1,
		/* datasheet rev. G, 8.2.7: 20 links */
		.bbm_lut_entries = 20,
	},
	[1] = {
		/*W25N02KVxxIR/U*/
		.pagesize = 2 * 1024,
		.oobsize = 128,
		.blocksize = 2 * 1024 * 64,
		.flashsize = 2 * 1024 * 64 * 2048,

		.tSETUP = TSETUP,
		.tHOLD  = THOLD,
		.tSHSL_R = TSHSL_R,
		.tSHSL_W = TSHSL_W,

		.tRD = TRD,
		.tPP = TPP,
		.tBE = TBE,

		.plane_select = 1,
		.ecc_max = 0x4,
		.need_quad = 1,
	},
	[2] = {
		/*W25N01KVxxIR/U test failed*/
		/*Power outage test file system damage, resulting in inability to start normally*/
		.pagesize = 2 * 1024,
		.oobsize = 128,
		.blocksize = 2 * 1024 * 64,
		.flashsize = 1 * 1024 * 64 * 2048,

		.tSETUP = TSETUP,
		.tHOLD  = THOLD,
		.tSHSL_R = TSHSL_R,
		.tSHSL_W = TSHSL_W,

		.tRD = TRD,
		.tPP = TPP,
		.tBE = TBE,

		.plane_select = 1,
		.ecc_max = 0x4,
		.need_quad = 1,
	},
	[3] = {
		/*
		 * W25N04KVxxIR/U, on some HiBy R1s: as U-Boot has it (spinand
		 * winbond.c), 2048 + 128 byte pages, 64 pages a block, 4096
		 * blocks, two planes (the plane in column address bit 12, as
		 * CONVERT_COL_ADDR() sets it), 8 bits of ECC a 512-byte sector.
		 */
		.pagesize = 2 * 1024,
		.oobsize = 128,
		.blocksize = 2 * 1024 * 64,
		.flashsize = 2 * 1024 * 64 * 4096,

		.tSETUP = TSETUP,
		.tHOLD  = THOLD,
		.tSHSL_R = TSHSL_R,
		.tSHSL_W = TSHSL_W,

		.tRD = TRD,
		.tPP = TPP,
		.tBE = TBE,

		.plane_select = 1,
		.ecc_max = 8,
		.need_quad = 1,
		/*
		 * Not checked against the W25N04KV's own datasheet: the
		 * W25N01GV's count. Its sibling W25N04LW has 40; reading 20
		 * shows only the first 20, and LUT-F still tells a full table.
		 */
		.bbm_lut_entries = 20,
		/*
		 * TB=1 BP3..0=0001. Not checked against the W25N04KV's own
		 * datasheet either: the W25N04LW's table (rev. D, 7.8) gives
		 * it as the lower 1/1024 (512 KiB, blocks 0 to 3 here); read
		 * as a block count, as the ZB35Q01C's is, it is blocks 0
		 * and 1. Either way it guards block 0, which the boot ROM
		 * reads, and nothing past the uboot partition; the software
		 * guard below covers all four blocks.
		 */
		.boot_protect = 0x0c,
		.boot_protect_blocks = 4,
	},
};

static struct device_id_struct device_id[WINBOND_DEVICES_NUM] = {
	DEVICE_ID_STRUCT(0xAA21, "W25N01GVZEIG", &winbond_param[0]),
	DEVICE_ID_STRUCT(0xAA22, "W25N02KVxxIR/U", &winbond_param[1]),
	DEVICE_ID_STRUCT(0xAE21, "W25N01KVxxIR/U", &winbond_param[2]),
	DEVICE_ID_STRUCT(0xAA23, "W25N04KVxxIR/U", &winbond_param[3]),
};

static cdt_params_t *winbond_get_cdt_params(struct sfc_flash *flash, uint16_t device_id)
{
	CDT_PARAMS_INIT(winbond_nand->cdt_params);

	switch (device_id) {
	case 0xAA21:
	case 0xAA22:
	case 0xAE21:
	case 0xAA23:
		break;
	default:
		dev_err(flash->dev, "device_id err, please check your  device id: device_id = 0x%02x\n", device_id);
		return NULL;
	}

	return &winbond_nand->cdt_params;
}

static inline int deal_ecc_status(struct sfc_flash *flash, uint16_t device_id, uint8_t ecc_status)
{
	int ret = 0;
	switch (device_id) {
	case 0xAA21:
		switch ((ecc_status >> 4) & 0x3) {
		case 0x0:
			return 0;
		case 0x1:
			return 4;
		case 0x2:
			return -EBADMSG;
		default:
			break;
		}
		break;
	case 0xAA22:
	case 0xAE21:
	case 0xAA23:
		switch ((ecc_status >> 4) & 0x3) {
		case 0x0:
			return 0;
		case 0x3:
			/* W25N04KV: 5 to 8 bit flips corrected */
			if (device_id != 0xAA23) {
				break;
			}
			fallthrough;
		case 0x1:
			/* the most bit flips in a sector, feature register 30h bits 7:4 */
			ret = nand_get_ecc_conf(flash, 0x30);
			if (ret < 0) {
				return ret;
			}
			ret >>= 4;
			return ret;
		case 0x2:
			return -EBADMSG;
		default:
			break;
		}
		break;
	default:
		dev_err(flash->dev, "device_id err,it maybe don`t support this device, please check your device id: device_id = 0x%02x\n", device_id);
		break;   //notice!!!
	}
	return -EINVAL;
}

static int __init winbond_nand_init(void)
{

	winbond_nand = kzalloc(sizeof(*winbond_nand), GFP_KERNEL);
	if (!winbond_nand) {
		pr_err("alloc winbond_nand struct fail\n");
		return -ENOMEM;
	}

	winbond_nand->id_manufactory = 0xEF;
	winbond_nand->id_device_list = device_id;
	winbond_nand->id_device_count = WINBOND_DEVICES_NUM;
	winbond_nand->ops.get_cdt_params = winbond_get_cdt_params;
	winbond_nand->ops.deal_ecc_status = deal_ecc_status;

	/* use private get feature interface, please define it in this document */
	winbond_nand->ops.get_feature = NULL;

	return ingenic_sfcnand_register(winbond_nand);
}

fs_initcall(winbond_nand_init);
