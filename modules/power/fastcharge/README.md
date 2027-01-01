# Direct charging with the PCA9468

`kxdc.c` runs the half-voltage charger next to the battery: the wall charger gives about twice the battery voltage and the
chip turns it into twice the current. The logic is in `kxdc_core.h` and is the same code that `sim.c` tests on a PC.

> **Danger.** This sends up to 4 A into a lithium battery with a driver that was written and tried on **one** phone, at
> 15 to 38 degrees. A mistake here can damage the phone or start a fire. Do not raise the limits. Do not use it with a
> swollen, old or replaced battery.

| Yellow charger, 1 January 2027 | Short thick cable | Other cable |
|---|---|---|
| cable path | about 0.2 ohm | about 0.6 ohm |
| from the charger | 2.2 A, 18 W | 1.38 A |
| into the battery | 3.7 to 4.1 A | 2.1 to 2.4 A |

44 to 76 % took about 27 minutes, battery at most about 31 degrees, chip 50 degrees.

**Limits in the driver:** starts at 10 to 70 %, 15 to 35 degrees, needs a PPS charger; stops at 4.20 V, 38 degrees, a
quick rise of temperature, a wrong voltage or a cable that is pulled. The chip's own watchdog ends charging if the
driver stops answering.

`service.sh` decides when to use it: never at a PC and never while a game is open. It needs `../kxbatt.c` from the same
commit (parameters `slate`, `hv`, `tstat`) and the author's heat guard for the game check.

Known: after a very long run the log can say "no result" although charging ended correctly.

Test the logic on a PC: `gcc -o sim sim.c && ./sim`
