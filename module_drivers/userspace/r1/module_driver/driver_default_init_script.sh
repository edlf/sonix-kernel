#!/bin/sh
#
# driver_default_init_script.sh -- the R1's module list, for the 6.6 kernel.
#
# /etc/init.d/S11module_driver_default runs it from /module_driver/. On 4.4
# every driver was a HiBy module, configured by the parameters of its own
# script. On 6.6 they are built into the kernel and configured by the device
# tree (hiby_r1.dts), so only the radio is left: the R1 has a BCM or an AIC
# chip, and r1_wireless_select.sh loads the modules of the one it has. First,
# charger_setup.sh applies the player's charge limit flag to the PMIC.
#
# Where each line of the 4.4 list went:
#
#   utils.sh, soc_utils.sh     HiBy helpers for the other modules: not needed;
#                              the 32 kHz LPO (rtc32k) is a pin state of msc0
#   rmem_manager.sh            the rmem= reserve: not used by 6.6
#   soc_i2c.sh, i2c_gpio_add.sh   I2C0/1 and the GPIO I2C bus 3: device tree
#   axp2101.sh                 built in (HIBY_AXP2101), regulators in the DT;
#                              still reads the SoC ID for the radio choice
#   cw2015.sh                  built in (BATTERY_CW2015), the profile in the DT
#   keyboard_gpio_add.sh       gpio-keys: power (PC31), next (PC28)
#   soc_gpio.sh, soc_pwm.sh    built in (pinctrl, PWM_INGENIC_V3)
#   pwm_backlight.sh           built in (BACKLIGHT_PWM)
#   soc_fb.sh, lcd_lg35583.sh  built in (FB_INGENIC, panel-hiby, which tells
#                              the R1's two panels apart by ADC channel 3)
#   soc_aic.sh, soc_msc.sh, soc_adc.sh, soc_efuse.sh   built in
#   codec_cs43131.sh, x1600_hiby_r1_sound_card.sh   built in (SND_SOC_CS43130,
#                              SND_ASOC_INGENIC_HIBY_R1)
#   sa_sound_switch.sh, sa_earpods_adc.sh   built in (HIBY_SOUND_SWITCH,
#                              HIBY_EARPODS_ADC)
#   cst8xx_touch.sh            built in (TOUCHSCREEN_HIBY_CST8XX)
#   keyboard_adc_multifunc.sh  built in (HIBY_ADC_KEYS)
#   leds_pwm_add.sh            pwm-leds "red" and "blue" (LEDS_PWM), red on the
#                              built-in "breathing" trigger, as on 4.4
#   tcs1421.sh                 built in (HIBY_TCS1421), NormalDRP at boot,
#                              /sys/devices/platform/tcs1421/tcs1421_cfg
#   sa_config.sh, sa_hgl_dma.sh   HiBy's own player's config device and DMA
#                              buffer: the sonix player uses neither
#   sau.sh                     HiBy's check for a HiBy kernel: not for this one
#   r1_wireless_select.sh      kept, the 6.6 one

cd "$(dirname "$0")" || exit 1

sh charger_setup.sh
sh r1_wireless_select.sh
