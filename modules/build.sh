#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build one stand-alone kx module.
#   KDIR=/path/to/linux-6.17 KOUT=/path/to/build-output modules/build.sh display/kxdecon
# KOUT is the O= directory of a configured and built 6.17 kernel for this phone.
set -e
: "${KDIR:?set KDIR to the kernel source}" "${KOUT:?set KOUT to the kernel build output}"
here=$(cd "$(dirname "$0")" && pwd)
mod=${1:?usage: build.sh dir/module}
name=$(basename "$mod")
w=$(mktemp -d)
trap 'rm -rf "$w"' EXIT
cp "$here/$(dirname "$mod")"/*.[ch] "$w/"
ovl() {	# overlay.dts array_name header
	dtc -q -@ -I dts -O dtb -o "$w/$2.dtbo" "$1"
	python3 "$here/dtbo2h.py" "$w/$2.dtbo" "$w/$3" "$2"
}
[ "$name" = kxbt ] && ovl "$here/bluetooth/kxbt-ov.dts" kxbt_ov_dtbo kxbt-ov.h
{
	echo "obj-m := $name.o"
	echo "ccflags-y += -I$KDIR/drivers/gpu/drm/sysfb -I$KDIR/drivers/usb/dwc3 $EXTRA_CFLAGS"
} > "$w/Kbuild"
make -C "$KDIR" O="$KOUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 LOCALVERSION= M="$w" KBUILD_MODPOST_WARN=1 modules
mkdir -p "${OUT:-out}"
cp "$w/$name.ko" "${OUT:-out}/"
