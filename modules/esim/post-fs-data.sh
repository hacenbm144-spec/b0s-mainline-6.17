#!/system/bin/sh
# kxmods module esim (1 Jan 2027): built-in eSIM on native 6.17. SIM 2 = second card in the tray OR the eSIM ("tsds2").
#  - lib/libsec-ril.so: LineageOS wrapper + slot switch of the Galaxy S21 (Macktherealonereally, exy2100 pull request 5, Apache-2.0)
#  - app: OpenEUICC (GPL-3.0, PeterCxy) as a system app, with its rights file and the feature android.hardware.telephony.euicc
# Off: touch /data/kx617/modules/esim/disable . Turns itself off after a start that did not finish (a wrong rights file stops Android).
D=/data/kx617/modules/esim; T=/vendor/lib64/libsec-ril.so; X=u:object_r:system_file:s0
[ -f $D/disable ] && exit 0
if [ -f $D/starting ]; then touch $D/disable; rm -f $D/starting; echo "esim: last start did not finish, part switched off"; exit 0; fi
touch $D/starting; sync
chmod 644 $D/lib/libsec-ril.so; chcon u:object_r:vendor_file:s0 $D/lib/libsec-ril.so; mount -o bind $D/lib/libsec-ril.so $T && echo "esim: wrapper in place"
find $D/system_ext -type d -exec chmod 755 {} +; find $D/system_ext -type f -exec chmod 644 {} +; chcon -R $X $D/system_ext
for p in priv-app etc/permissions; do
	mount -t overlay -o ro,lowerdir=$D/system_ext/${p}:/system_ext/$p overlay /system_ext/$p && echo "esim: /system_ext/$p" || echo "esim: /system_ext/$p refused"
done
# both or nothing: an app with privileged rights but without its rights file would stop Android
if [ -e /system_ext/priv-app/OpenEUICC/OpenEUICC.apk ] && [ ! -e /system_ext/etc/permissions/privapp_whitelist_im.angry.openeuicc.xml ]; then umount /system_ext/priv-app; echo "esim: no rights file, app left out"; fi
exit 0
