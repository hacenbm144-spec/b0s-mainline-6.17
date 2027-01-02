# Measurements on 6.17, December 2026 and January 2027

One phone, one owner. Whole-phone power from the fuel gauge unless noted. Things that brought nothing are listed too, so
that nobody has to try them again. A difference under about 25 mW is not reliable with this method.

## Asleep, screen off, no cable

| Night | Power | Battery used |
|---|---|---|
| before the Wi-Fi link rested in L1.2 | 587 mW | - |
| 30 to 31 December, Wi-Fi | 464 mW | 23 % in 7 h 53 min |
| 31 December to 1 January, mobile data | 465 mW | 24 % in 7 h 48 min |

## Fast write buffer of the storage (patch 0024)

400 MB direct writes, in turns: off 44, 227 and 101 MB/s, on 543, 560, 574 and 563 MB/s.

## Tried, and left off

| What | Result |
|---|---|
| Runtime sleep of the storage (`rpm_lvl` 3) | no lower than a link that rests by itself. After ONE sleep the link never rests by itself again: about 630 mW becomes 1,500 mW until the next restart. See below |
| 64 kB pages (mTHP) | half the page faults at an app start, but starts are not faster (within 6 ms) and apps use 2 to 6 % more memory. No gain in a game either |
| USB block off while asleep | about 10 mW |
| Energy model for the scheduler | under 1 %, more missed frames |
| TEO idle governor | no gain seen |
| MGLRU | no gain in 54 app switches with 2 GB of memory filled: median 156 and 161 ms against 153 to 161. A narrow test: Android's own app compaction did most of the work, no game was tried, and `min_ttl_ms` stayed at 0 |
| `scx_lavd` scheduler | the game was 8 % slower, 103 against 112 pictures a second: it does not read Android's hint for important threads, so the game's main thread ran 27 % of its time on small cores instead of 7 %. Two own changes put it on better cores, but it stayed slower |
| GPU at 303 MHz for everyday use | nothing in a film, 70 mW while scrolling, but slower frames |
| s2idle | works, no saving seen yet |

## Storage link after a sleep (open)

The word at 0x1110160C (vendor block + 0x50C) shows the state of the automatic rest: 0x100 resting, 0x1 awake. After a
fresh start it rests in 94 to 98 % of all looks. After one `DME_HIBERNATE_ENTER/EXIT` by software: 0 of 120, although the timer register
still has its value, nothing is open and no error is set. Ruled out: the vendor's rest table (empty in both states), the PHY settings that
can be read (equal), clearing the rest state machine, and cutting the power of the PHY. The vendor driver builds the link up again after every suspend.
**Real suspend uses the same command, so this has to be solved first.**

## Uploads and ping

| While uploading | CUBIC | BBR | ROCCET |
|---|---|---|---|
| LTE, 8 runs each: speed | 29.4 Mbit/s | 30.2 | 30.0 |
| LTE: ping | 107 ms | 72 | 60 |
| Home Wi-Fi, 31 December, 4 runs (CUBIC 3): speed | 25.7 | 24.4 | 20.1 |
| Home Wi-Fi: ping | 110 ms | 133 | 72 |
| Home Wi-Fi, 1 January, 3 runs each: speed | 27.2 | 27.2 | 26.0 |
| Home Wi-Fi: delay | 127 ms | 117 | 76 |

Without an upload beside it there is no difference. Default is CUBIC.

## A game at 120 Hz

A shooter in its training ground: 120 pictures a second, CPU 73 to 81 C, GPU 711 MHz about half busy. In a real match 89 to
104, and 75 to 86 once the chip is over 80 C, because then the heat protection holds the GPU at 303 to 500 MHz.

2 January 2027, real matches: 105 to 112 pictures a second. What helped: our own heat rule no longer holds the GPU at 500 MHz, and the
game's pictures are compressed in memory again. A higher CPU limit made it worse.

## Turning the picture

A phone held sideways shows a picture that has to be turned. If the program turns it itself, it goes straight to the display:
SurfaceFlinger needs 282 instead of 464 ms of CPU time per second, with the same GPU work. A see-through window on top
cancelled that gain in our test. This is a test program, not yet part of a driver.

## Compressed memory

`lz4` unpacks about 25 % faster than `lzo-rle` and packs the same. `zstd` is much slower.
