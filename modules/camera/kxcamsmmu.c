// SPDX-License-Identifier: GPL-2.0
/*
 * kxcamsmmu (2026-12-04): our own page table for the 14 camera sysmmus (sysmmu v8.2, the IP already driven by
 * kxdpusmmu for the DPU), so the IOMMU-less Pablo ISP port can DMA into physically scattered buffers
 * (minigbm/gbm_mesa preview buffers, "drm" exporter).
 *
 * Table (one, shared by every camera sysmmu, VM0 only):
 *   - LV1 65536 x u32 (36-bit IOVA, 1 MB sections), dma_alloc_coherent (non-cacheable: the walker reads DRAM).
 *   - IDENTITY everywhere: lv1[i] = section(i MB). Every DMA address the port already uses (= physical address,
 *     contiguous kxcontig/kxcontig2/kxcamheap buffers, firmware areas) keeps working once translation is on.
 *   - WINDOW IOVA 0x40000000..0x7fffffff (no RAM there): 1024 LV2 tables (4 KB pages). Scattered dma-bufs are
 *     mapped here page by page; unused window pages point at a scratch page. => no translation fault is possible.
 * Registers: only the set proven safe on v8.2 (CTRL 0x0, CFG 0x4, VERSION 0x34, CTRL_VM0 0x8000, CFG_VM0 0x8004,
 * FLPT_VM0 0x800C, FLUSH 0x8010).  NEVER 0x00C (secure FLPT -> SError) and nothing at the secure bases.
 * A camera block register is touched only while the PMU says its power domain is on (bus hang otherwise).
 *
 * Power: the domains (kxcampd2) lose the sysmmu state at every power-off. kxcampd2 >= 2026-12-04 exports
 * kxcampd_notify; we hook it: on = program translation (if en=1) right after the domain is up, before any
 * consumer runs; off = forget the instance. Older kxcampd2: loads standalone (state/en still work while on).
 *
 * Params:
 *   en=0|1      translation master switch (default 0 = bypass, map requests refused)
 *   state (ro)  per instance: domain, and when powered CTRL CFG VERSION CTRL_VM0 CFG_VM0 FLPT_VM0
 *   stats (ro)  live mappings / pages / failures
 * Exports for fimc-is (fix_kxsmmu): kxcamsmmu_map_sgt(sgt) -> IOVA or 0, kxcamsmmu_unmap_sgt(sgt).
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/genalloc.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/list.h>

#define REG_CTRL	0x0000
#define REG_CFG		0x0004
#define REG_VERSION	0x0034
#define REG_CTRL_VM0	0x8000
#define REG_CFG_VM0	0x8004
#define REG_FLPT_VM0	0x800c
#define REG_FLUSH	0x8010
#define V82		0x80400000u

#define SECT(pa)	((u32)((u64)(pa) >> 4) | 2)
#define L2PTR(pa)	((u32)((u64)(pa) >> 4) | 1)
#define SPAGE(pa)	((u32)((u64)(pa) >> 4) | 2)

dma_addr_t kxcamsmmu_map_sgt(struct sg_table *sgt);
dma_addr_t kxcamsmmu_iova_of(struct sg_table *sgt);
void kxcamsmmu_unmap_sgt(struct sg_table *sgt);

#define WIN_BASE	0x20000000ULL	/* kx617 fix_bigwin2 */
#define WIN_SIZE	0x60000000ULL	/* kx617 fix_bigwin2: 1.5 GB */
#define WIN_MB		(WIN_SIZE >> 20)

#define PMU_BASE	0x15860000UL

struct kpd { const char *name; u32 status_off; };
static const struct kpd pds[] = {
	{ "allcsis", 0x2004 }, { "brp", 0x1904 }, { "cstat", 0x1f84 }, { "mcsc", 0x2784 }, { "yuvp", 0x3104 },
	{ "m2m", 0x2684 },	/* 2026-12-24: was lost when bigwin was built from an older copy -> empty JPEGs */
};

struct inst {
	unsigned long pa;
	int pd;			/* index in pds[] */
	void __iomem *b;
	bool en;		/* translation programmed since the last power-on */
};
static struct inst ins[] = {
	{ 0x17170000, 0 }, { 0x171a0000, 0 }, { 0x171d0000, 0 },		/* CSIS DMA0/2, PDP */
	{ 0x17430000, 1 }, { 0x17530000, 1 }, { 0x17570000, 1 },		/* BYRP, RGBP M0/M1 */
	{ 0x18540000, 2 },							/* CSTAT */
	{ 0x15c70000, 3 }, { 0x15ca0000, 3 }, { 0x15cd0000, 3 }, { 0x15d00000, 3 }, { 0x15d30000, 3 }, /* MCFP/MCSC */
	{ 0x18070000, 4 }, { 0x180a0000, 4 },					/* YUVP */
	{ 0x18a00000, 5 },							/* M2M: JPEG0/1, JSQZ */
};
#define NI ARRAY_SIZE(ins)

static struct platform_device *pdev;
static void __iomem *pmu;
static u32 *lv1, *lv2, *scratch;
static dma_addr_t lv1_pa, lv2_pa, scratch_pa;
static struct gen_pool *pool;
static DEFINE_SPINLOCK(lk);
static int en;
static unsigned long n_map, n_unmap, n_fail, n_pages, n_enable, n_refuse;

/* kx617 fix_shareiova: kreg = one window range (pages), kmap = one sg_table handle onto a kreg */
struct kreg { struct list_head l; unsigned long iova; size_t size, alloc; u64 pa0; u32 nents, hash; int users; };
struct kmap { struct list_head l; struct sg_table *sgt; struct kreg *r; int refs; };
static LIST_HEAD(maps);
static LIST_HEAD(regs);
static unsigned long n_alias, n_peak;

static u32 kx_sg_hash(struct sg_table *sgt)
{
	struct scatterlist *sg;
	unsigned int i;
	u32 h = 2166136261u;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		h = (h ^ (u32)(sg_dma_address(sg) >> 12)) * 16777619u;
		h = (h ^ (u32)(sg_dma_address(sg) >> 44)) * 16777619u;
		h = (h ^ sg_dma_len(sg)) * 16777619u;
	}
	return h;
}

static void (**notify_ptr)(const char *name, int on);

static bool pd_on(int pd)
{
	return readl(pmu + pds[pd].status_off) & 1;
}

/* lk held */
static void inst_enable(struct inst *s)
{
	u32 v = readl(s->b + REG_VERSION);

	if (v != V82) {
		n_refuse++;
		pr_err_ratelimited("kxcamsmmu: %#lx version %08x != v8.2 - left in bypass\n", s->pa, v);
		return;
	}
	writel((u32)(lv1_pa >> 12), s->b + REG_FLPT_VM0);
	writel(1, s->b + REG_FLUSH);
	writel(readl(s->b + REG_CTRL) | 1u, s->b + REG_CTRL);
	writel(readl(s->b + REG_CTRL_VM0) | 1u, s->b + REG_CTRL_VM0);
	s->en = true;
	n_enable++;
}

/* lk held */
static void inst_disable(struct inst *s)
{
	writel(readl(s->b + REG_CTRL_VM0) & ~1u, s->b + REG_CTRL_VM0);
	writel(readl(s->b + REG_CTRL) & ~1u, s->b + REG_CTRL);
	writel(1, s->b + REG_FLUSH);
	s->en = false;
}

/* lk held: invalidate the TLBs of every powered, translating instance */
static void flush_all(void)
{
	int i;

	for (i = 0; i < NI; i++)
		if (ins[i].en && pd_on(ins[i].pd))
			writel(1, ins[i].b + REG_FLUSH);
}

/* called by kxcampd2 right after a domain powered on (on=1) / right before it powers off (on=0) */
static void kx_notify(const char *name, int on)
{
	unsigned long f;
	int i, pd = -1;

	for (i = 0; i < ARRAY_SIZE(pds); i++)
		if (!strcmp(name, pds[i].name))
			pd = i;
	if (pd < 0)
		return;
	spin_lock_irqsave(&lk, f);
	for (i = 0; i < NI; i++) {
		if (ins[i].pd != pd)
			continue;
		if (!on)
			ins[i].en = false;	/* state is lost with the domain */
		else if (en)
			inst_enable(&ins[i]);
	}
	spin_unlock_irqrestore(&lk, f);
	pr_info_ratelimited("kxcamsmmu: %s %s%s\n", name, on ? "on" : "off", on && en ? " -> translation programmed" : "");
}

static bool all_powered_enabled(void)
{
	int i;

	for (i = 0; i < NI; i++)
		if (pd_on(ins[i].pd) && !ins[i].en)
			return false;
	return true;
}

/* kx617 fix_guard: scratch-mapped IOVA gap after each window mapping (swallows plane overruns) */
static unsigned int guard_pct = 50, guard_max_mb = 2;	/* kx617 fix_bigwin */
module_param(guard_pct, uint, 0644);
module_param(guard_max_mb, uint, 0644);
static unsigned long n_guard_pages;

static size_t kx_guard(size_t size)
{
	size_t g = PAGE_ALIGN(size / 100 * guard_pct);

	if (g > (size_t)guard_max_mb << 20)
		g = (size_t)guard_max_mb << 20;
	return g;
}

dma_addr_t kxcamsmmu_map_sgt(struct sg_table *sgt)
{
	struct scatterlist *sg;
	struct kmap *m;
	unsigned long f, iova = 0, a;
	size_t size = 0, m_alloc = 0;
	unsigned int i;

	if (!en || !sgt)
		return 0;
	for_each_sgtable_dma_sg(sgt, sg, i) {
		if ((i && (sg_dma_address(sg) & ~PAGE_MASK)) ||
		    (i + 1 < sgt->nents && ((sg_dma_address(sg) + sg_dma_len(sg)) & ~PAGE_MASK))) {
			pr_err_ratelimited("kxcamsmmu: sg entry %u not page aligned (%pad +%#x)\n", i,
					   &sg_dma_address(sg), sg_dma_len(sg));
			n_fail++;
			return 0;
		}
		size += sg_dma_len(sg);
	}
	if (sgt->nents)
		size += sg_dma_address(sgt->sgl) & ~PAGE_MASK;
	size = PAGE_ALIGN(size);
	if (!size)
		return 0;

	{
		u64 pa0 = sg_dma_address(sgt->sgl);
		u32 hash = kx_sg_hash(sgt);
		struct kreg *r;

		spin_lock_irqsave(&lk, f);
		list_for_each_entry(m, &maps, l)
			if (m->sgt == sgt) {
				m->refs++;
				iova = m->r->iova;
				spin_unlock_irqrestore(&lk, f);
				return iova + (pa0 & ~PAGE_MASK);
			}
		m = kzalloc(sizeof(*m), GFP_ATOMIC);
		if (!m) {
			spin_unlock_irqrestore(&lk, f);
			n_fail++;
			return 0;
		}
		/* kx617 fix_shareiova: same pages already in the window -> share that range */
		list_for_each_entry(r, &regs, l)
			if (r->pa0 == pa0 && r->size == size && r->nents == sgt->nents && r->hash == hash) {
				r->users++;
				m->sgt = sgt;
				m->r = r;
				m->refs = 1;
				list_add(&m->l, &maps);
				n_alias++;
				iova = r->iova;
				spin_unlock_irqrestore(&lk, f);
				return iova + (pa0 & ~PAGE_MASK);
			}
		if (!all_powered_enabled()) {
			kfree(m);
			spin_unlock_irqrestore(&lk, f);
			n_fail++;
			pr_err_ratelimited("kxcamsmmu: a powered camera sysmmu is in bypass - map refused\n");
			return 0;
		}
		r = kzalloc(sizeof(*r), GFP_ATOMIC);
		m_alloc = size + kx_guard(size);
		iova = r ? gen_pool_alloc(pool, m_alloc) : 0;
		if (!iova && r) {	/* window tight: fall back to no guard */
			m_alloc = size;
			iova = gen_pool_alloc(pool, m_alloc);
		}
		if (!iova) {
			kfree(r);
			kfree(m);
			spin_unlock_irqrestore(&lk, f);
			n_fail++;
			pr_err_ratelimited("kxcamsmmu: no IOVA for %zu bytes (live %lu pages, %lu shared)\n",
					   size, n_pages, n_alias);
			return 0;
		}
		a = iova;
		for_each_sgtable_dma_sg(sgt, sg, i) {
			u64 pa = sg_dma_address(sg) & PAGE_MASK;
			u64 end = sg_dma_address(sg) + sg_dma_len(sg);

			for (; pa < end; pa += PAGE_SIZE, a += PAGE_SIZE)
				lv2[(a - WIN_BASE) >> 12] = SPAGE(pa);
		}
		wmb();
		flush_all();
		r->iova = iova;
		r->size = size;
		r->alloc = m_alloc;
		r->pa0 = pa0;
		r->nents = sgt->nents;
		r->hash = hash;
		r->users = 1;
		list_add(&r->l, &regs);
		n_guard_pages += (m_alloc - size) >> 12;
		m->sgt = sgt;
		m->r = r;
		m->refs = 1;
		list_add(&m->l, &maps);
		n_map++;
		n_pages += size >> 12;
		if (n_pages > n_peak)
			n_peak = n_pages;
		spin_unlock_irqrestore(&lk, f);
		return iova + (pa0 & ~PAGE_MASK);
	}
}
EXPORT_SYMBOL_GPL(kxcamsmmu_map_sgt);

/* IOVA of an already mapped sg_table (no reference taken), 0 if not mapped */
dma_addr_t kxcamsmmu_iova_of(struct sg_table *sgt)
{
	struct kmap *m;
	unsigned long f;
	dma_addr_t r = 0;

	spin_lock_irqsave(&lk, f);
	list_for_each_entry(m, &maps, l)
		if (m->sgt == sgt) {
			r = m->r->iova + (sg_dma_address(sgt->sgl) & ~PAGE_MASK);
			break;
		}
	spin_unlock_irqrestore(&lk, f);
	return r;
}
EXPORT_SYMBOL_GPL(kxcamsmmu_iova_of);

void kxcamsmmu_unmap_sgt(struct sg_table *sgt)
{
	struct kmap *m, *t;
	struct kreg *r;
	unsigned long f, a;

	spin_lock_irqsave(&lk, f);
	list_for_each_entry_safe(m, t, &maps, l) {
		if (m->sgt != sgt || --m->refs)
			continue;
		r = m->r;
		list_del(&m->l);
		kfree(m);
		if (--r->users)
			break;
		for (a = r->iova; a < r->iova + r->size; a += PAGE_SIZE)
			lv2[(a - WIN_BASE) >> 12] = SPAGE(scratch_pa);
		wmb();
		flush_all();
		gen_pool_free(pool, r->iova, r->alloc);
		n_guard_pages -= (r->alloc - r->size) >> 12;
		n_pages -= r->size >> 12;
		n_unmap++;
		list_del(&r->l);
		kfree(r);
		break;
	}
	spin_unlock_irqrestore(&lk, f);
}
EXPORT_SYMBOL_GPL(kxcamsmmu_unmap_sgt);

static int en_set(const char *val, const struct kernel_param *kp)
{
	unsigned long f;
	int v, r = kstrtoint(val, 0, &v), i;

	if (r)
		return r;
	spin_lock_irqsave(&lk, f);
	if (!v && !list_empty(&maps)) {
		spin_unlock_irqrestore(&lk, f);
		pr_err("kxcamsmmu: en=0 refused while window mappings are live\n");
		return -EBUSY;
	}
	en = !!v;
	for (i = 0; i < NI; i++) {
		if (!pd_on(ins[i].pd))
			continue;
		if (en && !ins[i].en)
			inst_enable(&ins[i]);
		else if (!en && ins[i].en)
			inst_disable(&ins[i]);
	}
	spin_unlock_irqrestore(&lk, f);
	pr_info("kxcamsmmu: en=%d\n", en);
	return 0;
}
static int en_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", en);
}
static const struct kernel_param_ops en_ops = { .set = en_set, .get = en_get };
module_param_cb(en, &en_ops, NULL, 0644);

static int state_get(char *buf, const struct kernel_param *kp)
{
	unsigned long f;
	int i, n = 0;

	spin_lock_irqsave(&lk, f);
	for (i = 0; i < NI; i++) {
		struct inst *s = &ins[i];

		if (!pd_on(s->pd)) {
			n += sysfs_emit_at(buf, n, "%#lx %-7s off\n", s->pa, pds[s->pd].name);
			continue;
		}
		n += sysfs_emit_at(buf, n, "%#lx %-7s on  ver=%08x", s->pa, pds[s->pd].name, readl(s->b + REG_VERSION));
		if (readl(s->b + REG_VERSION) == V82)
			n += sysfs_emit_at(buf, n, " ctrl=%08x cfg=%08x vm0=%08x cfgvm0=%08x flpt=%08x",
					   readl(s->b + REG_CTRL), readl(s->b + REG_CFG), readl(s->b + REG_CTRL_VM0),
					   readl(s->b + REG_CFG_VM0), readl(s->b + REG_FLPT_VM0));
		n += sysfs_emit_at(buf, n, " ours=%d\n", s->en);
	}
	spin_unlock_irqrestore(&lk, f);
	return n;
}
static const struct kernel_param_ops state_ops = { .get = state_get };
module_param_cb(state, &state_ops, NULL, 0444);

static int stats_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "en=%d hook=%d table=%pad maps=%lu unmaps=%lu live_pages=%lu fails=%lu enables=%lu refused=%lu shared=%lu peak=%lu\n",
			  en, notify_ptr ? 1 : 0, &lv1_pa, n_map, n_unmap, n_pages, n_fail, n_enable, n_refuse, n_alias, n_peak);
}
static const struct kernel_param_ops stats_ops = { .get = stats_get };
module_param_cb(stats, &stats_ops, NULL, 0444);

static void cleanup(void)
{
	int i;

	for (i = 0; i < NI; i++)
		if (ins[i].b)
			iounmap(ins[i].b);
	if (pmu)
		iounmap(pmu);
	if (pool)
		gen_pool_destroy(pool);
	if (lv1)
		dma_free_coherent(&pdev->dev, 65536 * 4, lv1, lv1_pa);
	if (lv2)
		dma_free_coherent(&pdev->dev, WIN_MB * 1024, lv2, lv2_pa);
	if (scratch)
		dma_free_coherent(&pdev->dev, PAGE_SIZE, scratch, scratch_pa);
	if (pdev)
		platform_device_unregister(pdev);
}

static int __init kxcamsmmu_init(void)
{
	unsigned long i;

	pdev = platform_device_register_simple("kxcamsmmu", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		int r = PTR_ERR(pdev);

		pdev = NULL;
		return r;
	}
	if (dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(36)))
		goto fail;
	lv1 = dma_alloc_coherent(&pdev->dev, 65536 * 4, &lv1_pa, GFP_KERNEL);
	lv2 = dma_alloc_coherent(&pdev->dev, WIN_MB * 1024, &lv2_pa, GFP_KERNEL);
	scratch = dma_alloc_coherent(&pdev->dev, PAGE_SIZE, &scratch_pa, GFP_KERNEL);
	if (!lv1 || !lv2 || !scratch || (lv1_pa & 0x3ffff) || (lv2_pa & 0x3ff)) {
		pr_err("kxcamsmmu: table alloc failed or misaligned (lv1 %pad lv2 %pad)\n", &lv1_pa, &lv2_pa);
		goto fail;
	}
	for (i = 0; i < 65536; i++)
		lv1[i] = SECT(i << 20);
	for (i = 0; i < WIN_MB * 256; i++)
		lv2[i] = SPAGE(scratch_pa);
	for (i = 0; i < WIN_MB; i++)
		lv1[(WIN_BASE >> 20) + i] = L2PTR(lv2_pa + i * 1024);
	wmb();

	pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!pool || gen_pool_add(pool, WIN_BASE, WIN_SIZE, -1))
		goto fail;
	pmu = ioremap(PMU_BASE, 0x4000);
	if (!pmu)
		goto fail;
	for (i = 0; i < NI; i++) {
		ins[i].b = ioremap(ins[i].pa, 0x9000);
		if (!ins[i].b)
			goto fail;
	}
	notify_ptr = __symbol_get("kxcampd_notify");
	if (notify_ptr)
		*notify_ptr = kx_notify;
	pr_info("kxcamsmmu: table lv1 %pad (identity 36-bit) + window %#llx..%#llx (lv2 %pad), %zu sysmmus, hook %s, en=%d\n",
		&lv1_pa, WIN_BASE, WIN_BASE + WIN_SIZE - 1, &lv2_pa, NI, notify_ptr ? "installed" : "MISSING (old kxcampd2)", en);
	return 0;
fail:
	cleanup();
	return -ENOMEM;
}

static void __exit kxcamsmmu_exit(void)
{
	unsigned long f;
	int i;

	if (notify_ptr) {
		*notify_ptr = NULL;
		__symbol_put("kxcampd_notify");
	}
	spin_lock_irqsave(&lk, f);
	for (i = 0; i < NI; i++)
		if (ins[i].en && pd_on(ins[i].pd))
			inst_disable(&ins[i]);
	spin_unlock_irqrestore(&lk, f);
	cleanup();
}
module_init(kxcamsmmu_init);
module_exit(kxcamsmmu_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("hacenbm144");
MODULE_DESCRIPTION("kx617: camera sysmmu page table (identity + scattered-buffer window) for the Pablo ISP port");
