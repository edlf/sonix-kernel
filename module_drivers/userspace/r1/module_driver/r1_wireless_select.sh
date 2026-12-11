#!/bin/sh
#
# r1_wireless_select.sh -- the R1's Wi-Fi/Bluetooth modules, for the 6.6 kernel.
#
# The R1 comes with one of two radio chips, on the same SDIO slot (msc0) and
# the same WL_REG_ON pin (PB03), and the SoC says which:
#
#   X1600E   id 0x0a00   BCM43438 (AW-NB372SM or AP6212A)
#   X1600EN  id 0x4a00   AIC8800D80 ("AIC8800D40")
#   X1600HN  id 0x4900   AIC8800D80
#
# The axp2101 driver (built in) reads the ID from the efuse into
# /sys/module/axp2101/parameters/detected_soc_id, as on 4.4. Only one side may
# be loaded: both drive PB03, and both register a "bluetooth" rfkill.
#
#   BCM  hiby-bt-power.ko: the bcm_wlbt_power node of the device tree, the
#        Bluetooth rfkill and /sys/devices/platform/bcm_wlbt_power/wifi_power.
#        brcmfmac is loaded later, by wlbt-wifi, when Wi-Fi goes on.
#   AIC  aic8800_bsp.ko and aic8800_btlpm.ko, in the background as the stock
#        aic8800_bsp.r1 does, with its power-gate files in /run for
#        aic_radio.sh, wifi_on.sh and bt_enable_aic.sh. aic8800_fdrv is loaded
#        later, by aic8800_fdrv.load, when Wi-Fi goes on. The firmware is
#        /lib/firmware/aic8800d40_sdio_fw.
#
# The choice is left in /run/r1_wireless_type ("bcm" or "aic") for the init
# scripts, bt_init and wlbt-wifi. Run from module_driver/, as
# driver_default_init_script.sh does (sh r1_wireless_select.sh).

MODDIR=${R1_WIRELESS_MODDIR:-$(cd "$(dirname "$0")" && pwd)}
SOC_ID_FILE=/sys/module/axp2101/parameters/detected_soc_id
SOC_VALID_FILE=/sys/module/axp2101/parameters/detected_soc_id_valid
BCM_RADIO=/sys/devices/platform/bcm_wlbt_power

# The 4.4 aic8800_bsp.r1 parameters, without gpio_wlan_wake_host and
# aic8800d40_rx_phase_val, which no module has.
AIC_BSP_ARGS="wlan_mmc_num=0 gpio_wlan_power_on=-1 wifi_power_valid_level=0 gpio_wlan_reg_on=PB03 early_power_off=1 fw_poll_us=500"

log()
{
	echo "R1 wireless: $*"
	echo "R1 wireless: $*" > /dev/kmsg 2>/dev/null
}

# load NAME FILE [ARGS...]: insmod FILE unless module NAME is in already
load()
{
	name=$1 file=$2
	shift 2
	[ -d "/sys/module/$name" ] && return 0
	if [ ! -f "$MODDIR/$file" ]; then
		log "no $MODDIR/$file"
		return 1
	fi
	insmod "$MODDIR/$file" "$@"
}

loaded()
{
	[ -d "/sys/module/$1" ]
}

# --- which chip ----------------------------------------------------------------
soc_id=
soc_valid=
[ -r "$SOC_ID_FILE" ] && soc_id=$(cat "$SOC_ID_FILE")
[ -r "$SOC_VALID_FILE" ] && soc_valid=$(cat "$SOC_VALID_FILE")

case "$soc_valid" in
Y|y|1) ;;
*)
	log "SoC ID unavailable, fallback=BCM"
	soc_id=
	;;
esac

# The parameter is a decimal uint; the hex forms are for a hand-written value.
case "$soc_id" in
2560|0x0A00|0x0a00)
	type=bcm
	log "SoC=X1600E id=0x0a00 select=BCM"
	;;
18944|0x4A00|0x4a00)
	type=aic
	log "SoC=X1600EN id=0x4a00 select=AIC8800D40"
	;;
18688|0x4900)
	type=aic
	log "SoC=X1600HN id=0x4900 select=AIC8800D40"
	;;
*)
	type=bcm
	[ -n "$soc_id" ] && log "unknown SoC id=$soc_id, fallback=BCM"
	;;
esac

# The other side must not be in: it would hold PB03 too.
if [ "$type" = aic ] && loaded hiby_bt_power; then
	log "hiby-bt-power is loaded on an AIC unit: not loading aic8800"
	exit 1
fi
if [ "$type" = bcm ] && loaded aic8800_bsp; then
	log "aic8800_bsp is loaded on a BCM unit: not loading hiby-bt-power"
	exit 1
fi

mkdir -p /run
echo "$type" > /run/r1_wireless_type

# --- BCM -----------------------------------------------------------------------
if [ "$type" = bcm ]; then
	if ! load hiby_bt_power hiby-bt-power.ko; then
		log "load failed: hiby-bt-power.ko"
		exit 1
	fi
	if [ ! -e "$BCM_RADIO/wifi_power" ]; then
		log "hiby-bt-power is in but $BCM_RADIO/wifi_power is not (device tree?)"
		exit 1
	fi
	log "load complete: bcm"
	exit 0
fi

# --- AIC -----------------------------------------------------------------------
# As the stock aic8800_bsp.r1: the power-gate state starts afresh, and the
# modules load in the background, since aic8800_bsp holds REG_ON low for 100 ms
# and the rest of the module list need not wait. aic_radio.sh waits for
# /run/r1_wireless_loaded instead.
rm -f /run/r1_wireless_loaded /run/r1_wifi_mac_done /run/aic_bt_power_gate \
	/run/aic_combo_power_gate /run/aic_wifi_ready
echo 1 > /run/aic_combo_power_gate

(
	result=ok
	# shellcheck disable=SC2086
	if ! load aic8800_bsp aic8800_bsp.ko $AIC_BSP_ARGS; then
		log "load failed: aic8800_bsp.ko"
		result=fail
	elif ! load aic8800_btlpm aic8800_btlpm.ko; then
		log "load failed: aic8800_btlpm.ko"
		result=fail
	fi
	echo $result > /run/r1_wireless_loaded
	log "load complete: aic ($result)"
) &

exit 0
