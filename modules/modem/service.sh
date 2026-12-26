#!/system/bin/sh
# kxmods module modem-signal (2026-12-18): signal bars are empty after boot on 6.17.
# Android's first RADIO_POWER arrives while rild is still starting (rild starts late here); after that rild never reports
# SIGNAL_STRENGTH. One radio off/on cures it. This does that once per rild start, cellular only (Wi-Fi/BT untouched).
# Acts only if: registered, signal empty, no call, airplane mode off. Kill switch: touch .../modem-signal/disable
G=/data/kx617/modem/airplane_radios.saved
up() { cut -d' ' -f1 /proc/uptime; }
reg() { dumpsys telephony.registry 2>/dev/null; }
empty() { reg | grep -m1 'mSignalStrength=' | grep -oE 'mLte=[^,]*' | grep -q 'rsrp=2147483647'; }
# every radio type must be empty (a 3G/5G-only signal counts as present)
noany() { reg | grep -m1 'mSignalStrength=' | grep -qE '(rsrp|ssRsrp|rscp|rssi|ss) ?= ?-[0-9]' && return 1; empty; }
restore() { [ -f $G ] && { settings put global airplane_mode_radios "$(cat $G)"; rm -f $G; sync; }; }
fix() {
	settings get global airplane_mode_radios > $G; sync
	settings put global airplane_mode_radios cell; sleep 1
	cmd connectivity airplane-mode enable; sleep 3; cmd connectivity airplane-mode disable
	sleep 2; restore
}
until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 3; done
# interrupted last time (reboot in the middle): undo
[ -f $G ] && { cmd connectivity airplane-mode disable; restore; echo "modem-signal: repaired an interrupted run"; }
LAST=
while true; do
	P=$(pidof rild | cut -d' ' -f1)
	if [ -n "$P" ] && [ "$P" != "$LAST" ]; then
		i=0; r=0
		while [ $i -lt 40 ]; do reg | grep -m1 'mServiceState=' | grep -q 'mVoiceRegState=0' && { r=1; break; }; sleep 3; i=$((i+1)); done
		sleep 10
		if [ $r = 0 ]; then echo "modem-signal: $(up) rild $P not registered in 120 s, nothing done"
		elif [ "$(settings get global airplane_mode_on)" != 0 ]; then echo "modem-signal: $(up) airplane mode on, nothing done"
		elif ! noany; then echo "modem-signal: $(up) rild $P signal already reported"
		else
			n=0
			while reg | grep -m2 'mCallState=' | grep -q 'mCallState=[12]'; do sleep 10; done
			while noany && [ $n -lt 2 ]; do n=$((n+1)); fix; sleep 8; done
			echo "modem-signal: $(up) rild $P radio cycled ${n}x, now $(reg | grep -m1 'mSignalStrength=' | grep -oE 'mLte=[^,]*' | grep -oE 'rsrp=-?[0-9]+|level=[0-9]' | tr '\n' ' ')"
		fi
		LAST=$P
	fi
	sleep 30
done
