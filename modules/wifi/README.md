# wifi: BCM4389 link power on mainline 6.17

Wi-Fi itself runs with the vendor `bcmdhd` driver and a PCIe host glue. Both are **not** included here.

`kxwifil1.c` switches on the PCIe rest states L1, L1.1 and L1.2 with the values of Samsung's 5.10 driver.

| Asleep, Wi-Fi on, 30 December 2026, one phone | Power |
|---|---|
| link always awake (L0) | 736 mW |
| link may rest in L1.2 | 585 mW |

Median of five and four runs of 80 s, screen off, USB cable connected. Only the difference counts.

- **Your link check must know the rest states.** Ours accepted only LTSSM `0x11` (L0). While the link rested, the
  DesignWare core refused every config access, `bcmdhd` read `ffffffff` and declared the chip dead. Samsung accepts
  `0x0d` to `0x14`.
- `mode=2` is L1.2, `mode=1` is L1 only, `mode=0` is off.
- Above `fast_kb` (700 KiB/s) the link stays awake. Without this rule, downloads lost about 20 to 25 % of their speed.
- `cat /sys/module/kxwifil1/parameters/stat` counts how often the link rests.
