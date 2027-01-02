#!/bin/sh
#
# charger_setup.sh -- the player's charging flags, applied to the chargers at
# boot: the end of charge voltage and the AXP2101's charge current.
#
# The flags are the ",lL,sS" the player writes after the boot logo marker:
# 19 bytes at 0x20000 of the "ota" partition (the player's otamarker.c):
#
#     theme:T,aA,cC,lL,sS
#
# l1 charges to 4.20 V at most, l0 to the battery's maximum (the device
# tree's battery node, constant_charge_voltage_max). The kernel refuses
# anything above the maximum.
#
# s1 charges the battery at 500 mA, s0 at 700 mA: the AXP2101's charge
# current, usb's constant_charge_current_max (mA). The driver applies a
# current above 500 mA 5 s after the cable comes.
#
# A flag missing (a marker from before it, or one that cannot be read) is as
# 0, the default. driver_default_init_script.sh runs this at boot.

CAP_UV=4200000
SLOW_MA=500
NORMAL_MA=700

# mtd5, or mtd3 on a player without the recovery's partitions
ota=/dev/mtd5
while read -r dev _ _ name; do
	[ "$name" = '"ota"' ] && ota=/dev/${dev%:}
done < /proc/mtd

# mdev, started just before, may not have made the node yet
n=50
while [ ! -e $ota ] && [ $n -gt 0 ]; do
	sleep 0.02
	n=$((n - 1))
done

# an erased page reads back as 0xff bytes: only the marker's characters kept
marker=$(nanddump -q -s 0x20000 -l 19 -a $ota 2>/dev/null | tr -cd 'a-z0-9:,')
cap=0
slow=0
case "$marker" in theme:*,l1 | theme:*,l1,*) cap=1 ;; esac
case "$marker" in theme:*,s1 | theme:*,s1,*) slow=1 ;; esac

for s in axp_battery mp2731-charger; do
	d=/sys/class/power_supply/$s
	[ -w $d/constant_charge_voltage ] || continue
	max=$(cat $d/constant_charge_voltage_max) || continue
	want=$max
	[ $cap = 1 ] && [ "$max" -gt $CAP_UV ] && want=$CAP_UV
	[ "$(cat $d/constant_charge_voltage)" = "$want" ] && continue
	echo $want > $d/constant_charge_voltage && echo "charger_setup: $s charges to $want uV"
done

f=/sys/class/power_supply/usb/constant_charge_current_max
if [ -w $f ]; then
	want=$NORMAL_MA
	[ $slow = 1 ] && want=$SLOW_MA
	[ "$(cat $f)" = "$want" ] ||
		{ echo $want > $f && echo "charger_setup: the AXP2101 charges at $want mA"; }
fi
exit 0
