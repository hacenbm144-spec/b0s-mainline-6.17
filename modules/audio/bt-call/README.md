# Call audio over Bluetooth on 6.17

Mobile calls over Bluetooth earphones (AirPods) work on one Galaxy S22 Ultra since 27 December 2026. Three things
were wrong. All three come from this port, not from upstream or from LineageOS.

| Fault | Fix used on the phone |
|---|---|
| The pins of UAIF2, the sound link to the Bluetooth chip (`gpb2-0..3`), were never set | `0x10430048 = 0` (no pull), `0x10430040 = 0x2222` (group `aud_i2s2_bus`) |
| The counter that paces the SIFS links ran 2.67x too slow: `kx_cmu_aud.c` reports 196.608 MHz for it, the real parent gave 73.728 MHz | write 2 to bits 1:0 of `0x18c01014` |
| Samsung's RIL only talks to an audio service it knows by `/proc/<pid>/cmdline`, and the test ROM starts it under another name | `ril-name.sh` |

- The three register writes are done at start by a local script with a register tool that is not part of this
  repository. The proper fix (UAIF2 pinctrl in the overlay, clocks 219 and 227 described in `kx_cmu_aud.c`) is
  **not written yet**.
- `ril-name.sh` is a workaround: it restarts the audio service, pauses it and writes the expected name into its
  argument memory. It needs root, and its paths are those of the author's phone. A ROM should start the service
  under the expected path instead. Sound was also heard without this fix; with it, the modem learns the route.
- The first start with the final version of the start script has not been checked.
