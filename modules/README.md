# modules/

Out-of-tree kernel modules and device glue that bring up the b0s platform on
mainline Linux 6.17, beyond the device tree and patch series in the repository
root.

**Provenance policy.** This tree contains **original source, and code or data derived from
open source (MIT/GPL)**, source-only. Where a subsystem wraps Samsung GPL,
AOSP, or other vendor code (the modem `cpif` stack, the ABOX sound driver, the
Cirrus `cs40l26` haptics driver, camera dma-buf/heap helpers), the **vendor source
itself is not redistributed here** — only the kx-authored shim and glue are
published, and the port is described in each subsystem's notes. Vendor GPL source
is available from Samsung's Open Source Release Center. **No signed firmware images,
no binaries, no device identity.**

Each module builds against a mainline 6.17 tree plus the vendor headers it
references (supplied by the builder, not vendored here).

| Subsystem | What is here |
|---|---|
| `modem/`     | the `cpif` port shim + overlay/compat glue + `service.sh` start-order — see `PORT.md` |
| `audio/`     | the ABOX port shims + `kxvss` VSS control |
| `camera/`    | the kx camera driver modules (SysMMU window, contig heap, power domain, I3C PMIC glue, MFC) and `kxflash` (torch) |
| `gpu/`       | Xclipse 920 on mainline amdgpu — IFPO + bring-up **method** (the signed firmware is **not** included) — see `gpu/README.md` |
| `bluetooth/` | `kxbt` — Bluetooth UART bring-up (4 Mbaud); `kxbtlpm` — lets the chip sleep; start scripts — see `bluetooth/README.md` |
| `usb/`       | OTG: `kxotgdr` (dual role), `kxotgfix`, `kxotgd` (5 V conductor); USB options: `kxusbst`, `kxusbd` |
| `wifi/`      | `kxwifil1`: lets the PCIe link of the Wi-Fi chip rest, and patches for a WPA3 hotspot, see `wifi/README.md` |
| `video/`     | patches and test tools that make the video chip usable from Android, see `video/README.md` |
| `display/`   | `kxdecon`, `kxblit`, `kxbl` (brightness), `kxvblank` |
| `power/`     | `kxbatt`, `kxtmu` (thermal), `kxpoweroff`, `kxrebootmode`, `kxdsu` (shared CPU cache clock), see `power/README.md`; `fastcharge/`: direct charging, see its README and warning |
| `esim/`      | slot switch and start scripts for the built-in eSIM, see `esim/README.md` |
| `sensors/`   | `kxgyro`, `kxgyrod`: gyro zero against temperature (the hub driver is **not** included), see `sensors/README.md` |
| `nfc/`       | `kxnfc`: NXP SN220 for the NXP NFC service, with its I2C bus, see `nfc/README.md` |
| `gnss/`      | GPS: shim and patch script for Samsung's `gnssif`, which is **not** included, see `gnss/README.md` |
| `haptics/`   | `kxovhap` glue only — the Cirrus `cs40l26` vendor driver is **not** included |

`build.sh` builds one stand-alone module, for example:

```sh
KDIR=~/linux-6.17 KOUT=~/kout modules/build.sh display/kxdecon
```

The modem, audio, GNSS and MFC files are glue for the Samsung drivers named above and do not build alone.
`sensors/kxgyro.c` needs the hub driver's headers, `camera/kxflash.c` the camera drivers. `usb/kxotgd.c`, `usb/kxusbd.c`, `sensors/kxgyrod.c` and `video/tools/` are user-space programs.
