# sensors: gyro zero against temperature

All sensors of this phone sit behind Samsung's sensor hub (CHUB, "SSP"). The hub driver is a port of Samsung's GPL
`nanohub`/`ssp` code and is not included here. These two files fix one fault that shows in games with gyro aiming:
**the aim slowly climbs while the phone warms up.**

## Cause, measured on one phone

The gyro (LSM6DSO) has a zero that moves with the chip temperature. The hub looks for a new zero only while the phone
lies still. In the hand that did not happen for almost ten minutes.

| Chip temperature | Zero, up/down axis when held sideways (counts, 0.035 deg/s each) |
|---|---|
| 29 C | about +1 |
| 35 C | -7 |
| 38 C | -12 |
| 44 C | -19 |
| 48 C | -28 |
| 52 C | -33 |

About -1.45 counts for each degree. The other two axes hardly move.

## Fix

- `kxgyro.c` passes a zero to the hub through the hub driver's own `set_gyro_cal()`. Unit: counts x 1000. It checks the
  function name and the structure layout before it does anything.
- `kxgyrod.c` reads the zero the hub uses from the hub's own log lines and remembers it with the temperature. While the gyro is in use
  it moves the zero by the temperature difference. It sleeps while the gyro is off.

| | Without | With |
|---|---|---|
| Time in the hand without a zero-setting of the hub | 10 min | 19 min |
| Chip temperature | 39 to 44 C | 32 to 53 C |
| Error at the end | 0.29 deg/s | 0.03 to 0.10 deg/s |

**The slope is the one of this phone.** Other phones need their own: `calibration_info` of the `gyro_sensor` device lists
zero and temperature pairs. Tested with one game on one evening.

## Build and start

`kxgyro.c` needs `ssp.h` and the build flags of the hub driver, so `modules/build.sh` does not build it.

```
insmod kxgyro.ko fn=0x$(grep -w set_gyro_cal /proc/kallsyms | cut -d' ' -f1)    # kptr_restrict must be 0 for this line
kxgyrod &
```

**Newer version of `kxgyrod.c`:** it saves the last zero and starts with it, so the correction works from the first second. The built-in
start value belongs to the author's phone; on another phone the program learns its own when the phone lies still.
