# aic8800_fdrv: the cfg80211 FullMAC driver of the AIC8800 (RivieraWaves
# "rwnx"), over the SDIO bus aic8800_bsp brings up. See ../Makefile.

RWNX_VERS_NUM := 6.4.3.0

ccflags-y += -DCONFIG_AIC_FW_PATH=\"/lib/firmware/aic8800d40_sdio_fw\"
ccflags-y += -DCONFIG_PLATFORM_INGENIC_X1600
ccflags-y += -DAICWF_SDIO_SUPPORT
ccflags-y += -DCONFIG_RWNX_FULLMAC
ccflags-y += -I$(srctree)/$(src) -I$(srctree)/$(src)/../aic8800_bsp
ccflags-y += -DAIC_TRACE_INCLUDE_PATH=$(src)
ccflags-y += -DDEFAULT_COUNTRY_CODE=\"00\"

ccflags-y += -DNX_VIRT_DEV_MAX=4
ccflags-y += -DNX_REMOTE_STA_MAX_FOR_OLD_IC=10
ccflags-y += -DNX_REMOTE_STA_MAX=32
ccflags-y += -DNX_MU_GROUP_MAX=62
ccflags-y += -DNX_TXDESC_CNT=64
ccflags-y += -DNX_TX_MAX_RATES=4
ccflags-y += -DNX_CHAN_CTXT_CNT=3
ccflags-y += -DCONFIG_USER_MAX=1
ccflags-y += -DNX_TXQ_CNT=5

# AICSemi's defaults for an SDIO build, as the stock module has them.
ccflags-y += -DCONFIG_START_FROM_BOOTROM
ccflags-y += -DCONFIG_PMIC_SETTING
ccflags-y += -DCONFIG_VRF_DCDC_MODE
ccflags-y += -DCONFIG_ROM_PATCH_EN
ccflags-y += -DCONFIG_COEX
ccflags-y += -DCONFIG_RWNX_RADAR
ccflags-y += -DCONFIG_RWNX_DBG
ccflags-y += -DCONFIG_RFTEST
ccflags-y += -DUSE_5G
ccflags-y += -DCONFIG_TXRX_THREAD_PRIO
ccflags-y += -DCONFIG_SUPPORT_REALTIME_CHANGE_MAC
ccflags-y += -DCONFIG_PREALLOC_TXQ
ccflags-y += -DCONFIG_DPD -DCONFIG_FORCE_DPD_CALIB
ccflags-y += -DCONFIG_FILTER_TCP_ACK
ccflags-y += -DCONFIG_RESV_MEM_SUPPORT
ccflags-y += -DCONFIG_MCC
ccflags-y += -DCONFIG_SHUTDOWN_CALLBACK
ccflags-y += -DAICWF_RX_REORDER
ccflags-y += -DAICWF_ARP_OFFLOAD
ccflags-y += -DCONFIG_RX_NETIF_RECV_SKB

ccflags-y += -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable

obj-$(CONFIG_AIC8800_FDRV) += aic8800_fdrv.o
aic8800_fdrv-y := \
	rwnx_msg_tx.o \
	rwnx_msg_rx.o \
	rwnx_utils.o \
	rwnx_cmds.o \
	rwnx_irqs.o \
	rwnx_cfgfile.o \
	rwnx_strs.o \
	rwnx_rx.o \
	rwnx_tx.o \
	rwnx_txq.o \
	rwnx_main.o \
	rwnx_mod_params.o \
	rwnx_mesh.o \
	rwnx_platform.o \
	rwnx_pci.o \
	rwnx_dini.o \
	rwnx_v7.o \
	ipc_host.o \
	rwnx_tdls.o \
	aic_vendor.o \
	md5.o \
	aicwf_compat_8800dc.o \
	aicwf_compat_8800d80.o \
	rwnx_wakelock.o \
	regdb.o \
	aic_priv_cmd.o \
	aicwf_rx_prealloc.o \
	rwnx_radar.o \
	sdio_host.o \
	aicwf_txrxif.o \
	aicwf_sdio.o \
	aicwf_tcp_ack.o
aic8800_fdrv-$(CONFIG_NL80211_TESTMODE) += rwnx_testmode.o

# /sys/kernel/debug/ieee80211/phy*/rwnx, as the stock module has it
ifdef CONFIG_DEBUG_FS
aic8800_fdrv-y += rwnx_debugfs.o rwnx_fw_trace.o
ccflags-y += -DCONFIG_RWNX_DEBUGFS
ccflags-y += -DCONFIG_RWNX_UM_HELPER_DFLT=\"/dini/dini_bin/rwnx_umh.sh\"
endif
ccflags-y += -Wno-implicit-fallthrough
