# video: the MFC video chip under Android on mainline 6.17

The chip plays H.264, HEVC, VP9 and AV1 through Samsung's own Codec2 service (not included). The driver is Samsung's
GPL MFC driver, also not included. Here are the changes that were missing between the chip and the screen.

## What was wrong

1. **The graphics libraries did not know the chip's picture formats** `0x105` and `0x11d`. Both are NV12.
   Fixed in RADV and in Mesa's EGL (`patches/`).
2. **Rows did not match.** The chip writes rows in steps of 256 bytes. The buffer allocator (minigbm) must reserve NV12
   pictures the same way. This was changed in the ROM's binary, so there is no source patch here.
3. **The colour plane was at the wrong place.** Both planes are one buffer, and the driver gave the chip the start of
   the buffer for each of them.
4. **Old spots in the picture.** `amdgpu` does not clean the CPU cache when it lends out a buffer, so the MFC driver has to.
5. **The new libraries must be in place before SurfaceFlinger starts.** With the old Vulkan library it crashed at the
   first chip picture.

## Results, 31 December 2026, one phone

Colour bars, every seventh picture checked point by point: 0 wrong points for all four codecs.

The same 720x1280 film at 30 pictures a second in the Gallery, screen on, whole phone:

| Codec | video chip | software player | rounds |
|---|---|---|---|
| HEVC | 2178 mW | 2363 mW | 4 + 4 |
| VP9 | 2134 mW | 2329 mW | 4 + 4 |
| AV1 | 2150 mW | 2234 mW | 2 + 2, they overlap: not certain |

Not tested: HDR, 10-bit, a change of picture size during play. Some apps bring their own software player and do not
always use the chip.

## Draw at the speed of the film

A browser draws 120 pictures a second even while it plays a film with 30. With the app limited to 30 the whole phone used
1070 mW less in a YouTube test in the browser, about a third. `tools/kxvideo.c` does this by itself: while the chip plays a
film for the app in front it asks SurfaceFlinger for the film's rate. The limit goes at the first touch, in about 1 ms.
It only notices that there was a touch, not where.

## Files

- `patches/radv-exynos-video-formats.patch`: for RADV (radv-xclipse v1.9.5).
- `patches/mesa-u_gralloc-exynos-video-formats.patch`: for Mesa 25.3.6.
- `patches/mfc-decoder-planes-and-cache.patch`: for Samsung's MFC driver as ported to 6.17.
- `tools/kxvdec.c`: decodes a film with one named decoder, prints speed and CPU time, checks colour bars.
- `tools/kxyv12vk.c`: imports a YV12 buffer into Vulkan and prints every step.
- `tools/kxvideo.c`: limits the app that plays a film on the chip to the film's rate. Build with the Android NDK.
