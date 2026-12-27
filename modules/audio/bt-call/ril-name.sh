#!/system/bin/sh
# kx617 2026-12-27: Samsung's modem program (rild) only talks to programs it knows by name (/proc/<pid>/cmdline). On this ROM the
# audio driver is started as /odm/bin/hw/kx-audio, so rild hung up at once and never learned "speaker" or "Bluetooth".
#   ril-name.sh restart   restart the audio driver and give it the known name before it calls the modem
#   ril-name.sh watch     look every 20 s; when idle and not connected, do the same again (max 6 times per start)
# Off: touch /data/kx617/modules/abox-audio/noname
NM=/vendor/bin/hw/android.hardware.audio.service; S=vendor.audio-hal; P=init.svc_debug_pid.$S
L=/data/kx617/modules/abox-audio/ril-name.log
up() { cut -d' ' -f1 /proc/uptime; }
linked() { grep -a 'VND_Multiclient$' /proc/net/unix | grep -q ' 03 '; }
listens() { grep -a 'VND_Multiclient$' /proc/net/unix | grep -q ' 01 '; }
idle() { for s in /proc/asound/card*/pcm*/sub0/status; do [ "$(head -1 $s)" = closed ] || return 1; done; return 0; }
again() {
	o=$(getprop $P); setprop ctl.restart $S; i=0
	while [ $i -lt 20000 ]; do
		i=$((i+1)); n=$(getprop $P)
		[ -n "$n" ] && [ "$n" != "$o" ] && read -r c < /proc/$n/comm 2>/dev/null && [ "$c" = kx-audio ] && break
	done
	[ "$c" = kx-audio ] || { echo "$(up) no kx-audio process, nothing done" >> $L; return 1; }
	kill -STOP $n
	set -- $(sed 's/^.*) //' /proc/$n/stat); shift 45
	if [ "$(tr '\0' '|' < /proc/$n/cmdline)" = "/odm/bin/hw/kx-audio|" ] && [ $(($2-$1)) -ge 20 ] && [ $(($2-$1)) -le 22 ]; then
		printf '%s\0' $NM | dd of=/proc/$n/mem bs=1 seek=$1 conv=notrunc 2>/dev/null
	else echo "$(up) unexpected arguments, name not written" >> $L; fi
	kill -CONT $n; return 0
}
[ -e /data/kx617/modules/abox-audio/noname ] && { [ "$1" = restart ] && setprop ctl.restart $S; exit 0; }
case "$1" in
restart) again; sleep 3; echo "$(up) audio driver $(getprop $P) modem link $(linked && echo yes || echo no)" >> $L;;
watch)
	k=0
	while [ $k -lt 6 ]; do
		sleep 20
		linked && continue
		listens || continue
		grep -q Rainbow-Prince /proc/asound/cards || continue
		idle || continue
		k=$((k+1)); again; sleep 4; echo "$(up) not connected, restarted ($k): driver $(getprop $P) modem link $(linked && echo yes || echo no)" >> $L
	done;;
esac
