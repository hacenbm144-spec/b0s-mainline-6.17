# modem — cpif port to mainline 6.17

Samsung's CP interface (`cpif`) and its link-device stack are GPL source from
Samsung's OSRC and are **not** redistributed here. What is published is the
kx-authored glue that makes that stack build and run on mainline 6.17 on b0s
(s5e9925), plus the findings that got cellular data, voice, and SMS working.

## Published here
- `kx_cp_shim.c` — the vendor SoC APIs `cpif` needs, re-implemented for 6.17
  (`exynos_pmu_*` as plain MMIO; the s5e9925 `cal_cp_*` power sequences).
- `kxcp-ov.dts` (built into `kxcp_ov_dtbo.h` by `../build.sh`), `kx617_compat.h` — device-tree overlay and compat glue.
- `service.sh` — the start-order fix.

## Findings (described, not dumped)
- **CPIF IOMMU:** the downlink descriptor ring is mapped through a `kx_v2p()`
  helper (memremap VA on 6.17), with a non-fatal fault path
  (`CONFIG_EXYNOS_CPIF_IOMMU`).
- **ECT:** the ECT binary at the reserved-memory node is parsed in (MIF / CP_CPU
  DVFS level tables).
- **FW_READY gating:** the Samsung RIL holds pushed unsolicited messages until
  Android sets `FW_READY=1`; the vendor radio manager was sending it before rild
  was ready, so incoming SMS was dropped inside rild.
- **Start-order:** `service.sh` stops the vendor radio manager before rild and
  restarts it a few seconds later, on every rild restart.

Observed on device: cellular data, voice, and incoming/outgoing SMS; no CP crashes
and no SysMMU faults over a working session.
