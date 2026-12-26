// SPDX-License-Identifier: GPL-2.0
/*
 * kxblit: make simpledrm's per-frame CPU copy cheap on native 6.17 (b0s), and measure it.
 *
 * Measured 2026-11-13 with v1 (timing only): every SurfaceFlinger frame is a FULL-screen update (1440x3088,
 * 4.4 Mpx), the copy takes 11.3 ms on average, max 21 ms, and 19% of frames take over 16 ms - the same share as
 * the janky frames gfxinfo reports. Two causes:
 *   1. format conversion: the client target is ABGR8888 (AB24), the simple-framebuffer is ARGB8888, so
 *      drm_fb_blit() swizzles every pixel line by line;
 *   2. one CPU does all of it.
 * Fixes (each a parameter, all undone at unload):
 *   abgr=1  switch the DECON window's DPP read-DMA to ABGR8888 (RDMA_IN_CTRL_0[13:8] = 1, vendor
 *           exynos_drm_format.c: DRM ABGR8888 -> IDMA_IMG_FORMAT_ABGR8888) and tell simpledrm its framebuffer is
 *           ABGR8888 -> drm_fb_blit() becomes a plain per-line memcpy.
 *   par=N   (N=2..8, needs abgr=1) replace the copy by N kernel workers on different CPUs, each copying a band of
 *           lines; the plane update waits for all of them, so frame semantics are unchanged.
 * Register map from kx-b0s-boot.c (the native boot's DPU take-over): DECON 0x19f00000 (+0x50 update request),
 * WIN 0x19f10000, WINCON 0x19f30000 (0x1000 per window: bit0 enable, [7:4] channel), DPP DMA A 0x1ad00000
 * (ch 0-7) / B 0x1af00000 (ch 8-15), 0x1000 per channel, +0x08 RDMA_IN_CTRL_0.
 * DPU registers are only touched when both DPU power domains read ON (PMU 0x15862084 / 0x15862104).
 * Stats: /sys/module/kxblit/parameters/stats ; echo 1 > reset.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/ktime.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/workqueue.h>
#include <linux/completion.h>
#include <linux/cpumask.h>
#include <linux/iosys-map.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_plane.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_atomic.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_mode.h>
#include <linux/kallsyms.h>
#include "drm_sysfb_helper.h"	/* from drivers/gpu/drm/sysfb, see modules/build.sh */

static int abgr;
module_param(abgr, int, 0444);
static int par;
module_param(par, int, 0644);		/* may be changed live: 0/1 = original copy, 2..8 = workers */

static struct drm_sysfb_device *kx_sysfb;
static int dumbpad;
module_param(dumbpad, int, 0444);
static const struct drm_driver *kx_orig_drv;
static struct drm_driver kx_drv;
static u64 pad_n;

static int kx_dumb_create(struct drm_file *file, struct drm_device *dev, struct drm_mode_create_dumb *a)
{
	u32 pitch = ALIGN(DIV_ROUND_UP(a->width * a->bpp, 8), 256);	/* = kxpitch's rule */
	u64 size = (u64)pitch * a->height, pad = max_t(u64, SZ_64K, (u64)pitch * dumbpad);

	a->pitch = pitch;
	a->size = PAGE_ALIGN(size + pad);
	pad_n++;
	return kx_orig_drv->dumb_create(file, dev, a);
}
static struct drm_plane *kx_plane;
static const struct drm_plane_helper_funcs *kx_orig;
static struct drm_plane_helper_funcs kx_funcs;
static const struct drm_format_info *kx_orig_fmt;
static void __iomem *kx_dma_ctrl, *kx_decon;
static u32 kx_orig_inctrl;
static int kx_win = -1, kx_ch = -1;

static u64 up_n, up_ns, up_max, up_px, par_n, imported, full;
static u64 hist[7];	/* <1 <2 <4 <8 <16 <33 >=33 ms */
static u32 last_fmt, last_pitch, last_w, last_h;
static u64 last_mod;

/* ---- parallel copy ---- */
#define KX_MAXW 8
struct kx_job {
	struct work_struct work;
	const u8 *src;
	u8 __iomem *dst;
	unsigned int spitch, dpitch, len, lines;
	struct completion done;
};
static struct kx_job kx_jobs[KX_MAXW];
static struct workqueue_struct *kx_wq;

static void kx_job_fn(struct work_struct *w)
{
	struct kx_job *j = container_of(w, struct kx_job, work);
	const u8 *s = j->src;
	u8 __iomem *d = j->dst;
	unsigned int i;

	for (i = 0; i < j->lines; i++) {
		memcpy_toio(d, s, j->len);
		s += j->spitch;
		d += j->dpitch;
	}
	complete(&j->done);
}

/* full-frame copy with N workers; returns false if the frame is not eligible (caller uses the original path) */
static bool kx_par_copy(struct drm_plane *plane, struct drm_atomic_state *state, int n)
{
	struct drm_plane_state *ps = drm_atomic_get_new_plane_state(state, plane);
	struct drm_shadow_plane_state *sps = to_drm_shadow_plane_state(ps);
	struct drm_framebuffer *fb = ps->fb;
	const struct iosys_map *src = &sps->data[0];
	struct iosys_map dst = kx_sysfb->fb_addr;
	unsigned int h, per, y = 0, cpu, i, len;
	int idx;

	if (!fb || fb->format->format != kx_sysfb->fb_format->format || src->is_iomem || !dst.is_iomem ||
	    fb->width != kx_sysfb->fb_mode.hdisplay || fb->height != kx_sysfb->fb_mode.vdisplay ||
	    ps->dst.x1 || ps->dst.y1 || fb->offsets[0])
		return false;
	if (drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE))
		return true;	/* same as the original: skip the frame */
	if (!drm_dev_enter(plane->dev, &idx)) {
		drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
		return true;
	}
	h = fb->height;
	len = fb->width * 4;
	per = DIV_ROUND_UP(h, n);
	cpu = cpumask_first(cpu_online_mask);
	for (i = 0; i < n; i++) {
		struct kx_job *j = &kx_jobs[i];
		unsigned int lines = min(per, h - y);

		j->src = (const u8 *)src->vaddr + (size_t)y * fb->pitches[0];
		j->dst = (u8 __iomem *)dst.vaddr_iomem + (size_t)y * kx_sysfb->fb_pitch;
		j->spitch = fb->pitches[0];
		j->dpitch = kx_sysfb->fb_pitch;
		j->len = len;
		j->lines = lines;
		reinit_completion(&j->done);
		INIT_WORK(&j->work, kx_job_fn);
		/* spread over the big and mid cores first (cpu 7, 6, 5, 4, ...) */
		cpu = (nr_cpu_ids - 1 - i) % nr_cpu_ids;
		if (!cpu_online(cpu))
			cpu = cpumask_any(cpu_online_mask);
		queue_work_on(cpu, kx_wq, &j->work);
		y += lines;
	}
	for (i = 0; i < n; i++)
		wait_for_completion(&kx_jobs[i].done);
	drm_dev_exit(idx);
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
	par_n++;
	return true;
}

static void kx_hist(u64 ns)
{
	u64 ms = ns / 1000000;
	int i = ms < 1 ? 0 : ms < 2 ? 1 : ms < 4 ? 2 : ms < 8 ? 3 : ms < 16 ? 4 : ms < 33 ? 5 : 6;

	hist[i]++;
}

static void kx_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *ns = drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *os = drm_atomic_get_old_plane_state(state, plane);
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect d;
	u64 px = 0, t0, dt;
	bool isfull = false;
	int n = READ_ONCE(par);

	if (ns && ns->fb) {
		struct drm_framebuffer *fb = ns->fb;

		drm_atomic_helper_damage_iter_init(&iter, os, ns);
		drm_atomic_for_each_plane_damage(&iter, &d)
			px += (u64)drm_rect_width(&d) * drm_rect_height(&d);
		if (fb->obj[0] && drm_gem_is_imported(fb->obj[0]))
			imported++;
		isfull = px >= (u64)fb->width * fb->height;
		if (isfull)
			full++;
		last_fmt = fb->format->format;
		last_pitch = fb->pitches[0];
		last_w = fb->width;
		last_h = fb->height;
		last_mod = fb->modifier;
	}
	t0 = ktime_get_ns();
	if (!(abgr && n >= 2 && n <= KX_MAXW && isfull && kx_par_copy(plane, state, n)))
		kx_orig->atomic_update(plane, state);
	dt = ktime_get_ns() - t0;
	up_n++;
	up_ns += dt;
	up_px += px;
	if (dt > up_max)
		up_max = dt;
	kx_hist(dt);
}

static int kx_stats_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf,
		"update n=%llu avg=%llu us max=%llu us px/frame=%llu full=%llu imported=%llu parallel=%llu (par=%d abgr=%d win%d ch%d)\n"
		"hist ms <1:%llu <2:%llu <4:%llu <8:%llu <16:%llu <33:%llu >=33:%llu\n"
		"last fb %ux%u pitch %u fmt %p4cc mod %#llx; scanout fmt %p4cc in_ctrl %#x; dumbpad %d rows, %llu padded\n",
		up_n, up_n ? up_ns / up_n / 1000 : 0, up_max / 1000, up_n ? up_px / up_n : 0, full, imported,
		par_n, par, abgr, kx_win, kx_ch,
		hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6],
		last_w, last_h, last_pitch, &last_fmt, last_mod,
		kx_sysfb ? &kx_sysfb->fb_format->format : &last_fmt, kx_dma_ctrl ? readl(kx_dma_ctrl) : 0, dumbpad, pad_n);
}
static const struct kernel_param_ops kx_stats_ops = { .get = kx_stats_get };
module_param_cb(stats, &kx_stats_ops, NULL, 0444);

static int kx_reset_set(const char *val, const struct kernel_param *kp)
{
	up_n = up_ns = up_max = up_px = par_n = imported = full = 0;
	memset(hist, 0, sizeof(hist));
	return 0;
}
static const struct kernel_param_ops kx_reset_ops = { .set = kx_reset_set };
module_param_cb(reset, &kx_reset_ops, NULL, 0200);

static bool kx_dpu_on(void)
{
	void __iomem *pmu = ioremap(0x15860000, 0x3000);
	bool on;

	if (!pmu)
		return false;
	on = (readl(pmu + 0x2084) & 1) && (readl(pmu + 0x2104) & 1);
	iounmap(pmu);
	return on;
}

/* find the enabled full-screen window and its DPP channel; map that channel's RDMA_IN_CTRL_0 */
static int kx_dpu_find(void)
{
	void __iomem *wincon = ioremap(0x19f30000, 0x10000), *win = ioremap(0x19f10000, 0x10000);
	u32 want_e = ((3088 - 1) << 16) | (1440 - 1);
	int i;

	if (!wincon || !win)
		goto out;
	for (i = 0; i < 16; i++) {
		u32 con = readl(wincon + i * 0x1000);

		if ((con & 1) && readl(win + i * 0x1000 + 0xC) == 0 && readl(win + i * 0x1000 + 0x10) == want_e) {
			kx_win = i;
			kx_ch = (con >> 4) & 0xF;
			break;
		}
	}
out:
	if (wincon)
		iounmap(wincon);
	if (win)
		iounmap(win);
	if (kx_win < 0)
		return -ENODEV;
	kx_dma_ctrl = ioremap((kx_ch < 8 ? 0x1ad00000 : 0x1af00000) + (kx_ch % 8) * 0x1000 + 0x08, 4);
	kx_decon = ioremap(0x19f00000, 0x1000);
	return kx_dma_ctrl && kx_decon ? 0 : -ENOMEM;
}

static void kx_set_scanout_fmt(u32 idma_fmt)
{
	u32 v = (readl(kx_dma_ctrl) & ~(0x3f << 8)) | (idma_fmt << 8);

	writel(v, kx_dma_ctrl);
	writel(0x9000FFFF, kx_decon + 0x50);	/* shadow update request, as kx-b0s-boot does */
}

static int __init kxblit_init(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct drm_plane *plane;
	int i, ret;

	np = of_find_node_by_path("/chosen/framebuffer@d0000000");
	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -ENODEV;
	kx_sysfb = platform_get_drvdata(pdev);
	put_device(&pdev->dev);
	if (!kx_sysfb || !kx_sysfb->dev.driver || strcmp(kx_sysfb->dev.driver->name, "simpledrm"))
		return -ENODEV;
	drm_for_each_plane(plane, &kx_sysfb->dev) {
		if (plane->type == DRM_PLANE_TYPE_PRIMARY) {
			kx_plane = plane;
			break;
		}
	}
	if (!kx_plane || !kx_plane->helper_private)
		return -ENODEV;
	kx_orig = kx_plane->helper_private;
	if (!kx_orig->atomic_update)
		return -EINVAL;
	kx_orig_fmt = kx_sysfb->fb_format;

	if (abgr) {
		if (kx_orig_fmt->format != DRM_FORMAT_ARGB8888) {
			pr_err("kxblit: scanout format is %p4cc, expected AR24\n", &kx_orig_fmt->format);
			return -EINVAL;
		}
		if (!kx_dpu_on()) {
			pr_err("kxblit: DPU power domains off, not touching DECON\n");
			return -ENODEV;
		}
		ret = kx_dpu_find();
		if (ret) {
			pr_err("kxblit: no full-screen window found (%d)\n", ret);
			goto unmap;
		}
		kx_orig_inctrl = readl(kx_dma_ctrl);
		if ((kx_orig_inctrl >> 8 & 0x3f) != 0) {
			pr_err("kxblit: win%d ch%d IN_CTRL %#x is not ARGB8888\n", kx_win, kx_ch, kx_orig_inctrl);
			ret = -EINVAL;
			goto unmap;
		}
		kx_wq = alloc_workqueue("kxblit", WQ_HIGHPRI, 0);
		if (!kx_wq) {
			ret = -ENOMEM;
			goto unmap;
		}
		for (i = 0; i < KX_MAXW; i++)
			init_completion(&kx_jobs[i].done);
	}

	if (dumbpad > 0) {
		kx_orig_drv = kx_sysfb->dev.driver;
		char sym[KSYM_SYMBOL_LEN];

		sprint_symbol_no_offset(sym, (unsigned long)kx_orig_drv->dumb_create);
		if (!strstr(sym, "drm_gem_shmem_dumb_create") && !strstr(sym, "kxpitch") && !strstr(sym, "kxzc")) {
			pr_err("kxblit: simpledrm dumb_create is %s, not shmem - no padding\n", sym);
			kx_orig_drv = NULL;
		} else {
			kx_drv = *kx_orig_drv;
			kx_drv.dumb_create = kx_dumb_create;
			smp_wmb();
			WRITE_ONCE(kx_sysfb->dev.driver, &kx_drv);
		}
	}
	kx_funcs = *kx_orig;
	kx_funcs.atomic_update = kx_update;
	if (abgr) {
		/* both in one go, between two frames at worst one frame shows swapped colours */
		kx_set_scanout_fmt(1);
		WRITE_ONCE(kx_sysfb->fb_format, drm_format_info(DRM_FORMAT_ABGR8888));
	}
	smp_wmb();
	WRITE_ONCE(kx_plane->helper_private, &kx_funcs);
	pr_info("kxblit: simpledrm plane wrapped; abgr=%d (win%d ch%d IN_CTRL %#x -> %#x) par=%d dumbpad=%d\n",
		abgr, kx_win, kx_ch, kx_orig_inctrl, kx_dma_ctrl ? readl(kx_dma_ctrl) : 0, par, kx_orig_drv ? dumbpad : 0);
	return 0;
unmap:
	if (kx_dma_ctrl)
		iounmap(kx_dma_ctrl);
	if (kx_decon)
		iounmap(kx_decon);
	return ret;
}

static void __exit kxblit_exit(void)
{
	WRITE_ONCE(par, 0);
	if (kx_orig_drv)
		WRITE_ONCE(kx_sysfb->dev.driver, kx_orig_drv);
	if (kx_plane && kx_orig)
		WRITE_ONCE(kx_plane->helper_private, kx_orig);
	msleep(200);	/* let a commit that already fetched our table finish */
	if (abgr && kx_dma_ctrl) {
		WRITE_ONCE(kx_sysfb->fb_format, kx_orig_fmt);
		if (kx_dpu_on())
			kx_set_scanout_fmt(kx_orig_inctrl >> 8 & 0x3f);
	}
	if (kx_wq)
		destroy_workqueue(kx_wq);
	if (kx_dma_ctrl)
		iounmap(kx_dma_ctrl);
	if (kx_decon)
		iounmap(kx_decon);
}

module_init(kxblit_init);
module_exit(kxblit_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("b0s: cheap simpledrm scanout copy (ABGR scanout + parallel memcpy) and its timing");
