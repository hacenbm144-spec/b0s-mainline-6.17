# audio — ABOX on mainline 6.17

The Samsung ABOX sound driver is GPL source from Samsung's OSRC and is **not**
redistributed here. Published here is the kx-authored glue that runs ABOX on
mainline 6.17 on b0s, giving earpiece, microphone, and speakerphone audio on a
cellular call.

- `kx_abox_shim.c` — vendor SoC APIs ABOX needs, re-implemented for 6.17.
- `kx_abox_smmu.c` — ABOX SysMMU glue.
- `kx_cmu_aud.c` — AUD CMU clock setup (the UAIF clock-mux fix that paced capture
  correctly).
- `kxvss/kxvss.c` — VSS control (the piece that carried call voice).
- `kxyv12vk.c` — YV12 helper.
- `bt-call/` — what was needed for call audio over Bluetooth.
- `gen_abox_ov.py`, `gen_audio_ov.py`, `abox.dts`, `audio.dts`, `Kbuild.wrap` —
  overlay generation and build glue.

Observed on device: call audio in both directions — earpiece, microphone, and
speakerphone.
