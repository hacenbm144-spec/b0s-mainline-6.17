/* SPDX-License-Identifier: GPL-2.0 */
/*
 * kxdecon_hw.h (2026-11-15): the hardware side of kxdecon, assembled only from pieces proven on this phone:
 *   - DPU sysmmu (DPUF0 d0/d1 0x1AC40000/0x1AC50000, v8.2) with our LV1 table at 0xD1C00000 (kx_fb spare):
 *     catch-all section -> scratch 0xD1E00000, kx_fb identity, LV2 4 KB windows for scanout  (kxdpusmmu 1/2a/2c)
 *   - primary  = DECON win2 / DPP ch0: BASE0 0x40 (32-bit IOVA) + SRC_WIDTH 0x10 = pitch/4          (kxdpusmmu 2b/2c)
 *   - overlay  = DECON win3 / DPP ch1: IN_CTRL/SRC/IMG/BASE + DPP IO_CON/IMG + WIN START/END + WINCON3 (kxm1, job458)
 *   - flush    = DECON SHD_REG_UP_REQ 0x50 = 0x9000FFFF, then poll until bits clear (frame start)     (kxdpusmmu 2b)
 *   - vblank   = DECON0 frame_done, SPI 370, INT_EN 0x60 / INT_PEND 0x70 (W1C)                        (kxvblank)
 * Windows (IOVA, each 32 MB, LV2 tables after the LV1 table):
 *   0xF6200000, 0xF8200000 = primary double buffer; 0xFA200000, 0xFC200000 = overlay double buffer.
 * Buffers are kxdecon shmem GEM objects pinned in prepare_fb (drm_gem_shmem_pin) and unpinned in cleanup_fb.
 */
#ifndef KXDECON_HW_H
#define KXDECON_HW_H
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/interrupt.h>

#define KXH_PT_PA	0xd1c00000ULL
#define KXH_L2_PA	0xd1c40000ULL
#define KXH_SCRATCH_PA	0xd1e00000ULL
#define KXH_FB_PA	0xd0000000ULL
#define KXH_FB_SZ	0x2000000ULL
#define KXH_WIN_MB	32
#define KXH_NWIN	4
static const u64 kxh_win_iova[KXH_NWIN] = { 0xf6200000ULL, 0xf8200000ULL, 0xfa200000ULL, 0xfc200000ULL };
#define SECT(pa)	((u32)((pa) >> 4) | 2)
#define SLPD(pa)	((u32)((pa) >> 4) | 1)
#define SPAGE(pa)	((u32)((pa) >> 4) | 2)

#define KXH_NSMMU	2
static const unsigned long kxh_smmu_pa[KXH_NSMMU] = { 0x1ac40000UL, 0x1ac50000UL };
#define SMMU_CTRL	0x0000
#define SMMU_VERSION	0x0034
#define SMMU_CTRL_VM0	0x8000
#define SMMU_FLPT_VM0	0x800c
#define SMMU_FLUSH	0x8010

#define DECON0_PA	0x19f00000UL
#define DPP0_PA		0x1ad00000UL
#define DPP1_PA		0x1ad01000UL
#define DPPCORE1_PA	0x1ad31000UL
#define WIN3_PA		0x19f13000UL
#define WINCON3_PA	0x19f33000UL
#define KXH_SPI		370
#define INT_EN		BIT(0)
#define INT_FRAME_DONE	BIT(13)

struct kxh {
	void __iomem *smmu[KXH_NSMMU];
	u32 smmu_ctrl[KXH_NSMMU], smmu_vm0[KXH_NSMMU], smmu_flpt[KXH_NSMMU];
	u32 *pt, *l2;
	void __iomem *decon, *dpp0, *dpp1, *core1, *win3, *wcon3;
	u32 fw0;			/* ch0 SRC_WIDTH at load (kx_fb: 1440) */
	u32 int_en0;
	unsigned int virq;
	int cur[2];			/* window being scanned per plane, -1 = kx_fb (primary) / off (overlay) */
	bool on;
	u64 flips[2], latch_tmo, errs;
	u32 blend, ovl_rej, ovl_x, ovl_y, ovl_w, ovl_h;
};

static inline u64 kxh_wait_latch(struct kxh *h)
{
	u64 t0 = ktime_get_ns();

	while ((readl(h->decon + 0x50) & 0xffff) && ktime_get_ns() - t0 < 25 * NSEC_PER_MSEC)
		usleep_range(150, 300);
	if (readl(h->decon + 0x50) & 0xffff)
		h->latch_tmo++;
	return (ktime_get_ns() - t0) / 1000;
}

static inline void kxh_flush(struct kxh *h)
{
	writel(0x9000FFFF, h->decon + 0x50);
	kxh_wait_latch(h);
}

/* write the pinned pages of a shmem object into IOVA window w */
static inline int kxh_map(struct kxh *h, int w, struct page **pages, size_t size)
{
	u32 *t = h->l2 + w * KXH_WIN_MB * 256;
	unsigned int n = DIV_ROUND_UP(size, PAGE_SIZE), i;

	if (n > KXH_WIN_MB * 256)
		return -E2BIG;
	for (i = 0; i < n; i++)
		t[i] = SPAGE(page_to_phys(pages[i]));
	wmb();
	for (i = 0; i < KXH_NSMMU; i++)
		writel(1, h->smmu[i] + SMMU_FLUSH);
	return 0;
}

static inline int kxh_init(struct kxh *h)
{
	u64 pa;
	int i;

	memset(h, 0, sizeof(*h));
	h->cur[0] = h->cur[1] = -1;
	for (i = 0; i < KXH_NSMMU; i++) {
		h->smmu[i] = ioremap(kxh_smmu_pa[i], 0x9000);
		if (!h->smmu[i] || readl(h->smmu[i] + SMMU_VERSION) != 0x80400000)
			return -ENODEV;
		h->smmu_ctrl[i] = readl(h->smmu[i] + SMMU_CTRL);
		h->smmu_vm0[i] = readl(h->smmu[i] + SMMU_CTRL_VM0);
		h->smmu_flpt[i] = readl(h->smmu[i] + SMMU_FLPT_VM0);
		if ((h->smmu_ctrl[i] & 1) || (h->smmu_vm0[i] & 1))
			return -EBUSY;		/* someone (kxdpusmmu) already owns translation */
	}
	h->decon = ioremap(DECON0_PA, 0x1000);
	h->dpp0 = ioremap(DPP0_PA, 0x1000);
	h->dpp1 = ioremap(DPP1_PA, 0x1000);
	h->core1 = ioremap(DPPCORE1_PA, 0x1000);
	h->win3 = ioremap(WIN3_PA, 0x100);
	h->wcon3 = ioremap(WINCON3_PA, 0x100);
	h->pt = memremap(KXH_PT_PA, 65536 * 4, MEMREMAP_WC);
	h->l2 = memremap(KXH_L2_PA, KXH_NWIN * KXH_WIN_MB * 1024, MEMREMAP_WC);
	if (!h->decon || !h->dpp0 || !h->dpp1 || !h->core1 || !h->win3 || !h->wcon3 || !h->pt || !h->l2)
		return -ENOMEM;
	h->fw0 = readl(h->dpp0 + 0x10);
	if (h->fw0 != 1440 || readl(h->dpp0 + 0x40) != (u32)KXH_FB_PA || readl(h->wcon3) != 0)
		return -EBUSY;			/* not the bootloader state we know */
	for (i = 0; i < 65536; i++)
		h->pt[i] = SECT(KXH_SCRATCH_PA);
	for (pa = KXH_FB_PA; pa < KXH_FB_PA + KXH_FB_SZ; pa += 0x100000)
		h->pt[pa >> 20] = SECT(pa);
	for (i = 0; i < KXH_NWIN * KXH_WIN_MB * 256; i++)
		h->l2[i] = SPAGE(KXH_SCRATCH_PA + ((u64)(i & 255) << 12));
	for (i = 0; i < KXH_NWIN * KXH_WIN_MB; i++)
		h->pt[(kxh_win_iova[i / KXH_WIN_MB] >> 20) + i % KXH_WIN_MB] = SLPD(KXH_L2_PA + i * 1024);
	wmb();
	for (i = 0; i < KXH_NSMMU; i++) {
		writel((u32)(KXH_PT_PA >> 12), h->smmu[i] + SMMU_FLPT_VM0);
		writel(1, h->smmu[i] + SMMU_FLUSH);
		writel(readl(h->smmu[i] + SMMU_CTRL) | 1u, h->smmu[i] + SMMU_CTRL);
		writel(readl(h->smmu[i] + SMMU_CTRL_VM0) | 1u, h->smmu[i] + SMMU_CTRL_VM0);
	}
	h->on = true;
	return 0;
}

/* primary: point ch0 at window w (pitch in bytes); w < 0 = back to kx_fb */
static inline void kxh_primary(struct kxh *h, int w, u32 pitch, u32 fmt)
{
	writel((readl(h->dpp0 + 0x08) & ~(0x3f << 8)) | (fmt << 8), h->dpp0 + 0x08);
	writel(readl(h->dpp0 + 0x04) & 0x0faa0000, h->dpp0 + 0x04);	/* W1C stale error bits (kxdpusmmu DPP_ERRS) */
	writel(w < 0 ? h->fw0 : pitch / 4, h->dpp0 + 0x10);
	writel(w < 0 ? (u32)KXH_FB_PA : (u32)kxh_win_iova[w], h->dpp0 + 0x40);
	h->cur[0] = w;
}

/* overlay: ch1 -> win3. fmt: 0 = ARGB, 1 = ABGR (DPP IN_CTRL format field, as kxblit). sx/sy/sw/sh source rect */
static inline void kxh_overlay(struct kxh *h, int w, u32 pitch, u32 fmt, u32 sx, u32 sy, u32 sw, u32 sh,
			       int dx, int dy, u32 fc0, u32 fc1)
{
	writel(0xff400000 | (fmt << 8), h->dpp1 + 0x08);
	writel(pitch / 4, h->dpp1 + 0x10);
	writel(sy + sh, h->dpp1 + 0x14);
	writel((sy << 16) | sx, h->dpp1 + 0x18);
	writel((sh << 16) | sw, h->dpp1 + 0x1c);
	writel((u32)kxh_win_iova[w], h->dpp1 + 0x40);
	writel(0xffffffff, h->dpp1 + 0x100);
	writel(0x80, h->core1 + 0x38);
	writel((sh << 16) | sw, h->core1 + 0x3c);
	writel(fc0, h->win3 + 0x04);
	writel(fc1, h->win3 + 0x08);
	writel((dy << 16) | dx, h->win3 + 0x0c);
	writel(((dy + sh - 1) << 16) | (dx + sw - 1), h->win3 + 0x10);
	writel(0x1 | (1 << 4), h->wcon3);
	h->cur[1] = w;
}

static inline void kxh_overlay_off(struct kxh *h)
{
	writel(0, h->wcon3);
	h->cur[1] = -1;
}

/* stop: overlay off, primary back to kx_fb, latch, translation off, sysmmu registers restored */
static inline void kxh_exit(struct kxh *h)
{
	int i;

	if (h->decon)
		writel(readl(h->decon + 0x30) & ~BIT(4), h->decon + 0x30);	/* HW trigger unmasked (frame-on-demand off) */
	if (h->on && h->decon) {
		kxh_overlay_off(h);
		kxh_primary(h, -1, 0, 0);
		kxh_flush(h);
		msleep(30);
		writel(0x00400000, h->dpp1 + 0x08);		/* ch1 back to its reset value */
		for (i = 0; i < KXH_NSMMU; i++) {
			writel(h->smmu_vm0[i] & ~1u, h->smmu[i] + SMMU_CTRL_VM0);
			writel(h->smmu_ctrl[i] & ~1u, h->smmu[i] + SMMU_CTRL);
			writel(1, h->smmu[i] + SMMU_FLUSH);
			writel(h->smmu_flpt[i], h->smmu[i] + SMMU_FLPT_VM0);
		}
		h->on = false;
	}
	if (h->virq) {
		writel(h->int_en0, h->decon + 0x60);
		free_irq(h->virq, h);
		irq_dispose_mapping(h->virq);
		h->virq = 0;
	}
}

static inline int kxh_irq_setup(struct kxh *h, irq_handler_t fn)
{
	struct device_node *gic = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	struct irq_fwspec fw = { 0 };
	u32 cells = 3;
	int ret;

	if (!gic)
		return -ENODEV;
	of_property_read_u32(gic, "#interrupt-cells", &cells);
	fw.fwnode = of_fwnode_handle(gic);
	fw.param_count = cells;
	fw.param[0] = 0;
	fw.param[1] = KXH_SPI;
	fw.param[2] = IRQ_TYPE_LEVEL_HIGH;
	h->virq = irq_create_fwspec_mapping(&fw);
	of_node_put(gic);
	if (!h->virq)
		return -EINVAL;
	h->int_en0 = readl(h->decon + 0x60);
	writel(INT_FRAME_DONE, h->decon + 0x70);
	ret = request_irq(h->virq, fn, 0, "kxdecon-decon0", h);
	if (ret) {
		irq_dispose_mapping(h->virq);
		h->virq = 0;
		return ret;
	}
	writel(h->int_en0 | INT_EN | INT_FRAME_DONE, h->decon + 0x60);
	return 0;
}
#endif
