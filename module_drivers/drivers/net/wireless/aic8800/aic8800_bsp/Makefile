# aic8800_bsp: power, SDIO bus and firmware download for the AIC8800, and the
# exports aic8800_fdrv and aic8800_btlpm use. See ../Makefile.

# Where the stock firmware is: /lib/firmware/aic8800d40_sdio_fw (aic_fw_path
# overrides it at load time).
ccflags-y += -DCONFIG_AIC_FW_PATH=\"/lib/firmware/aic8800d40_sdio_fw\"
ccflags-y += -DAICWF_SDIO_SUPPORT
ccflags-y += -DCONFIG_PLATFORM_INGENIC_X1600

# The options of the stock build, from the symbols and strings it has.
ccflags-y += -DCONFIG_LINK_DET_5G
ccflags-y += -DCONFIG_VRF_DCDC_MODE
ccflags-y += -DCONFIG_PREALLOC_TXQ
ccflags-y += -DCONFIG_DPD -DCONFIG_FORCE_DPD_CALIB
ccflags-y += -DCONFIG_RESV_MEM_SUPPORT
ccflags-y += -DCONFIG_AMSDU_RX

ccflags-y += -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable

obj-$(CONFIG_AIC8800_BSP) += aic8800_bsp.o
aic8800_bsp-y := \
	aic8800dc_compat.o \
	aic8800d80_compat.o \
	aic8800d80n_compat.o \
	aic8800d80x2_compat.o \
	aic_bsp_main.o \
	aic_bsp_driver.o \
	aicsdio.o \
	aicsdio_txrxif.o \
	aicwf_txq_prealloc.o \
	aic_ingenic.o \
	md5.o

ccflags-y += -Wno-implicit-fallthrough
