// SPDX-License-Identifier: GPL-2.0
/*
 * kx617 kxcontig2: /dev/dma_heap/kxcontig2 = physically contiguous dma-bufs from ZONE_DMA (low 4 GB),
 * of ANY size (2026-12-04).
 *
 * kxcontig (v1) uses one alloc_pages() block per buffer, so it stops at MAX_PAGE_ORDER (4 MB).
 * The Samsung camera HAL, running on the IOMMU-less Pablo ISP, wants e.g. 20 x 15.4 MB BAYER buffers;
 * the CMA pool on this kernel is only 32 MB.  For buffers above 4 MB this heap uses
 * alloc_contig_pages() -- the CMA mechanism without a pre-reserved pool: it finds a free/movable
 * range in ZONE_DMA and migrates pages out of the way.  <= 4 MB: alloc_pages() exactly like v1.
 *
 * alloc_contig_pages_noprof / free_contig_range / dma_heap_add are not exported on 6.17: their
 * addresses come from /proc/kallsyms as module params, like kxcontig and fimc-is.
 */
#include <linux/module.h>
#include <linux/genalloc.h>	/* kx617 fix_contigsub */
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-mapping.h>
#include <linux/highmem.h>
#include <linux/iosys-map.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/spinlock.h>
#include <linux/string.h>

MODULE_IMPORT_NS("DMA_BUF");

static unsigned long kx_sym_dma_heap_add, kx_sym_alloc_contig, kx_sym_free_contig;
module_param(kx_sym_dma_heap_add, ulong, 0444);
module_param(kx_sym_alloc_contig, ulong, 0444);
module_param(kx_sym_free_contig, ulong, 0444);
static unsigned int max_mb = 64;	/* refuse single buffers above this */
module_param(max_mb, uint, 0644);
/*
 * v2 pool (2026-12-04): a boot CMA big enough for the camera cannot exist on this phone (largest
 * free RAM run below 4 GB is ~493 MB, the HAL wants ~300 MB of 15 MB buffers on top of the UI), and
 * alloc_contig_pages() at camera-open time loses to fragmentation.  So at load time -- run it early,
 * while memory is unfragmented -- grab pool_mb worth of 16 MB contiguous chunks and serve every
 * buffer > 4 MB and <= 16 MB from them.  Bigger ones still go to alloc_contig_pages().
 */
#define KX_CHUNK_ORDER_PAGES	(16u << (20 - PAGE_SHIFT))	/* 16 MB in pages */
static unsigned int pool_mb = 0;
module_param(pool_mb, uint, 0444);
static struct page **kx_pool;		/* chunk start pages */
static unsigned long *kx_pool_busy;	/* bitmap */
static unsigned int kx_pool_n;
static DEFINE_SPINLOCK(kx_pool_lock);

static struct page *kx_pool_get(void)
{
	unsigned int i;
	struct page *p = NULL;

	spin_lock(&kx_pool_lock);
	i = kx_pool ? find_first_zero_bit(kx_pool_busy, kx_pool_n) : 0;
	if (kx_pool && i < kx_pool_n) {
		set_bit(i, kx_pool_busy);
		p = kx_pool[i];
	}
	spin_unlock(&kx_pool_lock);
	return p;
}

static bool kx_pool_put(struct page *p)
{
	unsigned int i;
	bool ok = false;

	spin_lock(&kx_pool_lock);
	for (i = 0; i < kx_pool_n; i++)
		if (kx_pool[i] == p) {
			clear_bit(i, kx_pool_busy);
			ok = true;
			break;
		}
	spin_unlock(&kx_pool_lock);
	return ok;
}

/* kx617 fix_contigsub: small-buffer sub-allocator over pool chunks */
static struct gen_pool *kx_sub;
static DEFINE_MUTEX(kx_sub_lock);
static unsigned int kx_sub_chunks;

static struct page *kx_sub_alloc(size_t size, unsigned int order)
{
	struct genpool_data_align al = { .align = PAGE_SIZE << order };
	unsigned long va;
	struct page *chunk;

	if (!kx_sub)
		return NULL;
	mutex_lock(&kx_sub_lock);
	va = gen_pool_alloc_algo(kx_sub, size, gen_pool_first_fit_align, &al);
	if (!va && (chunk = kx_pool_get())) {
		if (gen_pool_add_virt(kx_sub, (unsigned long)page_address(chunk), page_to_phys(chunk),
				      (size_t)KX_CHUNK_ORDER_PAGES << PAGE_SHIFT, -1)) {
			kx_pool_put(chunk);
		} else {
			kx_sub_chunks++;
			pr_info("kxcontig2 fix_contigsub: ZONE_DMA fragmented, pool chunk %u -> small-buffer pool (pfn 0x%lx)\n",
				kx_sub_chunks, page_to_pfn(chunk));
			va = gen_pool_alloc_algo(kx_sub, size, gen_pool_first_fit_align, &al);
		}
	}
	mutex_unlock(&kx_sub_lock);
	if (!va)
		return NULL;
	memset((void *)va, 0, size);
	return virt_to_page((void *)va);
}

typedef struct dma_heap *(*kx_heap_add_t)(const struct dma_heap_export_info *);
typedef struct page *(*kx_alloc_contig_t)(unsigned long nr_pages, gfp_t gfp, int nid, nodemask_t *nodemask);
typedef void (*kx_free_contig_t)(unsigned long pfn, unsigned long nr_pages);

static atomic_long_t kx_big_bytes = ATOMIC_LONG_INIT(0);

struct kx_buf {
	struct page *pages;
	size_t size;
	unsigned int order;	/* alloc_pages order, or 0 when big */
	unsigned long nr;	/* > 0: alloc_contig_pages() range of nr pages */
	bool pooled;		/* a 16 MB pool chunk */
	bool sub;		/* kx617 fix_contigsub: carved from a pool chunk */
	struct mutex lock;
	struct list_head attachments;
};

struct kx_att {
	struct device *dev;
	struct sg_table table;
	struct list_head list;
	bool mapped;
};

static int kx_attach(struct dma_buf *dmabuf, struct dma_buf_attachment *att)
{
	struct kx_buf *buf = dmabuf->priv;
	struct kx_att *a = kzalloc(sizeof(*a), GFP_KERNEL);

	if (!a)
		return -ENOMEM;
	if (sg_alloc_table(&a->table, 1, GFP_KERNEL)) {
		kfree(a);
		return -ENOMEM;
	}
	sg_set_page(a->table.sgl, buf->pages, buf->size, 0);
	a->dev = att->dev;
	INIT_LIST_HEAD(&a->list);
	att->priv = a;
	mutex_lock(&buf->lock);
	list_add(&a->list, &buf->attachments);
	mutex_unlock(&buf->lock);
	return 0;
}

static void kx_detach(struct dma_buf *dmabuf, struct dma_buf_attachment *att)
{
	struct kx_buf *buf = dmabuf->priv;
	struct kx_att *a = att->priv;

	mutex_lock(&buf->lock);
	list_del(&a->list);
	mutex_unlock(&buf->lock);
	sg_free_table(&a->table);
	kfree(a);
}

static struct sg_table *kx_map(struct dma_buf_attachment *att, enum dma_data_direction dir)
{
	struct kx_att *a = att->priv;
	int ret = dma_map_sgtable(att->dev, &a->table, dir, 0);

	if (ret)
		return ERR_PTR(ret);
	a->mapped = true;
	return &a->table;
}

static void kx_unmap(struct dma_buf_attachment *att, struct sg_table *t, enum dma_data_direction dir)
{
	struct kx_att *a = att->priv;

	a->mapped = false;
	dma_unmap_sgtable(att->dev, t, dir, 0);
}

static int kx_begin_cpu(struct dma_buf *dmabuf, enum dma_data_direction dir)
{
	struct kx_buf *buf = dmabuf->priv;
	struct kx_att *a;

	mutex_lock(&buf->lock);
	list_for_each_entry(a, &buf->attachments, list)
		if (a->mapped)
			dma_sync_sgtable_for_cpu(a->dev, &a->table, dir);
	mutex_unlock(&buf->lock);
	return 0;
}

static int kx_end_cpu(struct dma_buf *dmabuf, enum dma_data_direction dir)
{
	struct kx_buf *buf = dmabuf->priv;
	struct kx_att *a;

	mutex_lock(&buf->lock);
	list_for_each_entry(a, &buf->attachments, list)
		if (a->mapped)
			dma_sync_sgtable_for_device(a->dev, &a->table, dir);
	mutex_unlock(&buf->lock);
	return 0;
}

static int kx_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct kx_buf *buf = dmabuf->priv;
	unsigned long sz = vma->vm_end - vma->vm_start;

	if ((vma->vm_pgoff << PAGE_SHIFT) + sz > buf->size)
		return -EINVAL;
	return remap_pfn_range(vma, vma->vm_start, page_to_pfn(buf->pages) + vma->vm_pgoff, sz, vma->vm_page_prot);
}

static int kx_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct kx_buf *buf = dmabuf->priv;

	iosys_map_set_vaddr(map, page_address(buf->pages));	/* low memory: always in the linear map */
	return 0;
}

static void kx_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
}

static void kx_release(struct dma_buf *dmabuf)
{
	struct kx_buf *buf = dmabuf->priv;

	if (buf->sub) {
		gen_pool_free(kx_sub, (unsigned long)page_address(buf->pages), buf->size);
	} else if (buf->pooled) {
		kx_pool_put(buf->pages);
	} else if (buf->nr) {
		((kx_free_contig_t)kx_sym_free_contig)(page_to_pfn(buf->pages), buf->nr);
		atomic_long_sub(buf->size, &kx_big_bytes);
	} else {
		__free_pages(buf->pages, buf->order);
	}
	kfree(buf);
}

static const struct dma_buf_ops kx_ops = {
	.attach = kx_attach,
	.detach = kx_detach,
	.map_dma_buf = kx_map,
	.unmap_dma_buf = kx_unmap,
	.begin_cpu_access = kx_begin_cpu,
	.end_cpu_access = kx_end_cpu,
	.mmap = kx_mmap,
	.vmap = kx_vmap,
	.vunmap = kx_vunmap,
	.release = kx_release,
};

static struct dma_buf *kx_allocate(struct dma_heap *heap, unsigned long len, u32 fd_flags, u64 heap_flags)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp);
	struct kx_buf *buf;
	struct dma_buf *db;
	size_t size = PAGE_ALIGN(len);
	unsigned int order = get_order(size);

	if (!size || size > (size_t)max_mb << 20)
		return ERR_PTR(-EINVAL);
	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	if (order <= MAX_PAGE_ORDER) {
		buf->pages = alloc_pages(GFP_DMA | __GFP_ZERO | __GFP_NOWARN | __GFP_RETRY_MAYFAIL, order);
		buf->order = order;
		if (!buf->pages) {	/* kx617 fix_contigsub */
			buf->pages = kx_sub_alloc(size, order);
			buf->sub = buf->pages != NULL;
		}
	} else if ((size >> PAGE_SHIFT) <= KX_CHUNK_ORDER_PAGES && (buf->pages = kx_pool_get())) {
		buf->pooled = true;
		memset(page_address(buf->pages), 0, size);	/* linear-mapped low memory */
	} else {
		buf->nr = size >> PAGE_SHIFT;
		buf->pages = ((kx_alloc_contig_t)kx_sym_alloc_contig)(buf->nr,
				GFP_KERNEL | GFP_DMA | __GFP_ZERO | __GFP_NOWARN | __GFP_RETRY_MAYFAIL,
				numa_node_id(), NULL);
		if (!buf->pages && (size >> PAGE_SHIFT) <= KX_CHUNK_ORDER_PAGES) {	/* kx617 fix_contighigh */
			buf->pages = ((kx_alloc_contig_t)kx_sym_alloc_contig)(buf->nr,
					GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN | __GFP_RETRY_MAYFAIL,
					numa_node_id(), NULL);
			if (buf->pages)
				pr_info_ratelimited("kxcontig2 fix_contighigh: %zu KiB above low memory at pfn 0x%lx\n",
						    size >> 10, page_to_pfn(buf->pages));
		}
		if (buf->pages) {
			long tot = atomic_long_add_return(size, &kx_big_bytes);

			pr_info_ratelimited("kxcontig2: %zu KiB contiguous at pfn 0x%lx (big total %ld MiB)\n",
					    size >> 10, page_to_pfn(buf->pages), tot >> 20);
		} else {
			pr_warn_ratelimited("kxcontig2: %zu KiB contiguous FAILED (big total %ld MiB)\n",
					    size >> 10, atomic_long_read(&kx_big_bytes) >> 20);
		}
	}
	if (!buf->pages) {
		kfree(buf);
		return ERR_PTR(-ENOMEM);
	}
	buf->size = size;
	mutex_init(&buf->lock);
	INIT_LIST_HEAD(&buf->attachments);
	exp.exp_name = "kxcontig2";
	exp.ops = &kx_ops;
	exp.size = size;
	exp.flags = fd_flags;
	exp.priv = buf;
	db = dma_buf_export(&exp);
	if (IS_ERR(db)) {
		if (buf->sub) {
			gen_pool_free(kx_sub, (unsigned long)page_address(buf->pages), size);
		} else if (buf->pooled) {
			kx_pool_put(buf->pages);
		} else if (buf->nr) {
			((kx_free_contig_t)kx_sym_free_contig)(page_to_pfn(buf->pages), buf->nr);
			atomic_long_sub(size, &kx_big_bytes);
		} else {
			__free_pages(buf->pages, buf->order);
		}
		kfree(buf);
	}
	return db;
}

static const struct dma_heap_ops kx_heap_ops = { .allocate = kx_allocate };

static int __init kxcontig2_init(void)
{
	struct dma_heap_export_info info = { .name = "kxcontig2", .ops = &kx_heap_ops };
	struct dma_heap *h;

	if (!kx_sym_dma_heap_add || !kx_sym_alloc_contig || !kx_sym_free_contig)
		return -EINVAL;
	if (pool_mb) {
		unsigned int want = pool_mb / 16, i;

		kx_pool = kcalloc(want, sizeof(*kx_pool), GFP_KERNEL);
		kx_pool_busy = bitmap_zalloc(want, GFP_KERNEL);
		for (i = 0; kx_pool && kx_pool_busy && i < want; i++) {
			struct page *p = ((kx_alloc_contig_t)kx_sym_alloc_contig)(KX_CHUNK_ORDER_PAGES,
					GFP_KERNEL | GFP_DMA | __GFP_NOWARN | __GFP_RETRY_MAYFAIL, numa_node_id(), NULL);
			if (!p)
				break;
			kx_pool[kx_pool_n++] = p;
		}
		pr_info("kxcontig2: pool %u x 16 MB = %u MB (asked %u MB), first pfn 0x%lx\n",
			kx_pool_n, kx_pool_n * 16, pool_mb, kx_pool_n ? page_to_pfn(kx_pool[0]) : 0);
	}
	if (kx_pool_n) {
		kx_sub = gen_pool_create(PAGE_SHIFT, -1);	/* kx617 fix_contigsub */
		if (!kx_sub)
			pr_warn("kxcontig2: no small-buffer sub-pool\n");
	}
	h = ((kx_heap_add_t)kx_sym_dma_heap_add)(&info);
	if (IS_ERR(h))
		return PTR_ERR(h);
	pr_info("kxcontig2: /dev/dma_heap/kxcontig2 ready (<= order %d: alloc_pages; above: alloc_contig_pages, max %u MB)\n",
		MAX_PAGE_ORDER, max_mb);
	return 0;
}
module_init(kxcontig2_init);
/* dma-heaps cannot be removed: no module_exit, the module stays loaded */
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kx617: contiguous low-memory dma-buf heap of any size (alloc_contig_pages) for the IOMMU-less Pablo ISP");
