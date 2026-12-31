# bluetooth: BCM4389 on mainline 6.17

The Bluetooth half of the BCM4389 hangs on a UART (`0x10840000`). Mainline 6.17 has no node for it, so Android
found no Bluetooth chip. With the files here, Samsung's own Bluetooth HAL (not included) runs on 6.17.

## State (December 2026, one Galaxy S22 Ultra)

| Tested | Result |
|---|---|
| Turns on at boot | works, full firmware loaded at 4 Mbaud |
| Music to a Windows PC (A2DP, SBC 44.1 kHz) | works: steady level, no dropouts in a 30 s tone |
| Wi-Fi connected at the same time | works, not tested under heavy Wi-Fi traffic |
| Chip may sleep while idle (`kxbtlpm`) | works, power saving not measured |
| Mobile calls over AirPods (27 December) | works, needs the fixes in `../audio/bt-call/` |
| Music to headphones, microphone outside calls | not tested |

## Files

- `kxbt.c`, `kxbt-ov.dts`: UART out of the USI reset, pins, device-tree overlay, power switch (`rfkill`, through the
  S2MPS26 power chip) and the 4 Mbaud rate.
- `kxbtlpm.c`: lowers `BT_WAKE` one second after the last transmission, as Samsung's `bcm43xx.c` does. Load it after `kxbt`.
- `post-fs-data.sh`, `service.sh`: start order on Android. The paths are those of the author's module runner.

## What was in the way

1. **The UART is held in reset.** Bit 0 of `USI_CON` (`+0xc4`) must be cleared before `samsung_tty` probes, or its
   register writes are lost. Found by JeyKul (s22u-mainline, patch 0061).
2. **`samsung_tty` stops at 3 Mbaud.** `uart_get_baud_rate(port, termios, old, 0, 3000000)` refuses the 4 Mbaud that the
   HAL asks for. The port keeps 115200 while the chip has already switched, and the firmware download stops without an
   error. With the 200 MHz clock, 4 Mbaud is exact: `UBRDIV` 2, `UFRACVAL` 2. `kxbt` sets them. A mainline patch was sent to the
   kernel mailing lists on 27 December 2026; a second version is in work.
3. **The HAL needs its manifest entry.** Without `android.hardware.bluetooth@1.0` in the device manifest it exits silently.
4. **No sound without `audio.bluetooth.default.so`.** If a bind mount hides this library, the phone pairs and connects,
   but audio is never routed to Bluetooth.
