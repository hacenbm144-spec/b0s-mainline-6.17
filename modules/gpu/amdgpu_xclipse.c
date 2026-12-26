// SPDX-License-Identifier: MIT
/*
 * amdgpu_xclipse.c - Samsung Xclipse 920 (Exynos 2200, sgpu CHIP_VANGOGH_LITE) on mainline amdgpu.
 * Presented by kxfakepci.ko as PCI 1002:73A0 subsystem 144d:0920. Power, clocks, secure firmware verify, RLC autoload
 * and MEC start are done before amdgpu loads (kxgpuboot.ko). Register layout = GC 10.3 without the CE.
 * Reg bases (sgpu vangogh_lite_ip_offset.h): GC inst0 segments {0x1260, 0xA000}; NBIO table exists but VL has no NBIO
 * registers - every NBIO hook below is register-free. sgpu: VL get_memsize = 0 (no VRAM), emit_hdp_flush returns early.
 * Stages (amdgpu.xclipse_stop): 1 = stop before any register access, 2 = stop after early_init, 0 = run on.
 */
#include "amdgpu.h"
#include "nv.h"
#include "gmc_v10_0.h"
#include "gfx_v10_0.h"
#include "soc15_common.h"
#include "gc/gc_10_3_0_offset.h"

extern const struct amdgpu_ip_block_version xclipse_ih_ip_block;	/* amdgpu_xclipse_ih.c */

static int xclipse_stop = 0;
module_param(xclipse_stop, int, 0444);
MODULE_PARM_DESC(xclipse_stop, "Xclipse bring-up: stop after stage N (1 = no register access, 2 = after early_init, 0 = none)");

static u32 xclipse_gc_base[5]   = { 0x00001260, 0x0000A000, 0, 0, 0 };
static u32 xclipse_nbio_base[5] = { 0x00000000, 0x00000014, 0x00000D20, 0x00010400, 0x0241B000 };
static const struct nbio_hdp_flush_reg xclipse_hdp_flush_reg;

bool amdgpu_is_xclipse(struct amdgpu_device *adev)
{
	struct pci_dev *p = adev->pdev;

	return p && p->vendor == 0x1002 && p->device == 0x73A0 &&
	       p->subsystem_vendor == 0x144d && p->subsystem_device == 0x0920;
}

/* userspace identity = what sgpu reports for the Xclipse 920 (radv-xclipse keys on family/external_rev/chip_rev) */
void amdgpu_xclipse_fixup_dev_info(struct amdgpu_device *adev, struct drm_amdgpu_info_device *di)
{
	di->family = AMDGPU_FAMILY_VGH;			/* sgpu amdgpu_get_family_mgfx: MGFX0 -> VGH (144) */
	di->external_rev = 0x80;			/* sgpu nv.c: M0 */
	di->chip_rev = RREG32_SOC15(GC, 0, mmGRBM_CHIP_REVISION);	/* sgpu nbio_v2_3_get_chip_revision */
	di->ids_flags &= ~(u64)AMDGPU_IDS_FLAGS_FUSION;	/* sgpu: VL is not AMD_IS_APU */
	di->ids_flags &= ~(u64)AMDGPU_IDS_FLAGS_TMZ;
}

void amdgpu_xclipse_fixup_mem_info(struct amdgpu_device *adev, struct drm_amdgpu_memory_info *mem)
{
	memset(&mem->vram, 0, sizeof(mem->vram));	/* sgpu: no VRAM heap on VANGOGH_LITE */
	memset(&mem->cpu_accessible_vram, 0, sizeof(mem->cpu_accessible_vram));
}

bool amdgpu_xclipse_stop_at(struct amdgpu_device *adev, int stage)
{
	return amdgpu_is_xclipse(adev) && xclipse_stop == stage;
}

/* ---- register-free NBIO (VL has no NBIO block) ---- */
static u32 x_ret0(struct amdgpu_device *adev) { return 0; }
static u32 x_rev(struct amdgpu_device *adev) { return adev->pdev->revision; }
static void x_void(struct amdgpu_device *adev) { }
static void x_bool(struct amdgpu_device *adev, bool enable) { }
static void x_cgstate(struct amdgpu_device *adev, u64 *flags) { }
static void x_dbrange(struct amdgpu_device *adev, int instance, bool use_doorbell, int doorbell_index, int doorbell_size) { }
static void x_vcn_dbrange(struct amdgpu_device *adev, bool use_doorbell, int doorbell_index, int instance) { }
static void x_ih_dbrange(struct amdgpu_device *adev, bool use_doorbell, int doorbell_index) { }

static const struct amdgpu_nbio_funcs xclipse_nbio_funcs = {
	.get_hdp_flush_req_offset = x_ret0,
	.get_hdp_flush_done_offset = x_ret0,
	.get_pcie_index_offset = x_ret0,
	.get_pcie_data_offset = x_ret0,
	.get_pcie_index_hi_offset = x_ret0,
	.get_pcie_port_index_offset = x_ret0,
	.get_pcie_port_data_offset = x_ret0,
	.get_rev_id = x_rev,
	.mc_access_enable = x_bool,
	.get_memsize = x_ret0,			/* sgpu: VANGOGH_LITE has no VRAM */
	.sdma_doorbell_range = x_dbrange,
	.vpe_doorbell_range = x_dbrange,
	.vcn_doorbell_range = x_vcn_dbrange,
	.gc_doorbell_init = x_void,
	.enable_doorbell_aperture = x_bool,
	.enable_doorbell_selfring_aperture = x_bool,
	.ih_doorbell_range = x_ih_dbrange,
	.enable_doorbell_interrupt = x_bool,
	.update_medium_grain_clock_gating = x_bool,
	.update_medium_grain_light_sleep = x_bool,
	.get_clockgating_state = x_cgstate,
	.ih_control = x_void,
	.init_registers = x_void,
	.remap_hdp_registers = x_void,
	.enable_aspm = x_bool,
	.program_aspm = x_void,
	.apply_lc_spc_mode_wa = x_void,
	.apply_l1_link_width_reconfig_wa = x_void,
	.clear_doorbell_interrupt = x_void,
	.set_reg_remap = x_void,		/* nv_common_early_init calls it unconditionally */
};

/* ---- register-free HDP (VL has no HDP block; sgpu skips every HDP flush) ---- */
static void x_hdp_ring(struct amdgpu_device *adev, struct amdgpu_ring *ring) { }
static void x_hdp_cg(struct amdgpu_device *adev, bool enable) { }
static void x_hdp_cgstate(struct amdgpu_device *adev, u64 *flags) { }
static void x_hdp_init(struct amdgpu_device *adev) { }
static const struct amdgpu_hdp_funcs xclipse_hdp_funcs = {
	.flush_hdp = x_hdp_ring,
	.invalidate_hdp = x_hdp_ring,
	.update_clock_gating = x_hdp_cg,
	.get_clock_gating_state = x_hdp_cgstate,
	.init_registers = x_hdp_init,
};

int amdgpu_xclipse_set_ip_blocks(struct amdgpu_device *adev)
{
	int i, r;

	dev_info(adev->dev, "xclipse: Samsung Xclipse 920 (VANGOGH_LITE) rev %#x, rmmio %pa size %#lx, stop=%d\n",
		 adev->pdev->revision, &adev->rmmio_base, (unsigned long)adev->rmmio_size, xclipse_stop);
	if (xclipse_stop == 1) {
		dev_info(adev->dev, "xclipse: stage 1 reached (bound, no register touched) - stopping\n");
		return -ENODEV;
	}
	for (i = 0; i < HWIP_MAX_INSTANCE; i++) {
		adev->reg_offset[GC_HWIP][i] = xclipse_gc_base;
		adev->reg_offset[NBIO_HWIP][i] = xclipse_nbio_base;	/* never read: nbio funcs are register-free */
	}
	adev->ip_versions[GC_HWIP][0] = IP_VERSION(10, 3, 0);	/* GC 10.3 register layout (99.2% identical), no CE */
	adev->family = AMDGPU_FAMILY_NV;
	adev->flags |= AMD_IS_APU;				/* system memory only, no VRAM aperture */
	adev->gmc.is_app_apu = true;	/* no VRAM carve-out (as MI300A): dummy VRAM mgr, no aper ioremap, no stolen VGA */
	adev->nbio.funcs = &xclipse_nbio_funcs;
	xclipse_ifpo_register(adev);
	adev->nbio.hdp_flush_reg = &xclipse_hdp_flush_reg;
	adev->hdp.funcs = &xclipse_hdp_funcs;
	adev->clock.spll.reference_freq = 2560;	/* sgpu nv_get_xclk: 25.6 MHz (10 kHz units) */
	adev->clock.default_sclk = 30300;		/* 303 MHz: the ACPM G3D rate kxgpuboot requests */

	/* gfx config = sgpu vangogh_lite_gpu_info_bin (gpu_info v1.1, ip 10.3) */
	adev->gfx.config.max_shader_engines = 1;
	adev->gfx.config.max_cu_per_sh = 6;		/* stated directly (desktop: 2 x WGPs per SA) */
	adev->gfx.config.max_sh_per_se = 1;
	adev->gfx.config.max_backends_per_se = 3;
	adev->gfx.config.max_texture_channel_caches = 4;
	adev->gfx.config.max_gprs = 1024;
	adev->gfx.config.max_gs_threads = 32;
	adev->gfx.config.gs_vgt_table_depth = 32;
	adev->gfx.config.gs_prim_buffer_depth = 1792;
	adev->gfx.config.double_offchip_lds_buf = 1;
	adev->gfx.cu_info.wave_front_size = 32;
	adev->gfx.cu_info.max_waves_per_simd = 16;
	adev->gfx.cu_info.max_scratch_slots_per_cu = 32;
	adev->gfx.cu_info.lds_size = 64;
	adev->gfx.config.num_sc_per_sh = 1;
	adev->gfx.config.num_packer_per_sc = 3;

	r = amdgpu_device_ip_block_add(adev, &nv_common_ip_block);
	if (!r) r = amdgpu_device_ip_block_add(adev, &gmc_v10_0_ip_block);
	if (!r) r = amdgpu_device_ip_block_add(adev, &xclipse_ih_ip_block);	/* gIH (sgpu VL order) */
	if (!r) r = amdgpu_device_ip_block_add(adev, &gfx_v10_0_ip_block);
	dev_info(adev->dev, "xclipse: GC 10.3.0 bases %#x/%#x, family NV, APU, %d IP blocks (r=%d)\n",
		 xclipse_gc_base[0], xclipse_gc_base[1], adev->num_ip_blocks, r);
	return r;
}
