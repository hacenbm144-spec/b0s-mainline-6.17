# camera — mainline 6.17 driver modules

The kx-authored camera driver modules for b0s on mainline 6.17. Samsung/AOSP
sources that were ported (a dma-buf container, an ION/dma-heap helper) are **not**
redistributed here — only kx-original modules are published.

- `kxcamsmmu.c` — the camera SysMMU window (the large mapping window + guard that
  let long recordings run) and single-range IOVA sharing.
- `kxcontig2.c` — contiguous-buffer helper.
- `kxcampd2.c` — camera power-domain bring-up.
- `kxcamacpmreg.c`, `kxcsildo.c`, `kxpmicrd.c`, `kxs26gpio.c` — I3C / camera PMIC
  and GPIO glue.
- `kxmfcpd.c`, `kx_mfc_buf.c` — MFC (video codec) power domain and buffers.
- `kxsenpop.c`, `kxcamhold.c` — sensor power / hold helpers.

Known ceiling: the camera HAL is safe at its "v7" stream configuration; wider
port-table configurations caused DMA-overrun panics, because the SysMMU translates
addresses but does not bounds-check writes. 4000×3000 JPEG works on all five
sensors.
