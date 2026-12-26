#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# kxmods module bluetooth (2026-12-24): BCM4389 Bluetooth on native 6.17. Runs after bcm4389-wifi (needs rfkill.ko).
#  1 HAL entry in the device manifest (bind, before system_server reads it)   2 kxbt.ko stage 1: UART, pins, rfkill, 4 Mbaud
#  3 Samsung's HAL started by hand (kx617-adb.rc stops the init service)       service.sh watches it
# Off: touch /data/kx617/modules/bluetooth/disable ; reboot. Log: bt.log
M=/data/kx617/modules/bluetooth; L=$M/bt.log; V=/vendor/etc/vintf/manifest.xml; I=/data/kx617/hw/android.hardware.bluetooth@1.0-impl.so
exec > $L 2>&1
up() { cut -d' ' -f1 /proc/uptime; }
case "$(uname -r)" in 6.17*) ;; *) echo "not 6.17"; exit 0 ;; esac
[ -f $I ] || { echo "HAL library missing in /data/kx617/hw (run vintf.sh once)"; exit 0; }
grep -q '^rfkill ' /proc/modules || { echo "$(up) no rfkill.ko (Wi-Fi module) - Bluetooth stays off"; exit 0; }
if ! grep -q IBluetoothHci $V; then
	sed 's|</manifest>||' $V > $M/manifest.new
	cat >> $M/manifest.new <<E
    <hal format="hidl">
        <name>android.hardware.bluetooth</name>
        <transport>hwbinder</transport>
        <fqname>@1.0::IBluetoothHci/default</fqname>
    </hal>
</manifest>
E
	# only a complete file may replace the system manifest
	if [ $(grep -c '<hal ' $M/manifest.new) = $(( $(grep -c '<hal ' $V) + 1 )) ] && [ "$(tail -1 $M/manifest.new)" = "</manifest>" ]; then
		mv $M/manifest.new $M/manifest.xml; chmod 644 $M/manifest.xml; chcon u:object_r:vendor_configs_file:s0 $M/manifest.xml
		mount -o bind $M/manifest.xml $V && touch /apex/apex-info-list.xml
		echo "$(up) manifest entry: $(grep -c IBluetoothHci $V)"
	else echo "$(up) manifest copy incomplete - stop"; exit 0; fi
fi
grep -q '^kxbt ' /proc/modules || insmod $M/kxbt.ko stage=1 || { echo "$(up) insmod kxbt failed"; exit 0; }
sleep 1; S=
for t in /sys/class/tty/ttySAC*; do case "$(readlink -f $t/device)" in *10840000*) S=${t##*/} ;; esac; done
R=; for r in /sys/class/rfkill/rfkill*; do [ "$(cat $r/type)" = bluetooth ] && R=$r; done
echo "$(up) uart=$S rfkill=$R"
[ -n "$S" ] && [ -n "$R" ] || { echo "no UART or rfkill - stop"; exit 0; }
[ -e /dev/ttySAC1 ] || ln -s /dev/$S /dev/ttySAC1
chown bluetooth:bluetooth /dev/$S $R/state; chmod 660 /dev/$S $R/state
touch $M/.ready
echo "$(up) ready"
