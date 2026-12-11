#!/bin/sh
#
# driver_default_init_script.sh -- the R3 Pro II's module list, for the 6.6
# kernel.
#
# /etc/init.d/S11module_driver_default runs it from /module_driver/. On 4.4
# every driver was a HiBy module, configured by the parameters of its own
# script. On 6.6 they are all built into the kernel and configured by the
# device tree (hiby_r3proii.dts), the radio's power included, so there is
# nothing left to load at boot: brcmfmac, the only module, is loaded by
# wlbt-wifi when Wi-Fi goes on. charger_setup.sh applies the player's charge
# limit flag to the chargers.
#
# Where each line of the 4.4 list went:
#
#   utils.sh, soc_utils.sh     HiBy helpers for the other modules: not needed;
#                              the 32 kHz LPO (rtc32k) is a pin state of msc0
#   rmem_manager.sh            the rmem= reserve: not used by 6.6
#   soc_i2c.sh, i2c_gpio_add.sh   I2C0/1 and the GPIO I2C bus 3 (PB02/PB03,
#                              the codecs'): device tree
#   axp2101.sh                 built in (HIBY_AXP2101), regulators in the DT
#   cw2015.sh                  built in (BATTERY_CW2015), the profile in the DT
#   gpio_aw95016_add.sh        the AW95016 expander, "port F" (PF00-PF15),
#                              built in, in the DT
#   keyboard_gpio_add.sh       gpio-keys: power (PC31), previous (PC28)
#   soc_gpio.sh, soc_pwm.sh    built in (pinctrl, PWM_INGENIC_V3)
#   pwm_backlight.sh           built in (BACKLIGHT_PWM)
#   soc_fb.sh, lcd_st7701_sbtc033001.sh   built in (FB_INGENIC, the
#                              hiby,r3proii-panel node)
#   soc_aic.sh, soc_msc.sh, soc_adc.sh, soc_efuse.sh   built in; the efuse
#                              driver gives /proc/jz/efuse/efuse_chip_id
#   sa_sound_switch.sh, sa_earpods_adc.sh   built in (HIBY_SOUND_SWITCH,
#                              HIBY_EARPODS_ADC), balanced detect on PC24
#   sa_sound_hbc3000.sh, codec_cs43198_dual.sh,
#   x1600_hiby_r3proii_sound_card.sh   built in (the hiby,hbc3000,
#                              hiby,cs43198-dual and hiby,r3proii-sound nodes)
#   cywdhd.sh                  the BCM43430: hiby-bt-power (built in, the
#                              bcm_wlbt_power node) for its power and
#                              Bluetooth, brcmfmac for Wi-Fi (wlbt-wifi)
#   fusb302b.sh                built in (TYPEC_FUSB302), /sys/class/typec
#   gt9xx_touch.sh             built in (TOUCHSCREEN_GOODIX), gesture_sw for
#                              double tap to wake
#   keyboard_adc.sh            built in (HIBY_ADC_KEYS)
#   leds_sgm31324_add.sh       built in (LEDS_HIBY_SGM31324), the patterns in
#                              the DT, /sys/class/leds/sgm31324-leds
#   mp2731.sh                  built in (HIBY_MP2731), mp2731-charger
#   sa_config.sh, sa_hgl_dma.sh   HiBy's own player's config device and DMA
#                              buffer: the sonix player uses neither
#   sau.sh                     HiBy's check for a HiBy kernel: not for this one

cd "$(dirname "$0")" || exit 1

sh charger_setup.sh
