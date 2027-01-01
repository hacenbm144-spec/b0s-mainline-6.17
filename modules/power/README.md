# power

- `kxbatt.c`: battery, temperature and charging. `kxtmu.c`: thermal. `kxpoweroff.c`: power off.
- `kxrebootmode.c`: tells the bootloader which mode to start, so that "reboot recovery" works.
- `kxdsu.c`: makes the clock of the shared CPU cache (DSU) follow the CPU clocks.

## kxdsu

On 6.17 nothing set the DSU clock, so it stayed where the bootloader left it and memory access from the CPU was slow.
`kxdsu` follows the CPU-to-DSU table of the stock device tree, as Samsung's `exynos-dsufreq` does on 5.10.

| Random memory access, 27 December 2026, one phone | before | with `kxdsu` | stock 5.10 |
|---|---|---|---|
| middle core (cpu4) | 301 ns | 181 ns | 167 ns |
| big core (cpu7) | 232 ns | 166 ns | 154 ns |

- **Do not ask for 2208 MHz.** The firmware lists it, and it froze cores 6 and 7. The module stops at 1824 MHz.
- Load `gpu/kxg3d` first: the request goes through its `kxg3d_acpm_req()`.
- Switch off: `echo 0 > /sys/module/kxdsu/parameters/on`.

## kxbatt

- **Finds the charge current by itself.** A fixed limit made charging cut out every second on a PC port. The module now
  raises the input current step by step and goes back when the voltage sags.
- **Asks for 9 V** when a USB PD charger offers it. Measured on 30 December 2026 with one 30 W charger: 9 V at up to
  1.65 A, from 58 % to 91 % in 37 minutes.
- **Reads the real battery temperature** through the main power chip and follows the limits of the stock device tree.
- Switches: `tune=0` fixed limits (`ilim_ma`, `cc_ma`), `hv=0` never 9 V, `slate=1` runs from the battery with the
  cable in, for measurements.
- **Board temperatures:** five thermal zones, `board-ap`, `board-wifi`, `board-nr`, `board-lte` and `board-flash`, read only on request.
- Steps aside for direct charging (`fastcharge/`) with `slate=1` and `hv=0`.
- Not tested: a really hot battery, chargers of other makers.

## kxrebootmode

Writes the wanted mode into two PMU registers that survive the software reset. Recovery was tested once on the phone,
download mode was not. Load with `dry=1` to see what it would write.
