#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# keeps Samsung's Bluetooth HAL running (max 5 restarts). If it cannot run, Bluetooth is switched off, so the stack does not abort in a loop.
echo $$ > /sys/fs/cgroup/cgroup.procs 2>/dev/null
M=/data/kx617/modules/bluetooth; H=android.hardware.bluetooth@1.0-service; L=$M/bt.log
up() { cut -d' ' -f1 /proc/uptime; }
[ -f $M/.ready ] || exit 0
rm -f $M/.ready
n=0
while [ $n -lt 6 ]; do
	echo "$(up) HAL start $n" >> $L
	t0=$(cut -d. -f1 /proc/uptime)
	/vendor/bin/hw/$H >> $M/hal.log 2>&1 < /dev/null
	r=$?; t1=$(cut -d. -f1 /proc/uptime)
	echo "$(up) HAL ended ($r) after $((t1 - t0)) s" >> $L
	[ $((t1 - t0)) -gt 600 ] && n=0
	n=$((n + 1)); sleep 2
done
echo "$(up) HAL does not stay up - Bluetooth switched off" >> $L
for i in $(seq 60); do [ "$(getprop sys.boot_completed)" = 1 ] && break; sleep 2; done
svc bluetooth disable
