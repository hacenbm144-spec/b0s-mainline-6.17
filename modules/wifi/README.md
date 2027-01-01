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

## WPA3 hotspot

Works since 1 January 2027, tested with one PC adapter (RTL8187), 2.4 GHz:

| Hotspot | Result |
|---|---|
| WPA3 only | 5 of 5 joined, with internet through the phone |
| WPA2 and WPA3 together | joined both ways |
| WPA2 | joined |
| WPA3 on 5 GHz, 80 MHz wide | starts, joining not tested |

Three parts are needed:

1. `patches/bcmdhd-wpa3-hotspot.patch` for the vendor driver.
2. hostapd that passes the firmware's key on: [LineageOS change 524564](https://review.lineageos.org/c/524564), open for
   review. The older version of that patch refused the first try of every device.
3. `config_wifi_softap_sae_supported` = true in an overlay, so that Android offers WPA3.

Joining a WPA3 network **as a client** is not tested with this driver patch.

`patches/linux-rtl8187-mfp.patch` is only for the PC side of such a test.

## Bluetooth slows Wi-Fi

With Bluetooth on and nothing connected, about 10 % of the pings to the router came 20 to 40 ms late. The phone pauses
Wi-Fi while Android and Google Fast Pair scan over Bluetooth, and a second adapter sees the pauses in the air. With Bluetooth off they are
gone. `low-delay-in-games.sh` also turns off Wi-Fi power saving while a game is open.
