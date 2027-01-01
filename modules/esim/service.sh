#!/system/bin/sh
# esim, late part: the start is good when Android is up and SIM 1 answered (or 3 minutes passed with Android up)
D=/data/kx617/modules/esim
[ -f $D/disable ] && exit 0
i=0; until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 2; i=$((i+1)); [ $i -gt 150 ] && exit 0; done
i=0; while [ $i -lt 90 ]; do case "$(getprop gsm.sim.state)" in LOADED*) break;; esac; sleep 2; i=$((i+1)); done
pm path im.angry.openeuicc > /dev/null && pm grant im.angry.openeuicc android.permission.READ_PHONE_STATE
rm -f $D/starting; sync
if [ -z "$(getprop ril.simslottype2)" ] && [ -f $D/kxsim.dex ]; then
  sleep 5; app_process -Djava.class.path=$D/kxsim.dex /system/bin KxSim status 2>/dev/null | grep -q '^physical slot 1: eUICC true' && setprop ril.simslottype1 0 && setprop ril.simslottype2 1
fi
echo "esim: $(cut -d' ' -f1 /proc/uptime) sim $(getprop gsm.sim.state) type2 $(getprop ril.simslottype2) app $(pm path im.angry.openeuicc) wrapper $(grep -c libsec-ril.so /proc/mounts)"
