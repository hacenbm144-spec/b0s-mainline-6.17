// SPDX-License-Identifier: GPL-2.0
/*
 * kx_abox_smmu.c - minimal private page table for the ABOX SysMMU (v8 @ 0x18D50000) on b0s mainline 6.17.
 * Mainline has no Samsung SysMMU v8 driver built here, so ABOX's iommu_* calls (fixed IOVAs for SRAM/DRAM
 * firmware, IPC, buffers) are routed here (kx617_compat.h macros).
 * Format = exynos-iommu v5+: 36-bit PA, entries are PA >> 4.
 *   LV1 (4096 x 4 B = 16 KB, 1 MB each): section = (pa>>4) | prot<<4 | 2 ; lv2 link = (lv2pa>>4) | 1
 *   LV2 (256 x 4 B = 1 KB, 4 KB each):   small page = (pa>>4) | prot<<2 | 2
 * HW enable as exynos-iommu __sysmmu_enable for v7+: CTRL=BLOCK, CFG, VM PT_BASE (+0x800c, pa>>12),
 * FLUSH_ALL (+0x8010), CTRL_VM (+0x8000) |= VM_ENABLE, CTRL=ENABLE. No fault-stall mode.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <linux/iommu.h>

#define SMMU_PA		0x18D50000
#define REG_CTRL	0x000
#define REG_CFG		0x004
#define REG_VERSION	0x034
#define REG_INT_STATUS	0x060
#define REG_FAULT_VA	0x1000
#define REG_CTRL_VM	0x8000
#define REG_PT_BASE	0x800c
#define REG_FLUSH_ALL	0x8010
#define CTRL_ENABLE	0x5
#define CTRL_BLOCK	0x7
#define CFG_QOS15	(0xf << 7)
#define CFG_FLPDCACHE	(1 << 20)
#define CFG_ACGEN	(1 << 24)
#define CFG_EAP		(1 << 2)

#define LV1_SIZE	(4096 * 4)
#define SECT_SIZE	SZ_1M
#define SPAGE_SIZE	SZ_4K
#define PROT_RW		3

struct kx_lv2 {
	u32 *va;	/* 1 KB table inside a page from lv2_pool */
	phys_addr_t pa;
};

static void __iomem *smmu;
static u32 *lv1;
static phys_addr_t lv1_pa;
static struct kx_lv2 lv2[4096];
static DEFINE_SPINLOCK(kx_smmu_lock);
static struct iommu_domain kx_fake_domain;	/* only its address is used, as a non-NULL token */

static void kx_flush_tlb(void)
{
	if (smmu)
		writel(1, smmu + REG_FLUSH_ALL);
}

/* all tables live in one coherent (uncached) pool, so the non-snooping walker sees every write */
#define POOL_SIZE	(LV1_SIZE + 512 * 1024)	/* LV1 + 512 LV2 tables of 1 KB */
static u8 *pool;
static dma_addr_t pool_pa;
static unsigned int pool_used = LV1_SIZE;

static u32 *kx_lv2_get(unsigned int i, bool alloc)
{
	if (!lv2[i].va && alloc) {
		if (pool_used + 1024 > POOL_SIZE)
			return NULL;
		lv2[i].va = (u32 *)(pool + pool_used);
		lv2[i].pa = pool_pa + pool_used;
		pool_used += 1024;
		lv1[i] = (lv2[i].pa >> 4) | 1;
	}
	return lv2[i].va;
}

static inline void kx_clean(void *va, size_t sz)
{
	wmb();	/* uncached pool: only order the stores */
}

int kx_smmu_map(unsigned long iova, phys_addr_t pa, size_t size)
{
	unsigned long f;
	int ret = 0;

	if (!lv1 || (iova | pa | size) & (SPAGE_SIZE - 1))
		return -EINVAL;
	spin_lock_irqsave(&kx_smmu_lock, f);
	while (size) {
		unsigned int i = iova >> 20;

		if (!(iova & (SECT_SIZE - 1)) && !(pa & (SECT_SIZE - 1)) && size >= SECT_SIZE && !lv2[i].va) {
			lv1[i] = (pa >> 4) | (PROT_RW << 4) | 2;
			kx_clean(&lv1[i], 4);
			iova += SECT_SIZE; pa += SECT_SIZE; size -= SECT_SIZE;
			continue;
		}
		if ((lv1[i] & 3) == 2) {	/* section already there: split not supported */
			ret = -EBUSY;
			break;
		}
		{
			u32 *t = kx_lv2_get(i, true);
			unsigned int j = (iova >> 12) & 0xff;

			if (!t) {
				ret = -ENOMEM;
				break;
			}
			t[j] = (pa >> 4) | (PROT_RW << 2) | 2;
			kx_clean(&t[j], 4);
			kx_clean(&lv1[i], 4);
		}
		iova += SPAGE_SIZE; pa += SPAGE_SIZE; size -= SPAGE_SIZE;
	}
	spin_unlock_irqrestore(&kx_smmu_lock, f);
	kx_flush_tlb();
	return ret;
}

size_t kx_smmu_unmap(unsigned long iova, size_t size)
{
	unsigned long f;
	size_t done = 0;

	if (!lv1)
		return 0;
	spin_lock_irqsave(&kx_smmu_lock, f);
	while (done < size) {
		unsigned int i = iova >> 20;

		if ((lv1[i] & 3) == 2) {
			lv1[i] = 0;
			kx_clean(&lv1[i], 4);
			iova += SECT_SIZE; done += SECT_SIZE;
		} else if (lv2[i].va) {
			unsigned int j = (iova >> 12) & 0xff;

			lv2[i].va[j] = 0;
			kx_clean(&lv2[i].va[j], 4);
			iova += SPAGE_SIZE; done += SPAGE_SIZE;
		} else {
			iova += SPAGE_SIZE; done += SPAGE_SIZE;
		}
	}
	spin_unlock_irqrestore(&kx_smmu_lock, f);
	kx_flush_tlb();
	return done;
}

phys_addr_t kx_smmu_iova_to_phys(unsigned long iova)
{
	unsigned int i = iova >> 20;
	u32 e;

	if (!lv1)
		return 0;
	e = lv1[i];
	if ((e & 3) == 2)
		return ((phys_addr_t)(e & ~0xfffu) << 4) + (iova & (SECT_SIZE - 1));
	if ((e & 3) == 1 && lv2[i].va) {
		e = lv2[i].va[(iova >> 12) & 0xff];
		if (e & 2)
			return ((phys_addr_t)(e & ~0xfu) << 4) + (iova & (SPAGE_SIZE - 1));
	}
	return 0;
}

ssize_t kx_smmu_map_sg(unsigned long iova, struct scatterlist *sg, unsigned int nents)
{
	struct scatterlist *s;
	size_t mapped = 0;
	unsigned int k;
	int r;

	for_each_sg(sg, s, nents, k) {
		r = kx_smmu_map(iova + mapped, sg_phys(s), PAGE_ALIGN(s->length));
		if (r)
			return r;
		mapped += PAGE_ALIGN(s->length);
	}
	return mapped;
}

/* called where ABOX asks for its iommu domain: build the table and switch the SysMMU on */
struct iommu_domain *kx_smmu_domain(struct device *dev)
{
	if (lv1)
		return &kx_fake_domain;
	smmu = ioremap(SMMU_PA, 0x9000);
	/* 16 KB-aligned LV1 at the start of the pool: dma_alloc_coherent gives page-order alignment */
	pool = dma_alloc_coherent(dev, POOL_SIZE, &pool_pa, GFP_KERNEL);
	if (!smmu || !pool)
		return NULL;
	memset(pool, 0, POOL_SIZE);
	lv1 = (u32 *)pool;
	lv1_pa = pool_pa;

	writel(CTRL_BLOCK, smmu + REG_CTRL);
	writel(CFG_QOS15 | CFG_FLPDCACHE | CFG_ACGEN | CFG_EAP, smmu + REG_CFG);
	writel(lv1_pa >> 12, smmu + REG_PT_BASE);
	writel(1, smmu + REG_FLUSH_ALL);
	writel(readl(smmu + REG_CTRL_VM) | 1, smmu + REG_CTRL_VM);
	writel(CTRL_ENABLE, smmu + REG_CTRL);
	dev_info(dev, "kxabox: SysMMU v8 %#x on, LV1 at %pa, CTRL=%#x VM=%#x PT=%#x\n",
		 readl(smmu + REG_VERSION), &lv1_pa, readl(smmu + REG_CTRL),
		 readl(smmu + REG_CTRL_VM), readl(smmu + REG_PT_BASE));
	return &kx_fake_domain;
}

/* re-program after a power-domain cycle (ABOX runtime resume) */
void kx_smmu_resume(void)
{
	if (!smmu || !lv1)
		return;
	writel(CTRL_BLOCK, smmu + REG_CTRL);
	writel(CFG_QOS15 | CFG_FLPDCACHE | CFG_ACGEN | CFG_EAP, smmu + REG_CFG);
	writel(lv1_pa >> 12, smmu + REG_PT_BASE);
	writel(1, smmu + REG_FLUSH_ALL);
	writel(readl(smmu + REG_CTRL_VM) | 1, smmu + REG_CTRL_VM);
	writel(CTRL_ENABLE, smmu + REG_CTRL);
}

u32 kx_smmu_fault(unsigned long *va)
{
	if (!smmu)
		return 0;
	*va = readl(smmu + REG_FAULT_VA);
	return readl(smmu + REG_INT_STATUS);
}
