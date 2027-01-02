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
buffers until it ended. The patch repairs that in our test program.

PUBG Mobile grew from match to match for a second reason: zink thought that freed pieces were still in use. With that
repaired it stays at about 343 MB in a real match instead of 1900 MB. Mesa fixed the same thing in 26.1.2 ("zink/bo: check
for usage before completion when reclaiming bos"), so there is no patch here: use that version or take that commit.

## OpenGL over Vulkan (zink): old parts in a picture

`patches/mesa-zink-wait-for-image-uploads.patch`, for Mesa 25.3.6. zink copies an upload on a separate command list, and on
RADV nothing made the next draw wait for it. In our test every 128th upload still showed a part of the previous picture.
With the patch: 0 of 10,400 pictures wrong.

## RADV

The phone runs [radv-xclipse](https://github.com/JimVulkan/radv-xclipse) v2.0.0 since 2 January 2027.

- `patches/radv-2.0.0-android-on-6.17.patch`: everything this ROM changes in it. Much of it is only for this ROM: it reads the
  buffer handles of minigbm, draws into a tiled copy where a window is linear, and offers two queues. It contains the
  older `modules/video/patches/radv-exynos-video-formats.patch`.
- `patches/libdrm-2.4.133-render-node-name.patch`: only if the render node is called `kxrender0`, as here.

Three changes that are useful for others are proposed to that project:
[pull request 64](https://github.com/JimVulkan/radv-xclipse/pull/64).

In our tests v2.0.0 is as fast as v1.9.5: 5.13 and 6.00 ms for nine full-screen layers at 500 MHz with both. No game was
measured with it yet.

**For any driver on this kernel:** mainline `amdgpu` maps only the buffers in the submit's list. Samsung's kernel keeps imported
buffers mapped by itself, so drivers written for it may leave them out. On 6.17 that gives page faults and a GPU hang. We met it in
RADV and in the native OpenGL driver (radeonsi). With the list complete, radeonsi also draws correct pictures into Android
windows here; it is not in daily use.
