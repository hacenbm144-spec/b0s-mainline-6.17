# gpu — Xclipse 920 on mainline amdgpu

The Xclipse 920 (Exynos 2200, AMD RDNA2 "Vangogh-lite", sgpu `CHIP_VANGOGH_LITE`)
brought up on the mainline **amdgpu** driver on 6.17.

- `amdgpu_xclipse.c` — the bring-up block: presents the GPU to amdgpu
  (PCI `1002:73A0`), GC 10.3-class register layout, no VRAM / no NBIO.
- `amdgpu_xclipse_ifpo.c` — **inter-frame power-off (IFPO)**: the core powers off
  only when provably idle (no holder, fences signalled, IH ring empty, CP/CPF idle,
  RLC idle), and every register access / doorbell wakes it first under one lock, so
  nothing can touch GC while it is off. Since 29 December 2026 it also releases a compute doorbell that stayed
  latched (`CP_PQ_STATUS`) and kept the core on while the phone slept.
- `amdgpu_xclipse_ih.c`, `amdgpu_xclipse_gih.h` — the interrupt block (gIH).
- `amdgpu_xclipse_compat.c` / `.h` — the Samsung sgpu ioctls `vulkan.samsung.so`
  expects, as bookkeeping stubs (idea from JeyKul/s22u-mainline).
- `kxgpuboot.c` — the **bring-up method**: power the core (pmucal EVT1.1), clocks
  (ACPM G3D DVFS), then the secure firmware verify + RLC autoload + MEC start, in
  stock sgpu order, before amdgpu loads.
- `kxg3d.c` — the G3D DVFS governor that holds the core on across clock changes
  (pairs with IFPO).

## A GPU hang no longer freezes the phone

`patches/hang-stops-only-the-guilty-program.patch`: on a timeout only the program that hangs is stopped and the queue
goes on. Found after a camera app wrote to forbidden memory and froze the phone. In four tests made on purpose the
picture stopped for about 5 seconds and everything went on. Why that app hangs the GPU is still open.

## The signed firmware is NOT included

`kxgpuboot.c` pulls the signed RLC image in **at build time** via
`.incbin` from an external path (`sgpu_rmem_verified.bin`). That image is a
**Samsung-signed binary and is not redistributed here** — supply it yourself at
build. What is published is the *method* that lets the stock-signed image verify on
a native mainline boot; no firmware bytes are in this repository.

## Provenance

The `amdgpu_xclipse_*` files are ports to the 6.17 amdgpu IP-block API. `amdgpu_xclipse_ih.c` is derived
from AMD's `vangogh_lite_ih.c` as shipped in Samsung's GPL kernel release, so it is GPL-2.0;
`amdgpu_xclipse_gih.h` is generated from AMD's MIT-licensed `gc_10_4_0` register headers and keeps their
notice. The ioctl idea in `amdgpu_xclipse_compat.c` comes from JeyKul/s22u-mainline (patch 0034). No Samsung
binaries are included.

## OpenGL over Vulkan (zink): memory

`patches/mesa-zink-loader-context-keeps-memory.patch` is for Mesa 25.3.6. A game that loads in a second thread kept deleted
buffers until it ended. The patch repairs that in our test program. PUBG Mobile still grows from match to match for a
second reason that is not known yet.
