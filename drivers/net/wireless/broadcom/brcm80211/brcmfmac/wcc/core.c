// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2022 Broadcom Corporation
 */
#include <linux/errno.h>
#include <linux/types.h>
#include <core.h>
#include <bus.h>
#include <fwvid.h>
#include <cfg80211.h>
#include <fwil.h>
#include <fwil_types.h>

#include "vops.h"

#define BRCMF_WCC_E_LAST		213

/*
 * HiBy: a chip with a Broadcom SDIO ID can run Cypress firmware: the R1's and
 * the R3 Pro II's BCM43430A1 / CYW43438 with linux-firmware's
 * cyfmac43430-sdio.bin, which does SAE in the chip. That firmware takes the
 * SAE password only through the "sae_password" iovar (as cyw/core.c sets it);
 * given it through wsec_pmk, it fails every SAE connect at once. So the
 * Cypress way first, and the Broadcom one when the firmware does not know the
 * iovar.
 */
static int brcmf_wcc_set_sae_pwd(struct brcmf_if *ifp,
				 struct cfg80211_crypto_settings *crypto)
{
	struct brcmf_wsec_sae_pwd_le sae_pwd;
	int err;

	if (crypto->sae_pwd_len <= BRCMF_WSEC_MAX_SAE_PASSWORD_LEN) {
		memset(&sae_pwd, 0, sizeof(sae_pwd));
		sae_pwd.key_len = cpu_to_le16(crypto->sae_pwd_len);
		memcpy(sae_pwd.key, crypto->sae_pwd, crypto->sae_pwd_len);
		err = brcmf_fil_iovar_data_set(ifp, "sae_password", &sae_pwd,
					       sizeof(sae_pwd));
		memzero_explicit(&sae_pwd, sizeof(sae_pwd));
		if (!err)
			return 0;
		brcmf_dbg(INFO, "no sae_password iovar (%d), using wsec_pmk\n",
			  err);
	}

	return brcmf_set_wsec(ifp, crypto->sae_pwd, crypto->sae_pwd_len,
			      BRCMF_WSEC_PASSPHRASE);
}

static int brcmf_wcc_alloc_fweh_info(struct brcmf_pub *drvr)
{
	struct brcmf_fweh_info *fweh;

	fweh = kzalloc(struct_size(fweh, evt_handler, BRCMF_WCC_E_LAST),
		       GFP_KERNEL);
	if (!fweh)
		return -ENOMEM;

	fweh->num_event_codes = BRCMF_WCC_E_LAST;
	drvr->fweh = fweh;
	return 0;
}

const struct brcmf_fwvid_ops brcmf_wcc_ops = {
	.set_sae_password = brcmf_wcc_set_sae_pwd,
	.alloc_fweh_info = brcmf_wcc_alloc_fweh_info,
};
