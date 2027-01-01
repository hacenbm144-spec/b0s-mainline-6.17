#!/system/bin/sh
# kxmods module fastcharge (1 Jan 2027): direct charging with the PCA9468 by itself. kxdc.ko does the charging and has all limits; this only decides when.
# Starts: a charger that already gave 9 V (never a PC), 10-70 %, battery 15-34.9 C, no game, SoC under 75 C, charging and fast charging allowed in Android.
# Below 10 %, above 70 %, warm, in games or with other chargers: normal charging by kxbatt, as before.
# Off: touch /data/kx617/modules/fastcharge/disable (also live, within 10 s). A crash while it charges leaves "trying": left off next time.
M=${M:-/data/kx617/modules/fastcharge}; K=${K:-/sys/module/kxbatt/parameters}; B=${B:-/sys/class/power_supply/battery}; N=${N:-/dev/kxthermal.now}; S=${S:-10}; C=${C:-300}; R=${R:-/sys/fs/pstore/console-ramoops-0}
P=/proc/kxdc; Q=/sys/module/kxdc/parameters; L=$M/fast.log; F=$M/trying; LO=10; HI=70
say() { read -r u _ < /proc/uptime; echo "$u $*" >> $L; }
back() { echo stop > $P 2>/dev/null; echo 0 > $K/slate; echo 1 > $K/hv; rm -f $F; }
[ -f $M/disable ] && exit 0
if [ -f $F ]; then
	# a clean restart leaves this line in the saved kernel log, a crash does not (Android's own reason is "reboot," every time)
	if tail -c 2000 $R 2>/dev/null | grep -aqE 'reboot: (Restarting system|Power down)'; then rm -f $F; else mv $F $M/failed; fi
fi
[ -f $M/failed ] && { echo "off after a crash while fast charging (remove $M/failed to try again)"; exit 0; }
i=0; while [ ! -e $K/tstat ] && [ $i -lt 60 ]; do sleep 2; i=$((i+1)); done
grep -q '^kxdc ' /proc/modules || insmod $M/kxdc.ko || { echo "kxdc refused"; exit 1; }
[ -f $L ] && tail -n 200 $L > $L.1 && mv $L.1 $L
say "ready"; echo "fastcharge ready"
fld() { v=${ts#*$1=}; v=${v%% *}; }
no=0; wait=0; tr=0; last=
run() {
	say "start: $cap % $tmp"; echo 0 > $K/hv
	i=0; while [ $i -lt 20 ]; do read -r ts < $K/tstat; fld volt; [ "$v" = 9 ] || break; sleep 1; i=$((i+1)); done
	: > $F; sync; echo 1 > $K/slate; sleep 3
	# if this script dies, normal charging must come back
	( while kill -0 $$ 2>/dev/null; do sleep 15; [ -f $F ] || exit 0; done; back; say "script died, normal charging back" ) &
	echo 1800 > $Q/secs; ma=2000; [ -f $M/ma ] && read -r ma < $M/ma; echo $ma > $Q/iin;	# file "ma": 1000-2250, mA from the charger
	 echo run > $P
	sleep 1
	while read -r l < $P; [ "$l" = RUNNING ]; do
		sleep 5; gm=0; read -r g < $N && case "$g" in *gm=1*) gm=1;; esac
		if [ $gm = 1 ]; then echo stop > $P; say "game: stop"; elif [ -f $M/disable ]; then echo stop > $P; fi
	done
	most=$(grep 'end after' $P | tail -n 1); why=${most#* s: }; why=${why%. Most*}	# "end after 78 s: cable out. Most: ..."
	[ -n "$why" ] || { why=$(grep 'result: ' $P | tail -n 1); why=${why#*result: }; }; why=${why:-no result}; cp $P $M/last-run.log
	back; read -r cap < $B/capacity; say "end: $why at $cap % (${most#*Most: })"
	case "$why" in
		"time over"|"cable out"|"stopped by hand") ;;
		"battery warm"*|"chip hot") wait=$C; tr=$((tr+1)); [ $tr -ge 4 ] && no=1;;
		"connection reset"*) wait=$S; tr=$((tr+1)); [ $tr -ge 3 ] && no=1;;
		*) no=1;;
	esac
}
while :; do
	sleep $S
	[ -f $M/disable ] && { say "switched off"; rmmod kxdc; exit 0; }
	read -r ts < $K/tstat || continue
	case "$ts" in *source=none*) no=0; wait=0; tr=0; continue;; esac
	[ $no = 1 ] && continue
	[ $wait -gt 0 ] && { wait=$((wait-S)); continue; }
	fld nine; [ "$v" = 0/0 ] && continue
	fld user_off; [ "$v" = 0 ] || continue
	fld fast_off; [ "$v" = 0 ] || continue
	read -r sl < $K/slate; [ "$sl" = 0 ] || continue
	read -r cap < $B/capacity; read -r tmp < $B/temp
	[ $cap -ge $LO ] && [ $cap -le $HI ] && [ $tmp -ge 150 ] && [ $tmp -lt 350 ] || continue
	g=; read -r g < $N; case "$g" in *gm=1*) continue;; *soc=*) soc=${g#*soc=}; soc=${soc%% *}; [ $soc -lt 75000 ] || continue;; esac
	run
done
