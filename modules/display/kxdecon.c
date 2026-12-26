// SPDX-License-Identifier: GPL-2.0
/*
 * kxdecon v0 skeleton (2026-11-15): our own KMS driver for the Exynos 2200 DPU, to replace simpledrm so Android can
 * see more than one hardware plane. STEP 1 of PLAN-kxdecon-M2: compile-checked skeleton, NOT deployed yet.
 *   - DRM device on its own platform device "kxdecon" (later: bound in place of simpledrm, before HWC/SF start)
 *   - one CRTC, fixed mode 1440x3088 @ 120, vblank from a 120 Hz hrtimer for now (later DECON frame_done, spi 370)
 *   - primary plane  = DECON win2 / DPP ch0 (today's zero-copy path)
 *   - overlay plane  = DECON win3 / DPP ch1 (proven by kxm1, job458)
 *   - shmem GEM dumb buffers, pitch aligned to 64 px like kxpitch, PRIME via the shmem helpers
 *   - plane scanout is delegated to hooks (kxdecon_ops) that the hardware module fills in (next step: the sysmmu /
 *     LV2 window + DPP base/stride + window position code moves here from kxdpusmmu 2c and kxm1)
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/hrtimer.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/umh.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane.h>
#include <drm/drm_blend.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>
#include <linux/dma-buf.h>
#include "kxdecon_hw.h"

/* ---------------- SAJC (AMD DCC) primary scanout, 2026-11-17 ----------------
 * Proven by kxsajc7 (ch2/win4): full frame only, SRC 1536x3200 (allocated), IMG 1440x3088, SRC_OFFSET 0,
 * P0 0x40 = key (display/retile DCC plane), P1 0x44 = payload, SAJC_PARAM 0x60 = max compressed block
 * (1 = 128 B for 0x0200000008567b03), RECOVERY 0x70 / DEADLOCK 0x100 = vendor values, SRAMC_L MODE 0x100 + DST_POSITION.
 * sajc=1 (load time) advertises the modifier on the primary plane and accepts imported (amdgpu) dma-bufs carrying it.
 * sajc=0 (default): driver behaves exactly as kxdecon-mifi3. */
static int sajc;
module_param(sajc, int, 0444);
#define KX_DCC_MOD	0x0200000008567b03ULL
#define KX_DCC_SIZE	19832832u	/* 1440x3088 AB24 with this modifier (GBM/zink) */
#define KX_DCC_KEY	19660800u	/* plane 1 = displayable DCC key = payload end +0x12c0000 (user-confirmed 2026-11-18) */
#define SRAMC0_PA	0x1ad50000UL
static uint sajc_key = KX_DCC_KEY, sajc_blk = 2, sajc_dbg = 1;	/* blk 2 proven on live SF content 2026-11-18 */
module_param(sajc_key, uint, 0644);	/* key plane offset in the buffer (p2 display key 0x12d5000, p1 0x12c0000) */
module_param(sajc_blk, uint, 0644);	/* SAJC_PARAM */
module_param(sajc_dbg, uint, 0644);	/* 1 = log the sg layout of the next DCC show */
static uint sajc_sync = 1;
module_param(sajc_sync, uint, 0644);	/* 1 = CPU cache clean of the buffer before each DCC show (amdgpu maps with SKIP_CPU_SYNC) */
static u64 kx_sajc_sync_us;
static void __iomem *kx_sramc0;
static u64 kxt_prep_ns;
struct kxt { u64 n, sum, max; };
static struct kxt kxt_wait, kxt_flush, kxt_show;
static void kxt_add(struct kxt *t, u64 ns) { t->n++; t->sum += ns; if (ns > t->max) t->max = ns; }
static int ctime_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "wait n=%llu avg_us=%llu max_us=%llu | flush n=%llu avg_us=%llu max_us=%llu | show n=%llu avg_us=%llu max_us=%llu\n",
			  kxt_wait.n, kxt_wait.n ? kxt_wait.sum / kxt_wait.n / 1000 : 0, kxt_wait.max / 1000,
			  kxt_flush.n, kxt_flush.n ? kxt_flush.sum / kxt_flush.n / 1000 : 0, kxt_flush.max / 1000,
			  kxt_show.n, kxt_show.n ? kxt_show.sum / kxt_show.n / 1000 : 0, kxt_show.max / 1000);
}
static const struct kernel_param_ops ctime_ops = { .get = ctime_get };
module_param_cb(ctime, &ctime_ops, NULL, 0444);
static int ctime_reset_set(const char *v, const struct kernel_param *kp)
{
	memset(&kxt_wait, 0, sizeof(kxt_wait)); memset(&kxt_flush, 0, sizeof(kxt_flush)); memset(&kxt_show, 0, sizeof(kxt_show));
	return 0;
}
static const struct kernel_param_ops ctime_reset_ops = { .set = ctime_reset_set };
module_param_cb(ctime_reset, &ctime_reset_ops, NULL, 0200);
static u32 kx_lin_save[8];	/* ch0 0x14 0x18 0x1c 0x44 0x60 0x70 0x100, sramc0 0x14 */
static bool kx_sajc_cur;
static u64 kx_sajc_flips, kx_sajc_rej, kx_sajc_maperr;
static const u64 kx_mods_pri[] = { DRM_FORMAT_MOD_LINEAR, KX_DCC_MOD, DRM_FORMAT_MOD_INVALID };

static bool kx_fb_is_dcc(const struct drm_framebuffer *fb)
{
	return fb && fb->modifier == KX_DCC_MOD;
}

static int kx_dcc_fb_ok(const struct drm_framebuffer *fb)
{
	if (fb->width != 1440 || fb->height != 3088 || fb->pitches[0] != 6144 || fb->offsets[0] ||
	    (fb->format->format != DRM_FORMAT_ABGR8888 && fb->format->format != DRM_FORMAT_XBGR8888) ||
	    fb->obj[0]->size < KX_DCC_SIZE)
		return -EINVAL;
	return 0;
}

static int kxh_map_sgt(struct kxh *h, int w, struct sg_table *sgt, size_t size)
{
	u32 *t = h->l2 + w * KXH_WIN_MB * 256;
	unsigned int n = DIV_ROUND_UP(size, PAGE_SIZE), i = 0;
	struct sg_dma_page_iter it;

	if (n > KXH_WIN_MB * 256)
		return -E2BIG;
	if (sajc_dbg) {
		struct scatterlist *sg;
		int k;

		sajc_dbg = 0;
		pr_info("kxdecon: sajc sgt nents %u orig %u\n", sgt->nents, sgt->orig_nents);
		for_each_sgtable_dma_sg(sgt, sg, k) {
			if (k >= 6)
				break;
			pr_info("kxdecon: sajc sg[%d] dma %pad len %u page pa %pa\n", k, &sg_dma_address(sg), sg_dma_len(sg),
				&(phys_addr_t){ sg_page(sg) ? page_to_phys(sg_page(sg)) : 0 });
		}
	}
	for_each_sgtable_dma_page(sgt, &it, 0) {
		if (i >= n)
			break;
		t[i++] = SPAGE(sg_page_iter_dma_address(&it));
	}
	if (i < n)
		return -EINVAL;
	wmb();
	for (i = 0; i < KXH_NSMMU; i++)
		writel(1, h->smmu[i] + SMMU_FLUSH);
	return 0;
}

static void kxh_sajc_save(struct kxh *h)
{
	static const u16 o[7] = { 0x14, 0x18, 0x1c, 0x44, 0x60, 0x70, 0x100 };
	int i;

	for (i = 0; i < 7; i++)
		kx_lin_save[i] = readl(h->dpp0 + o[i]);
	kx_lin_save[7] = kx_sramc0 ? readl(kx_sramc0 + 0x14) : 0;
}

/* ch0 into SAJC mode on window w (shadowed, latched by the next flush) */
static void kxh_primary_sajc(struct kxh *h, int w, u32 fmt)
{
	u32 base = (u32)kxh_win_iova[w];

	writel((readl(h->dpp0 + 0x08) & ~(0x3f << 8)) | (fmt << 8) | BIT(1), h->dpp0 + 0x08);
	writel(readl(h->dpp0 + 0x04) & 0x0faa0000, h->dpp0 + 0x04);
	writel(1536, h->dpp0 + 0x10);
	writel(3200, h->dpp0 + 0x14);
	writel(0, h->dpp0 + 0x18);
	writel((3088 << 16) | 1440, h->dpp0 + 0x1c);
	writel(base + (sajc_key < KX_DCC_SIZE ? sajc_key : KX_DCC_KEY), h->dpp0 + 0x40);
	writel(base, h->dpp0 + 0x44);
	writel(sajc_blk & 3, h->dpp0 + 0x60);
	writel(0x000c3500, h->dpp0 + 0x70);
	writel(0x026e8f01, h->dpp0 + 0x100);
	writel((3087 << 16) | 0, kx_sramc0 + 0x14);
	writel(0x100, kx_sramc0 + 0x10);
	h->cur[0] = w;
	kx_sajc_cur = true;
}

/* ch0 back to the linear configuration (before kxh_primary) */
static void kxh_sajc_off(struct kxh *h)
{
	if (!kx_sajc_cur)
		return;
	writel(readl(h->dpp0 + 0x08) & ~BIT(1), h->dpp0 + 0x08);
	writel(kx_lin_save[0], h->dpp0 + 0x14);
	writel(kx_lin_save[1], h->dpp0 + 0x18);
	writel(kx_lin_save[2], h->dpp0 + 0x1c);
	writel(kx_lin_save[3], h->dpp0 + 0x44);
	writel(kx_lin_save[4], h->dpp0 + 0x60);
	writel(kx_lin_save[5], h->dpp0 + 0x70);
	writel(kx_lin_save[6], h->dpp0 + 0x100);
	writel(0, kx_sramc0 + 0x10);
	writel(kx_lin_save[7], kx_sramc0 + 0x14);
	kx_sajc_cur = false;
}

static int hwen = 1;
module_param(hwen, int, 0444);	/* 0 = skeleton only (no register writes) */
static int fod;
module_param(fod, int, 0644);	/* 1 = frame-on-demand: mask the DECON HW trigger while nothing changes */
#define KX_TRIG_CON	0x30
#define KX_TRIG_MASK	BIT(4)		/* HW_TRIG_MASK_DECON */
static DEFINE_SPINLOCK(kx_fod_lock);
static u64 kx_fod_mask, kx_fod_unmask, kx_fod_synth;
static ktime_t kx_last_fd;

#define KX_W	1440
#define KX_H	3088
#define KX_HZ	120

/* scanout hooks: filled by the hardware part (next step). NULL = plane accepted but not shown (skeleton). */
struct kxdecon_ops {
	int (*show)(int plane, struct drm_plane_state *st);	/* plane 0 = win2/ch0, 1 = win3/ch1 */
	void (*hide)(int plane);
	void (*flush)(void);					/* DECON shadow update + latch wait */
};
struct kxdecon {
	struct drm_device drm;
	struct drm_plane primary, overlay;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct hrtimer vbl;
	ktime_t period;
	struct kxh h;
	bool hw_ok;
};
#define to_kx(d) container_of(d, struct kxdecon, drm)

static const struct kxdecon_ops *hw;
static struct kxdecon *g_kx;

static u32 kx_fmt_code(u32 drm_fmt)
{
	return (drm_fmt == DRM_FORMAT_ABGR8888 || drm_fmt == DRM_FORMAT_XBGR8888) ? 1 : 0;
}

static int kxhw_show(int plane, struct drm_plane_state *ps)
{
	struct kxh *hh = &g_kx->h;
	struct drm_framebuffer *fb = ps->fb;
	struct drm_gem_shmem_object *sh = to_drm_gem_shmem_obj(fb->obj[0]);
	int w;

	if (plane == 0 && sajc && kx_fb_is_dcc(fb)) {
		w = hh->cur[0] == 0 ? 1 : 0;
		if (!sh->sgt || kxh_map_sgt(hh, w, sh->sgt, KX_DCC_SIZE)) {
			kx_sajc_maperr++;
			hh->errs++;
			return -EINVAL;
		}
		if (sajc_sync >= 2) {	/* 2 = every flip (v4 behaviour); 1 = once per buffer, done in prepare_fb */
			u64 t0 = ktime_get_ns();

			dma_sync_sgtable_for_device(g_kx->drm.dev, sh->sgt, DMA_TO_DEVICE);
			kx_sajc_sync_us = (ktime_get_ns() - t0) / 1000;
		}
		kxh_primary_sajc(hh, w, kx_fmt_code(fb->format->format));
		kx_sajc_flips++;
		hh->flips[0]++;
		return 0;
	}
	if (!sh->pages || fb->offsets[0])
		return -EINVAL;
	if (plane == 0) {
		if (sajc)
			kxh_sajc_off(hh);
		w = hh->cur[0] == 0 ? 1 : 0;
		if (kxh_map(hh, w, sh->pages, (size_t)fb->pitches[0] * fb->height)) {
			hh->errs++;
			return -E2BIG;
		}
		kxh_primary(hh, w, fb->pitches[0], kx_fmt_code(fb->format->format));
	} else {
		u32 sx = ps->src.x1 >> 16, sy = ps->src.y1 >> 16;
		u32 sw = drm_rect_width(&ps->src) >> 16, shh = drm_rect_height(&ps->src) >> 16;

		w = hh->cur[1] == 2 ? 3 : 2;
		if (kxh_map(hh, w, sh->pages, (size_t)fb->pitches[0] * fb->height)) {
			hh->errs++;
			return -E2BIG;
		}
		u32 pa = ps->alpha >> 8, fc0, fc1;
		u32 mode = fb->format->has_alpha ? ps->pixel_blend_mode : DRM_MODE_BLEND_PIXEL_NONE;

		if (mode == DRM_MODE_BLEND_PIXEL_NONE && pa == 0xff) {
			fc0 = 0x00ff0100;	/* COPY, as S-Boot's win2 */
			fc1 = 0x01000100;
		} else {
			fc0 = (pa << 16) | (0xd << 8) | 2;	/* USER_DEFINED, ALPHA_MULT = AF x PA0 */
			fc1 = mode == DRM_MODE_BLEND_PREMULTI ? 0x060b060b :	/* PA0, 1 - AF*PA0 */
			      mode == DRM_MODE_BLEND_COVERAGE ? 0x0a0b0a0b :	/* AF*PA0, 1 - AF*PA0 */
								0x06070607;	/* PA0, 1 - PA0 */
		}
		hh->blend = (mode << 8) | pa;
		hh->ovl_x = ps->dst.x1; hh->ovl_y = ps->dst.y1; hh->ovl_w = sw; hh->ovl_h = shh;
		kxh_overlay(hh, w, fb->pitches[0], kx_fmt_code(fb->format->format), sx, sy, sw, shh,
			    ps->dst.x1, ps->dst.y1, fc0, fc1);
	}
	hh->flips[plane]++;
	return 0;
}

static void kxhw_hide(int plane)
{
	if (plane == 0) {
		if (sajc)
			kxh_sajc_off(&g_kx->h);
		kxh_primary(&g_kx->h, -1, 0, 0);
	}
	else
		kxh_overlay_off(&g_kx->h);
}

/* ---------------- self-heal (2026-11-16): a wedged DECON must never leave a frozen screen ---------------- */
#define KX_GLOBAL_CON	0x20
#define KX_GC_RUN	BIT(4)
static int heal = 3;		/* 0 off, 1 clear+retrigger, 2 + instant stop/start (no SRESET), 3 + clean reboot */
module_param(heal, int, 0644);
static unsigned int kx_stuck, kx_stuck_max;
static u64 kx_stuck_t0;
static u64 kx_heal_t1, kx_heal_t2, kx_heal_recover, kx_heal_reboot;
static u32 kx_heal_x74, kx_heal_gc0, kx_heal_gc_off, kx_heal_gc1;
static int kx_heal_last, kx_heal_off_us;
static bool kx_heal_reboot_sent;

static void kx_heal_reboot_fn(struct work_struct *w)
{
	static char *argv[] = { "/system/bin/sh", "-c",
		"echo \"$(date +%s) stuck\" >> /data/kx617/modules/display-kxdecon/heal.log; sync; "
		"setprop sys.powerctl reboot,kxdecon-heal", NULL };
	static char *envp[] = { "PATH=/system/bin:/system/xbin:/vendor/bin", "HOME=/", NULL };
	int r;

	pr_emerg("kxdecon: heal tier3: DECON wedged for %u commits, requesting a clean reboot\n", kx_stuck);
	r = call_usermodehelper(argv[0], argv, envp, UMH_WAIT_PROC);
	pr_emerg("kxdecon: heal tier3: reboot request returned %d\n", r);
}
static DECLARE_WORK(kx_heal_reboot_work, kx_heal_reboot_fn);

static void kx_heal_restart(struct kxh *hh)
{
	unsigned long fl;
	u64 t0;
	u32 t;

	spin_lock_irqsave(&kx_fod_lock, fl);
	t = readl(hh->decon + KX_TRIG_CON);
	writel(t | KX_TRIG_MASK, hh->decon + KX_TRIG_CON);		/* vendor: trigger masked before stop */
	kx_heal_gc0 = readl(hh->decon + KX_GLOBAL_CON);
	writel(kx_heal_gc0 & ~3u, hh->decon + KX_GLOBAL_CON);		/* direct_on_off(0): DECON_EN | DECON_EN_F */
	writel(readl(hh->decon + 0x50) | BIT(31), hh->decon + 0x50);	/* update_req_global */
	spin_unlock_irqrestore(&kx_fod_lock, fl);
	t0 = ktime_get_ns();
	while ((readl(hh->decon + KX_GLOBAL_CON) & KX_GC_RUN) && ktime_get_ns() - t0 < 40 * NSEC_PER_MSEC)
		usleep_range(100, 200);
	kx_heal_gc_off = readl(hh->decon + KX_GLOBAL_CON);
	kx_heal_off_us = (ktime_get_ns() - t0) / 1000;
	writel(readl(hh->decon + 0x74), hh->decon + 0x74);		/* W1C extra (timeout / conflict) */
	writel(readl(hh->decon + 0x70) & ~INT_FRAME_DONE, hh->decon + 0x70);
	spin_lock_irqsave(&kx_fod_lock, fl);
	writel(readl(hh->decon + KX_GLOBAL_CON) | 3u, hh->decon + KX_GLOBAL_CON);
	writel(readl(hh->decon + 0x50) | BIT(31), hh->decon + 0x50);
	t = readl(hh->decon + KX_TRIG_CON);
	writel(t & ~KX_TRIG_MASK, hh->decon + KX_TRIG_CON);
	writel(0x9000FFFF, hh->decon + 0x50);
	spin_unlock_irqrestore(&kx_fod_lock, fl);
	kx_heal_gc1 = readl(hh->decon + KX_GLOBAL_CON);
	kx_heal_t2++;
	pr_warn("kxdecon: heal tier2: GLOBAL_CON %08x -> off %08x (%d us) -> on %08x\n",
		kx_heal_gc0, kx_heal_gc_off, kx_heal_off_us, kx_heal_gc1);
}

static void kx_heal_check(struct kxh *hh)
{
	unsigned long fl;
	u32 t;

	if (!(readl(hh->decon + 0x50) & 0xffff)) {
		if (kx_stuck) {
			kx_heal_recover++;
			pr_warn("kxdecon: heal: display recovered after %u stuck commits (last tier %d)\n",
				kx_stuck, kx_heal_last);
		}
		kx_stuck = 0;
		kx_heal_last = 0;
		return;
	}
	if (!kx_stuck++)
		kx_stuck_t0 = ktime_get_ns();
	if (kx_stuck > kx_stuck_max)
		kx_stuck_max = kx_stuck;
	if (heal <= 0)
		return;
	if (kx_stuck == 4) {
		kx_heal_x74 = readl(hh->decon + 0x74);
		writel(kx_heal_x74, hh->decon + 0x74);
		writel(readl(hh->decon + 0x70) & ~INT_FRAME_DONE, hh->decon + 0x70);
		spin_lock_irqsave(&kx_fod_lock, fl);
		t = readl(hh->decon + KX_TRIG_CON);
		writel(t & ~KX_TRIG_MASK, hh->decon + KX_TRIG_CON);
		writel(0x9000FFFF, hh->decon + 0x50);
		spin_unlock_irqrestore(&kx_fod_lock, fl);
		kx_heal_t1++;
		kx_heal_last = 1;
		pr_warn("kxdecon: heal tier1: 4 stuck commits, INT_PEND_EXTRA %08x cleared, retrigger\n", kx_heal_x74);
	}
	if (heal >= 2 && (kx_stuck == 8 || kx_stuck == 40)) {
		kx_heal_restart(hh);
		kx_heal_last = 2;
	}
	if (heal >= 3 && !kx_heal_reboot_sent && kx_stuck >= 8 &&
	    ktime_get_ns() - kx_stuck_t0 > 6 * NSEC_PER_SEC) {
		kx_heal_reboot_sent = true;
		kx_heal_reboot++;
		schedule_work(&kx_heal_reboot_work);
	}
}

static int healst_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "heal=%d stuck=%u max=%u t1=%llu t2=%llu recovered=%llu reboot=%llu last=%d x74=%08x"
			  " gc=%08x/%08x/%08x off_us=%d\n", heal, kx_stuck, kx_stuck_max, kx_heal_t1, kx_heal_t2,
			  kx_heal_recover, kx_heal_reboot, kx_heal_last, kx_heal_x74, kx_heal_gc0, kx_heal_gc_off,
			  kx_heal_gc1, kx_heal_off_us);
}
static const struct kernel_param_ops healst_ops = { .get = healst_get };
module_param_cb(healst, &healst_ops, NULL, 0444);

static void kxhw_flush(void)
{
	struct kxh *hh = &g_kx->h;
	unsigned long fl;
	u32 t;

	spin_lock_irqsave(&kx_fod_lock, fl);
	t = readl(hh->decon + KX_TRIG_CON);
	if (t & KX_TRIG_MASK) {
		writel(t & ~KX_TRIG_MASK, hh->decon + KX_TRIG_CON);
		kx_fod_unmask++;
	}
	writel(0x9000FFFF, hh->decon + 0x50);
	spin_unlock_irqrestore(&kx_fod_lock, fl);
	kxh_wait_latch(hh);
	kx_heal_check(hh);
}

static const struct kxdecon_ops kx_hw_ops = { .show = kxhw_show, .hide = kxhw_hide, .flush = kxhw_flush };

static irqreturn_t kx_irq(int irq, void *data)
{
	struct kxh *hh = data;
	u32 pend = readl(hh->decon + 0x70);

	if (!pend)
		return IRQ_NONE;
	writel(pend, hh->decon + 0x70);
	if ((pend & INT_FRAME_DONE) && g_kx) {
		kx_last_fd = ktime_get();
		drm_crtc_handle_vblank(&g_kx->crtc);
		if (READ_ONCE(fod)) {
			spin_lock(&kx_fod_lock);
			if (!(readl(hh->decon + 0x50) & 0xffff)) {
				u32 t = readl(hh->decon + KX_TRIG_CON);

				if (!(t & KX_TRIG_MASK)) {
					writel(t | KX_TRIG_MASK, hh->decon + KX_TRIG_CON);
					kx_fod_mask++;
				}
			}
			spin_unlock(&kx_fod_lock);
		}
	}
	return IRQ_HANDLED;
}


static const u32 kx_formats[] = { DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888 };

static const struct drm_display_mode kx_mode = {
	DRM_MODE_INIT(KX_HZ, KX_W, KX_H, 70, 154),	/* 70 x 154 mm panel */
};

/* ---------------- rejection accounting (observability only) ---------------- */
enum { R_IMP, R_SCALE, R_POS, R_CLIP, R_OTHER, R_N };
static const char *const kx_rname[R_N] = { "imported", "scaling", "primary-pos", "clipped", "other" };
static u64 kx_rej[2][R_N];		/* [0] primary, [1] overlay */
static u64 kx_chk_n, kx_chk_fail, kx_chk_ovl, kx_chk_ovl_fail;
struct kx_rejrec { u64 t; u8 pl, why; s16 err; u32 fmt; u16 fw, fh; s32 cx, cy; u32 cw, ch; u32 sx, sy, sw, sh; };
static struct kx_rejrec kx_rlog[16];
static unsigned int kx_rlog_n;
static DEFINE_SPINLOCK(kx_rlog_lock);

static void kx_note_rej(struct drm_plane_state *ps, bool primary, int why, int err)
{
	struct kx_rejrec *r;
	unsigned long fl;

	kx_rej[primary ? 0 : 1][why]++;
	spin_lock_irqsave(&kx_rlog_lock, fl);
	r = &kx_rlog[kx_rlog_n++ % ARRAY_SIZE(kx_rlog)];
	r->t = ktime_get_ns();
	r->pl = primary ? 0 : 1;
	r->why = why;
	r->err = err;
	r->fmt = ps->fb ? ps->fb->format->format : 0;
	r->fw = ps->fb ? ps->fb->width : 0;
	r->fh = ps->fb ? ps->fb->height : 0;
	r->cx = ps->crtc_x; r->cy = ps->crtc_y; r->cw = ps->crtc_w; r->ch = ps->crtc_h;
	r->sx = ps->src_x >> 16; r->sy = ps->src_y >> 16; r->sw = ps->src_w >> 16; r->sh = ps->src_h >> 16;
	spin_unlock_irqrestore(&kx_rlog_lock, fl);
}

static int rej_get(char *buf, const struct kernel_param *kp)
{
	int n = 0, i, k;
	unsigned int cnt = min_t(unsigned int, kx_rlog_n, ARRAY_SIZE(kx_rlog));

	n += sysfs_emit_at(buf, n, "checks=%llu fail=%llu with_ovl=%llu ovl_fail=%llu\n",
			   kx_chk_n, kx_chk_fail, kx_chk_ovl, kx_chk_ovl_fail);
	for (k = 0; k < 2; k++) {
		n += sysfs_emit_at(buf, n, "%s:", k ? "overlay" : "primary");
		for (i = 0; i < R_N; i++)
			n += sysfs_emit_at(buf, n, " %s=%llu", kx_rname[i], kx_rej[k][i]);
		n += sysfs_emit_at(buf, n, "\n");
	}
	for (i = 0; i < cnt; i++) {
		struct kx_rejrec *r = &kx_rlog[(kx_rlog_n - cnt + i) % ARRAY_SIZE(kx_rlog)];

		n += sysfs_emit_at(buf, n, "%llu.%03llu %s %s err=%d fmt=%p4cc fb=%ux%u src=%u,%u %ux%u crtc=%d,%d %ux%u\n",
				   r->t / 1000000000, (r->t / 1000000) % 1000, r->pl ? "ovl" : "pri", kx_rname[r->why],
				   r->err, &r->fmt, r->fw, r->fh, r->sx, r->sy, r->sw, r->sh, r->cx, r->cy, r->cw, r->ch);
	}
	return n;
}
static const struct kernel_param_ops rej_ops = { .get = rej_get };
module_param_cb(rej, &rej_ops, NULL, 0444);

/* ---------------- planes ---------------- */
static int kx_plane_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *cs = ps->crtc ? drm_atomic_get_new_crtc_state(state, ps->crtc) : NULL;
	bool primary = plane->type == DRM_PLANE_TYPE_PRIMARY;

	if (!cs)
		return 0;
	if (ps->fb && kx_fb_is_dcc(ps->fb)) {
		int r;

		if (!sajc || !primary || kx_dcc_fb_ok(ps->fb)) {
			kx_sajc_rej++;
			kx_note_rej(ps, primary, R_OTHER, -EINVAL);
			return -EINVAL;
		}
		r = drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING, false, true);
		if (!r && ps->visible && (ps->src.x1 || ps->src.y1 || drm_rect_width(&ps->src) >> 16 != 1440 ||
					  drm_rect_height(&ps->src) >> 16 != 3088))
			r = -EINVAL;
		if (r) {
			kx_sajc_rej++;
			kx_note_rej(ps, primary, R_POS, r);
		}
		return r;
	}
	if (ps->fb && drm_gem_is_imported(ps->fb->obj[0])) {
		if (g_kx && !primary)
			g_kx->h.ovl_rej++;
		kx_note_rej(ps, primary, R_IMP, -EINVAL);
		return -EINVAL;
	}		/* only our own shmem buffers (pinned in prepare_fb) */
	/* no scaling yet (ch1 can scale later); primary must cover the screen, overlay may be anywhere */
	{
		int r = drm_atomic_helper_check_plane_state(ps, cs, DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING,
							    !primary, true);
		if (r)
			kx_note_rej(ps, primary, r == -ERANGE ? R_SCALE : (primary ? R_POS : R_OTHER), r);
		if (r || !ps->visible || primary)
			return r;
		/* overlay: hardware window must not be clipped by the screen edge (not handled yet) */
		if (ps->crtc_x < 0 || ps->crtc_y < 0 || ps->crtc_x + ps->crtc_w > KX_W || ps->crtc_y + ps->crtc_h > KX_H) {
			if (g_kx)
				g_kx->h.ovl_rej++;
			kx_note_rej(ps, primary, R_CLIP, -EINVAL);
			return -EINVAL;
		}
		return 0;
	}
}

static void kx_plane_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	int idx = plane->type == DRM_PLANE_TYPE_PRIMARY ? 0 : 1;

	if (hw && hw->show && ps->fb && ps->visible) {
		u64 ks = ktime_get_ns();

		hw->show(idx, ps);
		kxt_add(&kxt_show, ktime_get_ns() - ks);
	}
	else if (hw && hw->hide)
		hw->hide(idx);
}

static void kx_plane_disable(struct drm_plane *plane, struct drm_atomic_state *state)
{
	if (hw && hw->hide)
		hw->hide(plane->type == DRM_PLANE_TYPE_PRIMARY ? 0 : 1);
}

static int kx_prepare_fb(struct drm_plane *plane, struct drm_plane_state *ps)
{
	int r;

	if (plane->type == DRM_PLANE_TYPE_PRIMARY)
		WRITE_ONCE(kxt_prep_ns, ktime_get_ns());

	if (!ps->fb)
		return 0;
	r = drm_gem_plane_helper_prepare_fb(plane, ps);
	if (r)
		return r;
	if (drm_gem_is_imported(ps->fb->obj[0])) {
		struct drm_gem_shmem_object *sh = to_drm_gem_shmem_obj(ps->fb->obj[0]);
		struct sg_table *sgt;

		if (!kx_fb_is_dcc(ps->fb))
			return -EINVAL;
		if (sh->sgt)
			return 0;
		sgt = dma_buf_map_attachment_unlocked(ps->fb->obj[0]->import_attach, DMA_BIDIRECTIONAL);
		if (IS_ERR(sgt)) {
			kx_sajc_maperr++;
			return PTR_ERR(sgt);
		}
		sh->sgt = sgt;
		/* the pages may still hold dirty CPU cache lines from the allocator's zeroing: clean them once, so they can
		 * never be written back over GPU data later (the DPU reads DRAM, not the CPU caches) */
		if (sajc_sync) {
			u64 t0 = ktime_get_ns();

			dma_sync_sgtable_for_device(g_kx->drm.dev, sgt, DMA_TO_DEVICE);
			kx_sajc_sync_us = (ktime_get_ns() - t0) / 1000;
		}
		return 0;
	}
	return drm_gem_shmem_pin(to_drm_gem_shmem_obj(ps->fb->obj[0]));
}

static void kx_cleanup_fb(struct drm_plane *plane, struct drm_plane_state *ps)
{
	if (ps->fb && !drm_gem_is_imported(ps->fb->obj[0]))
		drm_gem_shmem_unpin(to_drm_gem_shmem_obj(ps->fb->obj[0]));
}

static const struct drm_plane_helper_funcs kx_plane_hfuncs = {
	.prepare_fb = kx_prepare_fb,
	.cleanup_fb = kx_cleanup_fb,
	.atomic_check = kx_plane_check,
	.atomic_update = kx_plane_update,
	.atomic_disable = kx_plane_disable,
};

static bool kx_fmt_mod_ok(struct drm_plane *plane, u32 format, u64 modifier)
{
	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return true;
	return sajc && modifier == KX_DCC_MOD && plane->type == DRM_PLANE_TYPE_PRIMARY &&
	       (format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_XBGR8888);
}

static const struct drm_plane_funcs kx_plane_funcs = {
	.format_mod_supported = kx_fmt_mod_ok,
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

/* ---------------- crtc + vblank ---------------- */
static enum hrtimer_restart kx_vbl_fn(struct hrtimer *t)
{
	struct kxdecon *kx = container_of(t, struct kxdecon, vbl);

	if (!kx->hw_ok) {
		drm_crtc_handle_vblank(&kx->crtc);
	} else if (ktime_to_ns(ktime_sub(ktime_get(), kx_last_fd)) > ktime_to_ns(kx->period) * 3 / 2) {
		drm_crtc_handle_vblank(&kx->crtc);	/* trigger masked: no frame_done, keep vsync ticking */
		kx_fod_synth++;
	}
	hrtimer_forward_now(t, kx->period);
	return HRTIMER_RESTART;
}

static int kx_enable_vblank(struct drm_crtc *crtc)
{
	struct kxdecon *kx = to_kx(crtc->dev);

	hrtimer_start(&kx->vbl, kx->period, HRTIMER_MODE_REL);
	return 0;
}

static void kx_disable_vblank(struct drm_crtc *crtc)
{
	struct kxdecon *kx = to_kx(crtc->dev);

	hrtimer_try_to_cancel(&kx->vbl);
}

static void kx_mif_on_commit(void);
static void kx_crtc_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct drm_pending_vblank_event *ev = crtc->state->event;

	u64 kt0 = ktime_get_ns(), kp = READ_ONCE(kxt_prep_ns);

	if (kp && kt0 > kp)
		kxt_add(&kxt_wait, kt0 - kp);
	kx_mif_on_commit();	/* MIF back up (synchronous) before this frame latches, if it was lowered for idle */
	if (hw && hw->flush)
		hw->flush();
	kxt_add(&kxt_flush, ktime_get_ns() - kt0);
	if (ev) {
		crtc->state->event = NULL;
		spin_lock_irq(&crtc->dev->event_lock);
		if (drm_crtc_vblank_get(crtc) == 0)
			drm_crtc_arm_vblank_event(crtc, ev);
		else
			drm_crtc_send_vblank_event(crtc, ev);
		spin_unlock_irq(&crtc->dev->event_lock);
	}
}

extern int kxg3d_acpm_req(unsigned int id, unsigned int khz, unsigned int op);
static uint mifboost = 3172000;
module_param(mifboost, uint, 0644);	/* MIF kHz requested at CRTC enable (screen on); 0 = off */
static u64 kx_mifboost_ok, kx_mifboost_fail, kx_mifboost_nosym;
static u64 kx_mifboost_ns;

static void kx_mif_boost(void)
{
	int (*req)(unsigned int, unsigned int, unsigned int);
	u64 t0;
	int r;

	if (!mifboost)
		return;
	req = symbol_get(kxg3d_acpm_req);
	if (!req) {
		kx_mifboost_nosym++;
		return;
	}
	t0 = ktime_get_ns();
	r = req(0, mifboost, 0);	/* ACPM DVFS id 0 = MIF, op 0 = FREQ_REQ: returns after the grant */
	kx_mifboost_ns = ktime_get_ns() - t0;
	symbol_put(kxg3d_acpm_req);
	if (r)
		kx_mifboost_fail++;
	else
		kx_mifboost_ok++;
}

static int mifb_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "mifboost=%u ok=%llu fail=%llu nosym=%llu last_us=%llu\n", mifboost,
			  kx_mifboost_ok, kx_mifboost_fail, kx_mifboost_nosym, kx_mifboost_ns / 1000);
}
static const struct kernel_param_ops mifb_ops = { .get = mifb_get };
module_param_cb(mifb, &mifb_ops, NULL, 0444);

/* ---- MIF idle (display-driven) ---- */
static uint mifidle;			/* kHz while the screen is on but nothing changes; 0 = off */
static uint mifidle_ms = 3000;		/* no commit for this long -> mifidle */
static DEFINE_MUTEX(kx_mif_lock);
static bool kx_mif_low, kx_crtc_on;
static struct delayed_work kx_mifi_work;
static void kx_mifi_arm(void)
{
	if (mifidle && READ_ONCE(kx_crtc_on))
		mod_delayed_work(system_wq, &kx_mifi_work, msecs_to_jiffies(mifidle_ms));
}
static int mifi_param_set(const char *val, const struct kernel_param *kp)
{
	int r = param_set_uint(val, kp);

	if (!r)
		kx_mifi_arm();
	return r;
}
static const struct kernel_param_ops mifi_param_ops = { .set = mifi_param_set, .get = param_get_uint };
module_param_cb(mifidle, &mifi_param_ops, &mifidle, 0644);
module_param_cb(mifidle_ms, &mifi_param_ops, &mifidle_ms, 0644);
static u64 kx_mifi_down, kx_mifi_up, kx_mifi_fail, kx_mifi_up_ns_max;
static u64 kx_mifu_fast, kx_mifu_sync, kx_mifu_fail, kx_mifd_fail, kx_mifu_t0;
static struct work_struct kx_mifu_work;
static void kx_mifi_fn(struct work_struct *w);

static int kx_mif_req(unsigned int khz, unsigned int op)
{
	int (*req)(unsigned int, unsigned int, unsigned int);
	int r;

	req = symbol_get(kxg3d_acpm_req);
	if (!req)
		return -ENODEV;
	r = req(0, khz, op);
	symbol_put(kxg3d_acpm_req);
	return r;
}

static void kx_mifi_fn(struct work_struct *w)
{
	mutex_lock(&kx_mif_lock);
	if (mifidle && kx_crtc_on && !kx_mif_low) {
		if (kx_mif_req(mifidle, 7) == 0) {
			kx_mif_low = true;
			kx_mifi_down++;
		} else {
			kx_mifd_fail++;
			kx_mifi_fail++;
		}
	}
	mutex_unlock(&kx_mif_lock);
}

/* mifi3 (2026-11-17): the raise no longer runs inside the commit. night2 showed one synchronous FREQ_REQ (op 0)
 * hitting the 50 ms reply poll (up_max_us=58819, fail=1) while the commit waited on it. Now the commit only sets a
 * flag and queues kx_mifu_work on the high-priority workqueue; the work sends FREQ_REQ_FAST (op 7, send-only, no
 * reply wait). If the ch12 TX ring is full (-EBUSY) it falls back to op 0. Scanout during the few hundred us before
 * the grant runs at the idle MIF level, which already carried the static screen. Latency = commit -> request sent. */
static void kx_mifu_fn(struct work_struct *w)
{
	u64 dt;
	int r;

	mutex_lock(&kx_mif_lock);
	if (kx_mif_low && kx_crtc_on) {
		unsigned int khz = mifboost ? mifboost : 3172000;

		r = kx_mif_req(khz, 7);
		if (r == 0) {
			kx_mifu_fast++;
		} else if (r == -EBUSY && kx_mif_req(khz, 0) == 0) {
			kx_mifu_sync++;
			r = 0;
		}
		if (r == 0) {
			kx_mifi_up++;
			kx_mif_low = false;
		} else {
			kx_mifu_fail++;
			kx_mifi_fail++;	/* kx_mif_low stays true: the next commit retries */
		}
		dt = ktime_get_ns() - READ_ONCE(kx_mifu_t0);
		if (dt > kx_mifi_up_ns_max)
			kx_mifi_up_ns_max = dt;
	}
	mutex_unlock(&kx_mif_lock);
}

static void kx_mif_on_commit(void)
{
	if (READ_ONCE(kx_mif_low)) {
		if (!work_pending(&kx_mifu_work))
			WRITE_ONCE(kx_mifu_t0, ktime_get_ns());
		queue_work(system_highpri_wq, &kx_mifu_work);
	}
	kx_mifi_arm();
}

static int mifi_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "mifidle=%u ms=%u low=%d down=%llu up=%llu fail=%llu up_max_us=%llu fast=%llu sync=%llu ufail=%llu dfail=%llu\n",
			  mifidle, mifidle_ms, kx_mif_low, kx_mifi_down, kx_mifi_up, kx_mifi_fail, kx_mifi_up_ns_max / 1000,
			  kx_mifu_fast, kx_mifu_sync, kx_mifu_fail, kx_mifd_fail);
}
static const struct kernel_param_ops mifi_ops = { .get = mifi_get };
module_param_cb(mifi, &mifi_ops, NULL, 0444);

static void kx_crtc_enable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	mutex_lock(&kx_mif_lock);
	kx_crtc_on = true;
	kx_mif_low = false;
	mutex_unlock(&kx_mif_lock);
	kx_mif_boost();		/* before vblank/first scanout: the display must not start on a 845 MHz MIF */
	drm_crtc_vblank_on(crtc);
	kx_mifi_arm();
}

static void kx_crtc_disable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	cancel_delayed_work_sync(&kx_mifi_work);
	cancel_work_sync(&kx_mifu_work);
	mutex_lock(&kx_mif_lock);
	kx_crtc_on = false;
	kx_mif_low = false;	/* screen off: kxthermal owns the MIF level now */
	mutex_unlock(&kx_mif_lock);
	drm_crtc_vblank_off(crtc);
}

static enum drm_mode_status kx_crtc_mode_valid(struct drm_crtc *crtc, const struct drm_display_mode *m)
{
	return (m->hdisplay == KX_W && m->vdisplay == KX_H) ? MODE_OK : MODE_BAD;
}

static const struct drm_crtc_helper_funcs kx_crtc_hfuncs = {
	.mode_valid = kx_crtc_mode_valid,
	.atomic_flush = kx_crtc_flush,
	.atomic_enable = kx_crtc_enable,
	.atomic_disable = kx_crtc_disable,
};

static const struct drm_crtc_funcs kx_crtc_funcs = {
	.reset = drm_atomic_helper_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank = kx_enable_vblank,
	.disable_vblank = kx_disable_vblank,
};

/* ---------------- connector ---------------- */
static int kx_get_modes(struct drm_connector *c)
{
	return drm_connector_helper_get_modes_fixed(c, &kx_mode);
}

static int kx_detect(struct drm_connector *c, struct drm_modeset_acquire_ctx *ctx, bool force)
{
	return connector_status_connected;
}

static const struct drm_connector_helper_funcs kx_conn_hfuncs = {
	.get_modes = kx_get_modes,
	.detect_ctx = kx_detect,
};

static const struct drm_connector_funcs kx_conn_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_encoder_funcs kx_enc_funcs = { .destroy = drm_encoder_cleanup };

static int kx_atomic_check(struct drm_device *dev, struct drm_atomic_state *state)
{
	struct drm_plane_state *ps;
	struct drm_plane *pl;
	bool ovl = false;
	int i, ret;

	for_each_new_plane_in_state(state, pl, ps, i)
		if (pl->type != DRM_PLANE_TYPE_PRIMARY && ps->fb)
			ovl = true;
	ret = drm_atomic_helper_check(dev, state);
	kx_chk_n++;
	if (ovl)
		kx_chk_ovl++;
	if (ret) {
		kx_chk_fail++;
		if (ovl)
			kx_chk_ovl_fail++;
	}
	return ret;
}

static const struct drm_mode_config_funcs kx_mc_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = kx_atomic_check,
	.atomic_commit = drm_atomic_helper_commit,
};

/* dumb buffers: exactly the simpledrm stack's rule today - pitch aligned to 256 B (kxpitch, needed by RADV/zink)
 * and >= 64 KB / 16 rows of padding at the end (kxblit dumbpad=16: llvmpipe/zink over-read, TikTok crash fix).
 * Both pitch and size must be set, or drm_gem_shmem_dumb_create() falls back to the minimum pitch. */
static int kx_dumb_create(struct drm_file *f, struct drm_device *d, struct drm_mode_create_dumb *a)
{
	u32 pitch = ALIGN(DIV_ROUND_UP(a->width * a->bpp, 8), 256);
	u64 size = (u64)pitch * a->height, pad = max_t(u64, SZ_64K, (u64)pitch * 16);

	a->pitch = pitch;
	a->size = PAGE_ALIGN(size + pad);
	return drm_gem_shmem_dumb_create(f, d, a);
}

DEFINE_DRM_GEM_FOPS(kx_fops);
static const struct drm_driver kx_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	DRM_GEM_SHMEM_DRIVER_OPS,
	.dumb_create = kx_dumb_create,
	.fops = &kx_fops,
	.name = "simpledrm",	/* userspace (minigbm, drm_hwcomposer) keys on the driver name */
	.desc = "b0s Exynos 2200 DPU (kx617)",
	.major = 0,
	.minor = 1,
};

static int kx_probe(struct platform_device *pdev)
{
	struct kxdecon *kx;
	struct drm_device *drm;
	int ret;

	if (sajc && dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(36)))
		dev_warn(&pdev->dev, "kxdecon: 36-bit DMA mask refused\n");
	kx = devm_drm_dev_alloc(&pdev->dev, &kx_driver, struct kxdecon, drm);
	if (IS_ERR(kx))
		return PTR_ERR(kx);
	drm = &kx->drm;
	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = 1;
	drm->mode_config.min_height = 1;
	drm->mode_config.max_width = 4096;
	drm->mode_config.max_height = 4096;
	drm->mode_config.funcs = &kx_mc_funcs;
	drm->mode_config.preferred_depth = 24;

	ret = drm_universal_plane_init(drm, &kx->primary, 1, &kx_plane_funcs, kx_formats, ARRAY_SIZE(kx_formats),
				       sajc ? kx_mods_pri : NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&kx->primary, &kx_plane_hfuncs);
	ret = drm_universal_plane_init(drm, &kx->overlay, 1, &kx_plane_funcs, kx_formats, ARRAY_SIZE(kx_formats),
				       NULL, DRM_PLANE_TYPE_OVERLAY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&kx->overlay, &kx_plane_hfuncs);
	drm_plane_create_zpos_immutable_property(&kx->primary, 0);
	drm_plane_create_zpos_immutable_property(&kx->overlay, 1);
	drm_plane_create_alpha_property(&kx->overlay);
	drm_plane_create_blend_mode_property(&kx->overlay, BIT(DRM_MODE_BLEND_PIXEL_NONE) |
					     BIT(DRM_MODE_BLEND_PREMULTI) | BIT(DRM_MODE_BLEND_COVERAGE));

	ret = drm_crtc_init_with_planes(drm, &kx->crtc, &kx->primary, NULL, &kx_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&kx->crtc, &kx_crtc_hfuncs);

	ret = drm_encoder_init(drm, &kx->encoder, &kx_enc_funcs, DRM_MODE_ENCODER_DSI, NULL);
	if (ret)
		return ret;
	kx->encoder.possible_crtcs = drm_crtc_mask(&kx->crtc);
	ret = drm_connector_init(drm, &kx->connector, &kx_conn_funcs, DRM_MODE_CONNECTOR_DSI);
	if (ret)
		return ret;
	drm_connector_helper_add(&kx->connector, &kx_conn_hfuncs);
	ret = drm_connector_attach_encoder(&kx->connector, &kx->encoder);
	if (ret)
		return ret;

	g_kx = kx;
	if (hwen) {
		ret = kxh_init(&kx->h);
		if (!ret)
			ret = kxh_irq_setup(&kx->h, kx_irq);
		if (ret) {
			dev_err(&pdev->dev, "kxdecon: hardware init failed (%d) - skeleton mode\n", ret);
			kxh_exit(&kx->h);
		} else {
			kx->hw_ok = true;
			hw = &kx_hw_ops;
			if (sajc) {
				kx_sramc0 = ioremap(SRAMC0_PA, 0x100);
				if (!kx_sramc0)
					sajc = 0;
				else
					kxh_sajc_save(&kx->h);
				pr_info("kxdecon: SAJC primary %s (ch0 0x14 %08x 0x1c %08x 0x60 %08x 0x100 %08x sramc0 0x10 %08x)\n",
					sajc ? "enabled" : "FAILED", kx_lin_save[0], kx_lin_save[2], kx_lin_save[4],
					kx_lin_save[6], kx_sramc0 ? readl(kx_sramc0 + 0x10) : 0);
			}
		}
	}
	kx->period = ns_to_ktime(NSEC_PER_SEC / KX_HZ);
	hrtimer_setup(&kx->vbl, kx_vbl_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);
	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, kx);
	dev_info(&pdev->dev, "kxdecon: KMS device registered (primary win2/ch0 + overlay win3/ch1), hw hooks %s\n",
		 hw ? "set" : "NOT set (skeleton)");
	return 0;
}

static void kx_remove(struct platform_device *pdev)
{
	struct kxdecon *kx = platform_get_drvdata(pdev);

	drm_dev_unplug(&kx->drm);
	drm_atomic_helper_shutdown(&kx->drm);
	hw = NULL;
	if (kx->hw_ok && kx_sramc0)
		kxh_sajc_off(&kx->h);
	if (kx->hw_ok)
		kxh_exit(&kx->h);
	if (kx_sramc0)
		iounmap(kx_sramc0);
	g_kx = NULL;
}

static struct platform_driver kx_pdrv = {
	.probe = kx_probe,
	.remove = kx_remove,
	.driver = { .name = "kxdecon" },
};
static struct platform_device *kx_pdev;

static int stats_get(char *buf, const struct kernel_param *kp)
{
	if (!g_kx)
		return sysfs_emit(buf, "not probed\n");
	return sysfs_emit(buf, "hw=%d flips primary=%llu overlay=%llu cur=%d/%d latch_tmo=%llu errs=%llu vblank=%llu"
			  " ovl_rej=%u blend=0x%x ovl=%ux%u@%u,%u fod=%d mask=%llu unmask=%llu synth=%llu trig=%08x"
			  " sajc=%d cur=%d flips=%llu rej=%llu maperr=%llu sync_us=%llu\n",
			  g_kx->hw_ok, g_kx->h.flips[0], g_kx->h.flips[1], g_kx->h.cur[0], g_kx->h.cur[1],
			  g_kx->h.latch_tmo, g_kx->h.errs, (u64)drm_crtc_vblank_count(&g_kx->crtc),
			  g_kx->h.ovl_rej, g_kx->h.blend, g_kx->h.ovl_w, g_kx->h.ovl_h, g_kx->h.ovl_x, g_kx->h.ovl_y,
			  fod, kx_fod_mask, kx_fod_unmask, kx_fod_synth,
			  g_kx->hw_ok ? readl(g_kx->h.decon + KX_TRIG_CON) : 0,
			  sajc, kx_sajc_cur, kx_sajc_flips, kx_sajc_rej, kx_sajc_maperr, kx_sajc_sync_us);
}
static const struct kernel_param_ops stats_ops = { .get = stats_get };
module_param_cb(stats, &stats_ops, NULL, 0444);

static int __init kxdecon_init(void)
{
	INIT_DELAYED_WORK(&kx_mifi_work, kx_mifi_fn);
	INIT_WORK(&kx_mifu_work, kx_mifu_fn);
	int ret = platform_driver_register(&kx_pdrv);

	if (ret)
		return ret;
	kx_pdev = platform_device_register_simple("kxdecon", -1, NULL, 0);
	if (IS_ERR(kx_pdev)) {
		platform_driver_unregister(&kx_pdrv);
		return PTR_ERR(kx_pdev);
	}
	return 0;
}

static void __exit kxdecon_exit(void)
{
	cancel_delayed_work_sync(&kx_mifi_work);
	cancel_work_sync(&kx_mifu_work);
	cancel_work_sync(&kx_heal_reboot_work);
	platform_device_unregister(kx_pdev);
	platform_driver_unregister(&kx_pdrv);
}
module_init(kxdecon_init);
module_exit(kxdecon_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("hacenbm144");
MODULE_DESCRIPTION("kx617 kxdecon (heal+mifi3+sajc): KMS driver for the Exynos 2200 DPU (primary + overlay plane, opt-in SAJC/DCC primary)");
MODULE_IMPORT_NS("DMA_BUF");
