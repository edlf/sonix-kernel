# aic8800_btlpm: the Bluetooth rfkill of the AIC8800; powering it on has
# aic8800_bsp load the Bluetooth patches. See ../Makefile.

ccflags-y += -I$(srctree)/$(src)/../aic8800_bsp

obj-$(CONFIG_AIC8800_BTLPM) += aic8800_btlpm.o
aic8800_btlpm-y := \
	aic_bluetooth_main.o \
	rfkill.o
ccflags-y += -Wno-implicit-fallthrough
