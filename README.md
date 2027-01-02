# b0s-mainline-6.17

Running **mainline Linux 6.17** on the **Samsung Galaxy S22 Ultra** (Exynos 2200,
board `b0s`, SM-S908B) — the device tree, the kernel patch series, and the platform
bring-up modules.

The device tree and patch series are shared with
[`b0s-mainline-6.17-dts`](https://github.com/hacenbm144-spec/b0s-mainline-6.17-dts);
this repository is the full-platform home and adds the kernel modules that bring up
the rest of the hardware.

> **Status: work in progress.** A development tree, not a ROM. Suspend does not work yet. Large parts
> (the Samsung `cpif`, ABOX, camera and MFC drivers) are described here but not included, so this
> repository alone does not give you a working phone.

## Platform status

State of 2 January 2027, seen on one physical phone with Android running on it. Each row says what was tried, not that
every case works:

| Subsystem | State |
|---|---|
| Native boot from S-Boot | works |
| GPU (Xclipse 920) | works: RADV (radv-xclipse 2.0.0) and Samsung's Vulkan driver; power-off between frames (IFPO) on at boot; a hang stops only the guilty program (see `modules/gpu/README.md`) |
| Modem | mobile data, calls and SMS work, with Samsung's closed RIL on top |
| eSIM | a profile was downloaded, loaded as SIM 2 and deleted; calls and data over an eSIM plan not tested (see `modules/esim/README.md`) |
| Wi-Fi | works with the vendor `bcmdhd` driver; the PCIe link rests in L1.2 while idle; WPA2 and WPA3 hotspot work (see `modules/wifi/README.md`) |
| Audio | speaker, earpiece, microphone and call audio work |
| Sensors | all sensors work through the hub; the gyro zero is corrected by temperature (see `modules/sensors/README.md`) |
| NFC | reads cards; card emulation and payments not tested or left out (see `modules/nfc/README.md`) |
| Camera | photos, zoom and video work with Samsung's camera HAL; slow motion is choppy; the camera stack is not included here |
| Torch | works; photo flash not tested (see `modules/camera/README.md`) |
| Video chip (MFC) | plays H.264, HEVC, VP9 and AV1 on the screen; HDR and 10-bit not tested (see `modules/video/README.md`) |
| Bluetooth | on at boot, firmware at 4 Mbaud, music to a PC plays without dropouts; mobile calls over AirPods work (see `modules/bluetooth/README.md` and `modules/audio/bt-call/`) |
| GPS | works, and starts by itself in the author's ROM (see `modules/gnss/README.md`) |
| Charging | battery level, temperature limits, 9 V charging at about 15 W; direct charging with up to 4 A into the battery from a PPS charger (see `modules/power/fastcharge/README.md`, read the warning) |
| USB | device modes and OTG drives work; hubs and powered adapters not tested |
| Display | 120 Hz, brightness and panel sleep work; 96 Hz works on the panel but is not connected to Android |
| Vibration | works |
| Memory speed | the shared CPU cache clock follows the CPU with `kxdsu` (see `modules/power/README.md`) |
| Suspend | does not work yet: s2idle enters and wakes but saves nothing, deep sleep is not usable (see `docs/MEASUREMENTS.md`) |

## What is here

- `patches/`: the kernel patch series 0002-0024 and `SERIES` (apply order and status of each patch).
- `dtb/`: base board file, kexec payload (both 2+2 cells) and the native S-Boot tree (2+1 cells).
- `docs/`: S-Boot device-tree ABI, native boot notes, and measurements of power, speed and ping with what did not help.
- `modules/`: platform modules per subsystem. `modules/build.sh` builds the stand-alone ones.

Boot with `cpuidle.off=1`: see `docs/NATIVE-BOOT-NOTES.md`.

## Scope, provenance, and what is deliberately absent

This repository contains source only: original work, and code or data derived from GPL and MIT sources:

- **No Samsung binaries, no firmware, no vendor images, no device identity** (EFS/IMEI).
- The GPU boots via the *method* (`kxgpuboot`), **not** by redistributing any signed
  firmware image.
- Where a module ports Samsung GPL code (for example the modem `cpif`), what is
  published is the **port delta and the device glue**, under GPL-2.0, with provenance
  noted — not a wholesale copy of a vendor kernel tree.

`tools_sanitize.py --verify` checks for private identifiers and host paths before a push.

## Credits

The Exynos 2200 SoC infrastructure this builds on — `exynos2200.dtsi`,
`exynos2200-pinctrl.dtsi`, and the `g0s` (Galaxy S22+) reference board — is upstream
work by **Ivaylo Ivanov** (2025). Both device trees derive from `exynos2200-g0s.dts`
via `#include`. Taken or derived from others:

- Samsung GPL kernel source: power-domain register sequences (`modules/camera/kx*_tbl.h`), brightness
  commands and table (`kxbl.c`), and register values and sequences named in the file headers.
- Stock b0s device tree: the node contents in `modules/audio/*.dts` and `modules/modem/kxcp-ov.dts`.
- AMD: `amdgpu_xclipse_ih.c` and `amdgpu_xclipse_gih.h` (see `modules/gpu/README.md`).
- JimVulkan: [radv-xclipse](https://github.com/JimVulkan/radv-xclipse), the Vulkan driver for the Xclipse GPUs, and
  radeonsi-xclipse. The RADV patch in `modules/gpu/patches` is a change to it.
- [JeyKul/s22u-mainline](https://github.com/JeyKul/s22u-mainline), a separate 7.3 port to the same phone:
  the idea behind `amdgpu_xclipse_compat.c`.
- André Draszik: patch 0011 is a backport of his mainline fix.
- Macktherealonereally: the eSIM slot switch for the Galaxy S21, used for `modules/esim`.
- PeterCxy and contributors: OpenEUICC, the eSIM app (not included).
- Youngmin Nam: patches 0018 and 0019, pin bank fixes for Exynos 2200
  ([v3 on the mailing list](https://lore.kernel.org/all/20251202093613.852109-3-youngmin.nam@samsung.com/)).
- Stephen Smalley: patches 0020 to 0022 are backports of his SELinux fixes.

## AI assistance disclosure

This work was developed with substantial assistance from AI coding assistants —
**Anthropic's Claude** and **DeepSeek** — across kernel-module experimentation,
register and firmware analysis, documentation, and repository assembly. For most of this
work, Claude also ran commands, builds and tests on the phone through tools on the author's PC, under his
direction. Every claim about this device comes from running code on a physical Galaxy S22 Ultra. The AI proposed; the hardware decided; wrong
proposals were corrected rather than edited out. hacenbm144 directs the work, tests it on hardware and is
responsible for it. Commits made with AI help carry an `Assisted-by:` trailer.

## License

GPL-2.0-only. See [LICENSE](LICENSE). The device trees, patches, and kernel modules
are derivative works of the Linux kernel and carry the same terms.
