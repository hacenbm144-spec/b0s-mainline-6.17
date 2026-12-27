# power

- `kxbatt.c`: battery. `kxtmu.c`: thermal. `kxpoweroff.c`: power off.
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
