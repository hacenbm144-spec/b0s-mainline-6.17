#!/system/bin/sh
# kxmods module gamewifi (1 Jan 2027): Wi-Fi without power saving while a game is open (router answers in 4 instead of 9 ms), normal again afterwards.
# The heat guard says when a game is open (gm=1). Off: touch /data/kx617/modules/gamewifi/disable (also live)
M=${M:-/data/kx617/modules/gamewifi}; N=${N:-/dev/kxthermal.now}; S=${S:-10}; W=${W:-cmd wifi force-low-latency-mode}
[ -f $M/disable ] && exit 0
i=0; until [ "$(getprop sys.boot_completed)" = 1 ] || [ $i -gt 150 ]; do sleep 2; i=$((i+1)); done
on=0; end=0; echo "gamewifi ready"
while :; do
	g=; read -r g < $N; want=0; case "$g" in *gm=1*) want=1;; esac; [ -f $M/disable ] && { want=0; end=1; }
	# a game that only loses the screen for a moment: wait for the second look before switching back
	if [ $want = 1 ]; then off=0; [ $on = 0 ] && $W enabled >/dev/null 2>&1 && { on=1; echo "on $(date +%H:%M:%S)"; }
	elif [ $on = 1 ]; then off=$((off+1)); { [ $off -ge 2 ] || [ $end = 1 ]; } && { $W disabled >/dev/null 2>&1; on=0; echo "off $(date +%H:%M:%S)"; }; fi
	[ $end = 1 ] && exit 0
	sleep $S
done
