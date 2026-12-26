// SPDX-License-Identifier: GPL-2.0
/*
 * kx617 (2026-12-10): contiguous dma-buf exporter for the ported MFC driver's internal ("special") buffers.
 * Replaces Android's dma_heap_find("system-uncached") + dma_heap_buffer_alloc(), which mainline 6.17 does
 * not export. Memory: dma_alloc_coherent() on the MFC device (32-bit mask -> below 4 GB, physically
 * contiguous). The MFC sysmmu table is identity for RAM, so the physical address is the device address.
 */
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/iosys-map.h>
#include <linux/module.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>

MODULE_IMPORT_NS("DMA_BUF");

struct kx_chunk { struct page *p; unsigned int order; };

struct kx_mfc_buf {
	struct device *dev;
	void *vaddr;
	dma_addr_t daddr;
	size_t size;
	/* kx617 sgfallback: scattered buffer (coherent alloc failed) */
	bool sg;
	struct sg_table st;		/* DMA-mapped once at alloc */
	struct kx_chunk *ch;
	unsigned int nch;
};

static int kx_attach(struct dma_buf *db, struct dma_buf_attachment *at)
{
	return 0;
}

static struct sg_table *kx_map(struct dma_buf_attachment *at, enum dma_data_direction dir)
{
	struct kx_mfc_buf *b = at->dmabuf->priv;
	struct sg_table *sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);

	if (!sgt)
		return ERR_PTR(-ENOMEM);
	if (b->sg) {	/* kx617 sgfallback */
		struct scatterlist *src, *dst;
		unsigned int i;

		if (sg_alloc_table(sgt, b->st.orig_nents, GFP_KERNEL)) {
			kfree(sgt);
			return ERR_PTR(-ENOMEM);
		}
		dst = sgt->sgl;
		for_each_sgtable_sg(&b->st, src, i) {
			sg_set_page(dst, sg_page(src), src->length, src->offset);
			sg_dma_address(dst) = sg_dma_address(src);
			sg_dma_len(dst) = sg_dma_len(src);
			dst = sg_next(dst);
		}
		return sgt;
	}
	if (sg_alloc_table(sgt, 1, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}
	/* b->vaddr is a remapped (vmalloc-area) coherent mapping: virt_to_page() of it is garbage. Without an
	 * IOMMU on this device the coherent handle is the physical address. */
	sg_set_page(sgt->sgl, phys_to_page(b->daddr), PAGE_ALIGN(b->size), 0);
	/* coherent memory: no cache maintenance; device address = the coherent handle */
	sg_dma_address(sgt->sgl) = b->daddr;
	sg_dma_len(sgt->sgl) = PAGE_ALIGN(b->size);
	return sgt;
}

static void kx_unmap(struct dma_buf_attachment *at, struct sg_table *sgt, enum dma_data_direction dir)
{
	sg_free_table(sgt);
	kfree(sgt);
}

static void kx_release(struct dma_buf *db)
{
	struct kx_mfc_buf *b = db->priv;

	if (b->sg) {	/* kx617 sgfallback */
		unsigned int i;

		vunmap(b->vaddr);
		dma_unmap_sgtable(b->dev, &b->st, DMA_BIDIRECTIONAL, DMA_ATTR_SKIP_CPU_SYNC);
		sg_free_table(&b->st);
		for (i = 0; i < b->nch; i++)
			__free_pages(b->ch[i].p, b->ch[i].order);
		kvfree(b->ch);
		kfree(b);
		return;
	}
	dma_free_coherent(b->dev, PAGE_ALIGN(b->size), b->vaddr, b->daddr);
	kfree(b);
}

static int kx_vmap(struct dma_buf *db, struct iosys_map *map)
{
	struct kx_mfc_buf *b = db->priv;

	iosys_map_set_vaddr(map, b->vaddr);
	return 0;
}

static int kx_mmap(struct dma_buf *db, struct vm_area_struct *vma)
{
	struct kx_mfc_buf *b = db->priv;

	if (b->sg) {	/* kx617 sgfallback */
		unsigned long addr = vma->vm_start;
		unsigned int i;
		int ret;

		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
		for (i = 0; i < b->nch && addr < vma->vm_end; i++) {
			unsigned long len = min_t(unsigned long, PAGE_SIZE << b->ch[i].order, vma->vm_end - addr);

			ret = remap_pfn_range(vma, addr, page_to_pfn(b->ch[i].p), len, vma->vm_page_prot);
			if (ret)
				return ret;
			addr += len;
		}
		return 0;
	}
	return dma_mmap_coherent(b->dev, vma, b->vaddr, b->daddr, PAGE_ALIGN(b->size));
}

static const struct dma_buf_ops kx_ops = {
	.attach = kx_attach,
	.map_dma_buf = kx_map,
	.unmap_dma_buf = kx_unmap,
	.release = kx_release,
	.vmap = kx_vmap,
	.mmap = kx_mmap,
};

/* kx617: mfc_core_qos.c is compiled out (no CONFIG_MFC_USE_BUS_DEVFREQ: no exynos devfreq/BTS on 6.17),
 * but these three are still called from the ISR/NAL-Q/RM paths. No DVFS: the cores run at the boot clock. */
struct mfc_core;
struct mfc_ctx;
struct mfc_core_ctx;
void mfc_core_qos_set_portion(struct mfc_core *core, struct mfc_ctx *ctx) { }
void mfc_core_qos_get_portion(struct mfc_core *core, struct mfc_ctx *ctx) { }
bool mfc_core_qos_mb_calculate(struct mfc_core *core, struct mfc_core_ctx *core_ctx,
		unsigned int processing_cycle, unsigned int frame_type)
{
	return false;
}

/* kx617: S2MPU firmware verification - same HVCs as the vendor drivers/soc/samsung/exynos-s2mpu.c.
 * Subsystem index = position in the 5.10 DT s2mpu "subsystem-names" ("MFC0\0MFC1\0ABOX\0..."). */
#include <linux/arm-smccc.h>
#define KX_HVC_VERIFY_SUBSYSTEM_FW	0xC6000110
#define KX_HVC_REQUEST_FW_STAGE2_AP	0xC6000111
#define KX_HVC_RELEASE_FW_STAGE2_AP	0xC6000112

static int kx_subsys_idx(const char *s)
{
	if (!strcmp(s, "MFC0"))
		return 0;
	if (!strcmp(s, "MFC1"))
		return 1;
	return -1;
}

unsigned long exynos_verify_subsystem_fw(const char *subsystem, unsigned int fw_id, unsigned long fw_base,
					 size_t fw_bin_size, size_t fw_mem_size)
{
	struct arm_smccc_res r;
	int idx = kx_subsys_idx(subsystem);

	if (idx < 0)
		return 1;
	arm_smccc_hvc(KX_HVC_VERIFY_SUBSYSTEM_FW, ((unsigned long)fw_id << 32) | idx, fw_base, fw_bin_size,
		      fw_mem_size, 0, 0, 0, &r);
	pr_info("kxmfc: %s FW[%u] verify (base %#lx bin %#zx mem %#zx) -> %#lx\n", subsystem, fw_id, fw_base,
		fw_bin_size, fw_mem_size, r.a0);
	return r.a0;
}

unsigned long exynos_request_fw_stage2_ap(const char *subsystem)
{
	struct arm_smccc_res r;
	int idx = kx_subsys_idx(subsystem);

	if (idx < 0)
		return 1;
	arm_smccc_hvc(KX_HVC_REQUEST_FW_STAGE2_AP, idx, 0, 0, 0, 0, 0, 0, &r);
	pr_info("kxmfc: %s FW stage-2 AP request -> %#lx\n", subsystem, r.a0);
	return r.a0;
}

void kx_release_fw_s2(const char *subsystem)
{
	struct arm_smccc_res r;
	int idx = kx_subsys_idx(subsystem);

	if (idx < 0)
		return;
	arm_smccc_hvc(KX_HVC_RELEASE_FW_STAGE2_AP, idx, 0, 0, 0, 0, 0, 0, &r);
	pr_info("kxmfc: %s FW stage-2 AP release -> %#lx\n", subsystem, r.a0);
}

/* kx617 sgfallback: scattered, zeroed, cache-clean buffer with a write-combined kernel mapping */
static int kx_alloc_sg(struct kx_mfc_buf *b)
{
	size_t total = PAGE_ALIGN(b->size), left = total;
	unsigned int npages = total >> PAGE_SHIFT, n = 0, order = MAX_PAGE_ORDER, i, j;
	struct page **pages;
	struct scatterlist *sg;
	int ret = -ENOMEM;

	pages = kvmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
	b->ch = kvmalloc_array(npages, sizeof(*b->ch), GFP_KERNEL);
	if (!pages || !b->ch)
		goto err;
	b->nch = 0;
	while (left) {
		struct page *p;
		unsigned int o = order;

		while (o && (PAGE_SIZE << o) > left)
			o--;
		p = alloc_pages(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN | (o ? __GFP_NORETRY : 0), o);
		if (!p) {
			if (!o)
				goto err;
			order = o - 1;
			continue;
		}
		b->ch[b->nch].p = p;
		b->ch[b->nch].order = o;
		b->nch++;
		for (j = 0; j < (1u << o); j++)
			pages[n++] = p + j;
		left -= PAGE_SIZE << o;
	}
	if (sg_alloc_table(&b->st, b->nch, GFP_KERNEL))
		goto err;
	for_each_sgtable_sg(&b->st, sg, i)
		sg_set_page(sg, b->ch[i].p, PAGE_SIZE << b->ch[i].order, 0);
	ret = dma_map_sgtable(b->dev, &b->st, DMA_BIDIRECTIONAL, 0);	/* cleans the zeroed lines */
	if (ret)
		goto err_tab;
	b->vaddr = vmap(pages, npages, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	if (!b->vaddr) {
		ret = -ENOMEM;
		goto err_map;
	}
	kvfree(pages);
	b->sg = true;
	b->daddr = sg_dma_address(b->st.sgl);
	pr_info_ratelimited("kxmfc: %zu-byte buffer scattered over %u chunks (no %zu-byte contiguous block)\n",
			    b->size, b->nch, total);
	return 0;
err_map:
	dma_unmap_sgtable(b->dev, &b->st, DMA_BIDIRECTIONAL, DMA_ATTR_SKIP_CPU_SYNC);
err_tab:
	sg_free_table(&b->st);
err:
	if (b->ch)
		for (i = 0; i < b->nch; i++)
			__free_pages(b->ch[i].p, b->ch[i].order);
	kvfree(b->ch);
	b->ch = NULL;
	b->nch = 0;
	kvfree(pages);
	return ret;
}

struct dma_buf *kx_mfc_dmabuf_alloc(struct device *dev, size_t size)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct kx_mfc_buf *b = kzalloc(sizeof(*b), GFP_KERNEL);
	struct dma_buf *db;

	if (!b)
		return ERR_PTR(-ENOMEM);
	b->dev = dev;
	b->size = size;
	b->vaddr = PAGE_ALIGN(size) <= (PAGE_SIZE << MAX_PAGE_ORDER) ?
		   dma_alloc_coherent(dev, PAGE_ALIGN(size), &b->daddr, GFP_KERNEL | __GFP_NOWARN) : NULL;
	if (!b->vaddr && kx_alloc_sg(b)) {
		dev_err(dev, "kx617: MFC buffer alloc %zu failed\n", size);
		kfree(b);
		return ERR_PTR(-ENOMEM);
	}
	info.ops = &kx_ops;
	info.size = PAGE_ALIGN(size);
	info.flags = O_RDWR;
	info.priv = b;
	db = dma_buf_export(&info);
	if (IS_ERR(db)) {
		if (b->sg) {
			unsigned int i;

			vunmap(b->vaddr);
			dma_unmap_sgtable(dev, &b->st, DMA_BIDIRECTIONAL, DMA_ATTR_SKIP_CPU_SYNC);
			sg_free_table(&b->st);
			for (i = 0; i < b->nch; i++)
				__free_pages(b->ch[i].p, b->ch[i].order);
			kvfree(b->ch);
		} else {
			dma_free_coherent(dev, PAGE_ALIGN(size), b->vaddr, b->daddr);
		}
		kfree(b);
	}
	return db;
}
