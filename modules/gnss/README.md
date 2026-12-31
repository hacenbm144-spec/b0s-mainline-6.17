# gnss: GPS on mainline 6.17

The GPS receiver is part of the Exynos 2200. Samsung's `gnssif` driver (GPL, 5.10) is built here as one module,
`kxgnss.ko`. The vendor driver and Samsung's `gpsd` daemon are **not** included.

## State (29 December 2026, one Galaxy S22 Ultra)

**GPS works and starts by itself** in the author's test ROM, which is not published.

| Tested | Result |
|---|---|
| Position fix indoors, behind a window | first fix after about 2 minutes, next search 8.6 s; 8 satellites, accuracy 33.5 m |
| Started by the ROM at boot (29 December) | first fix after 38 s, 48 positions, best accuracy seen 23 m, weak signal |
| Outdoors, L5, driving, sleep, power use | not tested |

## Files

- `kx_gnss_shim.c`, `kx_gnss.h`: power sequences of the GNSS block, the two hypervisor calls, the chip revision in
  sysfs (`gpsd` reads it to pick its chip program).
- `prepare.py`: copies Samsung's `drivers/soc/samsung/gnssif` into a build directory and patches the copy.
- `Kbuild`: builds the result as `kxgnss.ko`.

```sh
python3 modules/gnss/prepare.py /path/to/drivers/soc/samsung/gnssif /tmp/kxgnss
make -C $KDIR O=$KOUT ARCH=arm64 LLVM=1 LOCALVERSION= M=/tmp/kxgnss modules
```

The device tree needs no overlay: S-Boot already puts `gnssif`, `gnss_mailbox` and the reserved memory in it.

## Load parameters

| Parameter | Meaning |
|---|---|
| `stage=0` (default) | prints the power state of the GNSS block and leaves without registering |
| `stage=1` | registers the drivers (`/dev/gnss_ipc`) |
| `stage2=1` | asks the hypervisor to check the GPS firmware and open its memory |
| `s2idx=N` | number of GNSS in the hypervisor's subsystem list; 6 on the tested phone |

Without `stage2=1` the chip takes its firmware and then stops with a hard fault at the start command. `stage2=1`
makes hypervisor calls (`0xC6000110`, `0xC6000111`). Use it only if you accept that risk on your own phone.

## What a ROM needs

- Android's GNSS service must be in the device manifest, and the module must be
  loaded before `gpsd` and that service start. If the module does not come up, the service must stay off.
- `gpsd` wants `/sys/power/wake_lock`: set `CONFIG_PM_WAKELOCKS=y`.
- The module cannot be unloaded.
