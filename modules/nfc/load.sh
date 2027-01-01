#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# NFC on 6.17 (b0s): pins, bus, driver. show = read only, on = start, off = driver out and chip off (the bus stays)
D=${D:-/data/local/tmp/nfc}; P=/proc/device-tree/soc
log(){ echo "nfc: $(cut -d' ' -f1 /proc/uptime) $*"; }
hex(){ xxd -p "$1" | tr -d '\n'; }
state(){ log "pins gpm4 $(devmem 0x14e30080 4) pull $(devmem 0x14e30088 4) | gpa4 $(devmem 0x15850080 4) pull $(devmem 0x15850088 4) | gpa2 $(devmem 0x15850040 4) level $(devmem 0x15850044 4) | vgpio $(devmem 0x15820834 4)"; cat /sys/bus/i2c/drivers/kxnfc/*/stats 2>/dev/null; ls -lZ /dev/pn547 2>/dev/null; }
case "$1" in
show) state; exit;;
off) rmmod kxnfc && log "driver out, chip off"; dmesg | grep kxnfc | tail -1; exit;;
on) ;;
*) echo "show | on | off"; exit 1;;
esac
[ "$(uname -r | cut -c1-4)" = 6.17 ] || { log "not 6.17"; exit 1; }
grep -q '^kxnfc ' /proc/modules && { log "already loaded"; state; exit; }
[ "$(hex $P/pinctrl@15850000/gpa2-gpio-bank/phandle)" = 0000011c ] && [ "$(hex $P/usi@14f600c0/clocks)" = 0000001c000000010000001c00000015 ] && [ "$(hex $P/usi@14f600c0/samsung,sysreg)" = 0000001d00002030 ] || { log "numbers moved, nothing done"; exit 1; }
state
# only our pins: gpm4-0/1 = I2C without pull, gpa4-0 = clock request (function 2) with pull-down
V=$(devmem 0x14e30080 4); devmem 0x14e30080 4 $(toybox printf '0x%08x' $(( (V & 0xffffff00) | 0x22 )))
V=$(devmem 0x14e30088 4); devmem 0x14e30088 4 $(toybox printf '0x%08x' $(( V & 0xffffff00 )))
V=$(devmem 0x15850088 4); devmem 0x15850088 4 $(toybox printf '0x%08x' $(( (V & 0xfffffff0) | 1 )))
V=$(devmem 0x15850080 4); devmem 0x15850080 4 $(toybox printf '0x%08x' $(( (V & 0xfffffff0) | 2 )))
[ -d $P/usi@14f400c0 ] || insmod $D/kxovnfc.ko path=$D/nfc.dtbo || { log "bus description refused"; exit 1; }
sleep 1; log "bus: $(ls -d /sys/bus/platform/devices/14f40000.i2c/i2c-* 2>/dev/null) mode $(devmem 0x14e22020 4)"
insmod $D/kxnfc.ko debug=${DBG:-0} || { log "driver refused"; dmesg | grep kxnfc | tail -5; exit 1; }
sleep 1; chown nfc:nfc /dev/pn547 2>/dev/null; restorecon /dev/pn547 2>/dev/null; state
dmesg | grep -iE 'kxnfc|14f40000|kxov' | tail -14 | cut -c1-220
