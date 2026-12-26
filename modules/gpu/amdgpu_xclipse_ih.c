// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 Advanced Micro Devices, Inc.  (vangogh_lite_ih.c, from Samsung's GPL kernel release)
 *
 * amdgpu_xclipse_ih.c - interrupt handler block for the Samsung Xclipse 920 (VANGOGH_LITE "gIH").
 * Port of Samsung sgpu vangogh_lite_ih.c (AMD copyright, Linux 5.10) to the 6.17 amdgpu IP-block API.
 * gIH: IH ring in physically addressed system memory (no GPU VA), no doorbell, wptr write-back forced off (gIH
 * hardware issue noted by Samsung), registers GIH_* in the GC block (amdgpu_xclipse_gih.h, generated from sgpu
 * gc_10_4_0 headers). IV format = the standard 32-byte soc15 vector; only GFXHUB exists so vmid_src is forced to 0.
 * The interrupt line is the fake-PCI INTA (kxfakepci) = GIC SPI 0x1d3, proven by kxgfx10 stage 7.
 */
#include "amdgpu.h"
#include "amdgpu_ih.h"
#include "soc15_common.h"
#include "amdgpu_xclipse_gih.h"

static void xclipse_ih_set_interrupt_funcs(struct amdgpu_device *adev);

static void xclipse_ih_enable_interrupts(struct amdgpu_device *adev)
{
	u32 ih_rb_cntl = RREG32_SOC15(GC, 0, mmGIH_RB_CNTL);

	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, RB_ENABLE, 1);
	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, ENABLE_INTR, 1);
	WREG32_SOC15(GC, 0, mmGIH_RB_CNTL, ih_rb_cntl);
	adev->irq.ih.enabled = true;
}

static void xclipse_ih_disable_interrupts(struct amdgpu_device *adev)
{
	u32 ih_rb_cntl = RREG32_SOC15(GC, 0, mmGIH_RB_CNTL);

	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, RB_ENABLE, 0);
	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, ENABLE_INTR, 0);
	WREG32_SOC15(GC, 0, mmGIH_RB_CNTL, ih_rb_cntl);
	WREG32_SOC15(GC, 0, mmGIH_RB_RPTR, 0);
	WREG32_SOC15(GC, 0, mmGIH_RB_WPTR, 0);
	adev->irq.ih.enabled = false;
	adev->irq.ih.rptr = 0;
}

static uint32_t xclipse_ih_rb_cntl(struct amdgpu_ih_ring *ih, uint32_t ih_rb_cntl)
{
	int rb_bufsz = order_base_2(ih->ring_size / 4);

	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 1);
	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, WPTR_OVERFLOW_ENABLE, 1);
	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, RB_SIZE, rb_bufsz);
	/* Samsung: gIH wptr write-back has a hardware issue -> never enabled; wptr is read from GIH_RB_WPTR */
	ih_rb_cntl = REG_SET_FIELD(ih_rb_cntl, GIH_RB_CNTL, WPTR_WRITEBACK_ENABLE, 0);
	return ih_rb_cntl;
}

static int xclipse_ih_irq_init(struct amdgpu_device *adev)
{
	struct amdgpu_ih_ring *ih = &adev->irq.ih;
	u32 ih_rb_cntl;

	xclipse_ih_disable_interrupts(adev);

	/* ring base [39:8] of the 40-bit physical address */
	WREG32_SOC15(GC, 0, mmGIH_RB_BASE, ih->gpu_addr >> 8);
	ih_rb_cntl = xclipse_ih_rb_cntl(ih, RREG32_SOC15(GC, 0, mmGIH_RB_CNTL));
	WREG32_SOC15(GC, 0, mmGIH_RB_CNTL, ih_rb_cntl);
	WREG32_SOC15(GC, 0, mmGIH_RB_RPTR, 0);
	WREG32_SOC15(GC, 0, mmGIH_RB_WPTR, 0);

	pci_set_master(adev->pdev);
	xclipse_ih_enable_interrupts(adev);
	dev_info(adev->dev, "xclipse: gIH ring %u bytes at %#llx, RB_CNTL %#x, irq %d\n",
		 ih->ring_size, ih->gpu_addr, RREG32_SOC15(GC, 0, mmGIH_RB_CNTL), adev->pdev->irq);
	return 0;
}

static u32 xclipse_ih_get_wptr(struct amdgpu_device *adev, struct amdgpu_ih_ring *ih)
{
	u32 wptr, tmp;

	wptr = RREG32_NO_KIQ(SOC15_REG_OFFSET(GC, 0, mmGIH_RB_WPTR));	/* no write-back on gIH */

	if (!REG_GET_FIELD(wptr, GIH_RB_WPTR, RB_OVERFLOW))
		goto out;

	/* overflow: restart from the oldest not-overwritten vector (wptr + 32) */
	wptr = REG_SET_FIELD(wptr, GIH_RB_WPTR, RB_OVERFLOW, 0);
	tmp = (wptr + 32) & ih->ptr_mask;
	dev_warn(adev->dev, "IH RB overflow, (0x%08X, 0x%08X, 0x%08X)\n", wptr, ih->rptr, tmp);
	ih->rptr = tmp;
	tmp = RREG32_NO_KIQ(SOC15_REG_OFFSET(GC, 0, mmGIH_RB_CNTL));
	tmp = REG_SET_FIELD(tmp, GIH_RB_CNTL, WPTR_OVERFLOW_CLEAR, 1);
	WREG32_NO_KIQ(SOC15_REG_OFFSET(GC, 0, mmGIH_RB_CNTL), tmp);
out:
	return wptr & ih->ptr_mask;
}

static void xclipse_ih_decode_iv(struct amdgpu_device *adev, struct amdgpu_ih_ring *ih,
				 struct amdgpu_iv_entry *entry)
{
	amdgpu_ih_decode_iv_helper(adev, ih, entry);	/* standard 32-byte soc15 vector */
	entry->vmid_src = 0;				/* only GFXHUB on VL */
}

static void xclipse_ih_set_rptr(struct amdgpu_device *adev, struct amdgpu_ih_ring *ih)
{
	WREG32_SOC15(GC, 0, mmGIH_RB_RPTR, ih->rptr);	/* gIH has no doorbell */
}

static int xclipse_ih_early_init(struct amdgpu_ip_block *ip_block)
{
	xclipse_ih_set_interrupt_funcs(ip_block->adev);
	return 0;
}

static int xclipse_ih_sw_init(struct amdgpu_ip_block *ip_block)
{
	struct amdgpu_device *adev = ip_block->adev;
	int r;

	r = amdgpu_ih_ring_init(adev, &adev->irq.ih, 4 * 1024, true);	/* gIH uses physical addresses */
	if (r)
		return r;
	adev->irq.ih.use_doorbell = false;
	return amdgpu_irq_init(adev);
}

static int xclipse_ih_sw_fini(struct amdgpu_ip_block *ip_block)
{
	struct amdgpu_device *adev = ip_block->adev;

	amdgpu_irq_fini_sw(adev);
	return 0;
}

static int xclipse_ih_hw_init(struct amdgpu_ip_block *ip_block)
{
	return xclipse_ih_irq_init(ip_block->adev);
}

static int xclipse_ih_hw_fini(struct amdgpu_ip_block *ip_block)
{
	xclipse_ih_disable_interrupts(ip_block->adev);
	mdelay(1);
	return 0;
}

static int xclipse_ih_suspend(struct amdgpu_ip_block *ip_block)
{
	return xclipse_ih_hw_fini(ip_block);
}

static int xclipse_ih_resume(struct amdgpu_ip_block *ip_block)
{
	return xclipse_ih_hw_init(ip_block);
}

static bool xclipse_ih_is_idle(struct amdgpu_ip_block *ip_block)
{
	return true;
}

static int xclipse_ih_wait_for_idle(struct amdgpu_ip_block *ip_block)
{
	return 0;
}

static int xclipse_ih_soft_reset(struct amdgpu_ip_block *ip_block)
{
	return 0;
}

static int xclipse_ih_set_clockgating_state(struct amdgpu_ip_block *ip_block, enum amd_clockgating_state state)
{
	return 0;	/* IH clock gating off for bring-up (cg_flags 0) */
}

static int xclipse_ih_set_powergating_state(struct amdgpu_ip_block *ip_block, enum amd_powergating_state state)
{
	return 0;
}

static void xclipse_ih_get_clockgating_state(struct amdgpu_ip_block *ip_block, u64 *flags)
{
}

static const struct amd_ip_funcs xclipse_ih_ip_funcs = {
	.name = "xclipse_ih",
	.early_init = xclipse_ih_early_init,
	.sw_init = xclipse_ih_sw_init,
	.sw_fini = xclipse_ih_sw_fini,
	.hw_init = xclipse_ih_hw_init,
	.hw_fini = xclipse_ih_hw_fini,
	.suspend = xclipse_ih_suspend,
	.resume = xclipse_ih_resume,
	.is_idle = xclipse_ih_is_idle,
	.wait_for_idle = xclipse_ih_wait_for_idle,
	.soft_reset = xclipse_ih_soft_reset,
	.set_clockgating_state = xclipse_ih_set_clockgating_state,
	.set_powergating_state = xclipse_ih_set_powergating_state,
	.get_clockgating_state = xclipse_ih_get_clockgating_state,
};

static const struct amdgpu_ih_funcs xclipse_ih_funcs = {
	.get_wptr = xclipse_ih_get_wptr,
	.decode_iv = xclipse_ih_decode_iv,
	.decode_iv_ts = amdgpu_ih_decode_iv_ts_helper,
	.set_rptr = xclipse_ih_set_rptr,
};

static void xclipse_ih_set_interrupt_funcs(struct amdgpu_device *adev)
{
	adev->irq.ih_funcs = &xclipse_ih_funcs;
}

const struct amdgpu_ip_block_version xclipse_ih_ip_block = {
	.type = AMD_IP_BLOCK_TYPE_IH,
	.major = 1,
	.minor = 0,
	.rev = 0,
	.funcs = &xclipse_ih_ip_funcs,
};
