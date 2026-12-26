// SPDX-License-Identifier: GPL-2.0
/*
 * kxvblank: a real vblank source for simpledrm on native 6.17 (b0s), from DECON0's frame_done interrupt.
 *
 * DECON0 frame_done = GIC SPI 370 (stock DT drmdecon@0x19F00000: frame_start 371, frame_done 370, extra 369).
 * Registers (Samsung 5.10 exynos_p1/cal_pm/regs-decon.h): DECON_INT_EN 0x60 (bit0 INT_EN, bit12 FRAME_START,
 * bit13 FRAME_DONE), DECON_INT_PEND 0x70 (same bits, write 1 to clear). Measured 2026-11-13: 119.98 Hz, period
 * 8.13-8.60 ms (command-mode panel, HW TE trigger, DECON sends every TE even when nothing changed).
 *
 * stage=0  read the registers only
 * stage=1  map + count frame_done (unloadable; restores INT_EN)
 * stage=2  also give simpledrm real vblank: drm_vblank_init + crtc enable/disable_vblank (no-op, the interrupt is
 *          always on) + crtc atomic_flush that arms the page-flip event on the next vblank (or sends it at once when
 *          vblank is unavailable) + atomic_enable/disable -> drm_crtc_vblank_on/off. The interrupt is divided down to
 *          the mode's refresh (120/vrefresh: every 2nd at 60 Hz). Stage 2 pins the module: vblank support cannot be
 *          taken away from a live DRM device. Kill switch = do not load it (reboot).
 * DPU registers are only touched when both DPU power domains read ON (PMU 0x15862084 / 0x15862104), as kxblit.
 * Stats: /sys/module/kxvblank/parameters/stats
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_crtc.h>
#include <drm/drm_atomic.h>
#include <drm/drm_vblank.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include "drm_sysfb_helper.h"	/* from drivers/gpu/drm/sysfb, see modules/build.sh */

#define DECON0_BASE	0x19f00000
#define DECON_INT_EN	0x60
#define DECON_INT_PEND	0x70
#define INT_EN		BIT(0)
#define INT_FRAME_START	BIT(12)
#define INT_FRAME_DONE	BIT(13)
#define PANEL_HZ	120

static int spi = 370;			/* frame_done */
module_param(spi, int, 0444);
static int stage = 1;
module_param(stage, int, 0444);

static void __iomem *kx_decon;
static unsigned int kx_virq;
static u32 kx_orig_en, kx_seen_en, kx_seen_pend;
static u64 n_irq, n_none, other_bits;
static u64 t_first, t_last, dt_min = U64_MAX, dt_max;
static atomic64_t n_done = ATOMIC64_INIT(0);

/* stage 2 */
static struct drm_sysfb_device *kx_sysfb;
static struct drm_crtc *kx_crtc;
static const struct drm_crtc_funcs *kx_orig_cf;
static struct drm_crtc_funcs kx_cf;
static const struct drm_crtc_helper_funcs *kx_orig_ch;
static struct drm_crtc_helper_funcs kx_ch;
static int kx_hooked, kx_div = PANEL_HZ / 60, kx_phase;
static u64 n_vbl, n_armed, n_sent_now, n_on, n_off;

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

static irqreturn_t kx_irq(int irq, void *data)
{
	u32 pend = readl(kx_decon + DECON_INT_PEND);
	u64 now;

	n_irq++;
	if (!(pend & INT_FRAME_DONE)) {
		n_none++;
		if (pend)
			writel(pend, kx_decon + DECON_INT_PEND);
		return pend ? IRQ_HANDLED : IRQ_NONE;
	}
	if (pend & ~INT_FRAME_DONE)
		other_bits |= pend & ~INT_FRAME_DONE;
	writel(pend, kx_decon + DECON_INT_PEND);	/* W1C everything we saw */
	now = ktime_get_ns();
	if (t_last) {
		u64 dt = now - t_last;

		if (dt < dt_min)
			dt_min = dt;
		if (dt > dt_max)
			dt_max = dt;
	} else {
		t_first = now;
	}
	t_last = now;
	atomic64_inc(&n_done);
	if (READ_ONCE(kx_hooked) && ++kx_phase >= READ_ONCE(kx_div)) {
		kx_phase = 0;
		n_vbl++;
		drm_crtc_handle_vblank(kx_crtc);
	}
	return IRQ_HANDLED;
}

/* ---- simpledrm crtc hooks (stage 2) ---- */
static int kx_enable_vblank(struct drm_crtc *crtc) { return 0; }	/* interrupt is always on */
static void kx_disable_vblank(struct drm_crtc *crtc) { }

static void kx_crtc_enable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	if (kx_orig_ch->atomic_enable)
		kx_orig_ch->atomic_enable(crtc, state);
	drm_crtc_vblank_on(crtc);
	n_on++;
}

static void kx_crtc_disable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	if (kx_orig_ch->atomic_disable)
		kx_orig_ch->atomic_disable(crtc, state);
	drm_crtc_vblank_off(crtc);	/* also sends any pending event */
	n_off++;
}

static void kx_crtc_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_device *dev = crtc->dev;
	unsigned long flags;
	int hz;

	if (kx_orig_ch->atomic_flush)
		kx_orig_ch->atomic_flush(crtc, state);
	hz = drm_mode_vrefresh(&cs->mode);
	if (hz > 0)
		WRITE_ONCE(kx_div, max(1, DIV_ROUND_CLOSEST(PANEL_HZ, hz)));
	if (!cs->event)
		return;
	spin_lock_irqsave(&dev->event_lock, flags);
	if (cs->active && drm_crtc_vblank_get(crtc) == 0) {
		drm_crtc_arm_vblank_event(crtc, cs->event);
		n_armed++;
	} else {
		drm_crtc_send_vblank_event(crtc, cs->event);
		n_sent_now++;
	}
	cs->event = NULL;
	spin_unlock_irqrestore(&dev->event_lock, flags);
}

static int kx_hook_simpledrm(void)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct drm_device *dev;
	struct drm_crtc *crtc;
	int ret;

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
	dev = &kx_sysfb->dev;
	if (dev->num_crtcs) {
		pr_err("kxvblank: simpledrm already has vblank (%u crtcs)\n", dev->num_crtcs);
		return -EBUSY;
	}
	drm_for_each_crtc(crtc, dev) {
		kx_crtc = crtc;
		break;
	}
	if (!kx_crtc || !kx_crtc->funcs || !kx_crtc->helper_private)
		return -ENODEV;

	kx_orig_cf = kx_crtc->funcs;
	kx_orig_ch = kx_crtc->helper_private;
	kx_cf = *kx_orig_cf;
	kx_cf.enable_vblank = kx_enable_vblank;
	kx_cf.disable_vblank = kx_disable_vblank;
	kx_ch = *kx_orig_ch;
	kx_ch.atomic_flush = kx_crtc_flush;
	kx_ch.atomic_enable = kx_crtc_enable;
	kx_ch.atomic_disable = kx_crtc_disable;

	/* the flush hook works with or without vblank, so install it first */
	smp_wmb();
	WRITE_ONCE(kx_crtc->helper_private, &kx_ch);
	WRITE_ONCE(kx_crtc->funcs, &kx_cf);
	ret = drm_vblank_init(dev, 1);
	if (ret) {
		pr_err("kxvblank: drm_vblank_init: %d\n", ret);
		return ret;	/* hooks stay; flush then always sends at once */
	}
	if (kx_crtc->state && kx_crtc->state->active) {
		drm_crtc_vblank_on(kx_crtc);
		n_on++;
	}
	if (kx_crtc->state)
		kx_div = max(1, DIV_ROUND_CLOSEST(PANEL_HZ, max(1, drm_mode_vrefresh(&kx_crtc->state->mode))));
	__module_get(THIS_MODULE);	/* pinned: vblank cannot be removed from a live device */
	smp_wmb();
	WRITE_ONCE(kx_hooked, 1);
	pr_info("kxvblank: simpledrm crtc %s has vblank now, div %d (mode %d Hz)\n", kx_crtc->name, kx_div,
		kx_crtc->state ? drm_mode_vrefresh(&kx_crtc->state->mode) : 0);
	return 0;
}

static int kx_stats_get(char *buf, const struct kernel_param *kp)
{
	u64 n = atomic64_read(&n_done), span = t_last - t_first;

	return sysfs_emit(buf,
		"spi=%d virq=%u stage=%d frame_done=%llu irq=%llu none=%llu other_pend=%#llx\n"
		"rate=%llu.%02llu Hz period min=%llu us max=%llu us; INT_EN orig=%#x now=%#x; PEND at load=%#x\n"
		"vblank: hooked=%d div=%d handled=%llu events armed=%llu sent_now=%llu vblank_on=%llu off=%llu count=%llu\n",
		spi, kx_virq, stage, n, n_irq, n_none, other_bits,
		(n > 1 && span) ? (n - 1) * 1000000000ULL / span : 0,
		(n > 1 && span) ? ((n - 1) * 100000000000ULL / span) % 100 : 0,
		dt_min == U64_MAX ? 0 : dt_min / 1000, dt_max / 1000,
		kx_orig_en, kx_decon ? readl(kx_decon + DECON_INT_EN) : 0, kx_seen_pend,
		kx_hooked, kx_div, n_vbl, n_armed, n_sent_now, n_on, n_off,
		kx_hooked ? drm_crtc_vblank_count(kx_crtc) : 0);
}
static const struct kernel_param_ops kx_stats_ops = { .get = kx_stats_get };
module_param_cb(stats, &kx_stats_ops, NULL, 0444);

static int __init kxvblank_init(void)
{
	struct device_node *gic;
	struct irq_fwspec fw = { 0 };
	u32 cells = 3;
	int ret;

	if (!kx_dpu_on()) {
		pr_err("kxvblank: DPU power domains off, not touching DECON\n");
		return -ENODEV;
	}
	kx_decon = ioremap(DECON0_BASE, 0x1000);
	if (!kx_decon)
		return -ENOMEM;
	kx_orig_en = readl(kx_decon + DECON_INT_EN);
	kx_seen_pend = readl(kx_decon + DECON_INT_PEND);
	pr_info("kxvblank: DECON0 INT_EN=%#x INT_PEND=%#x INT_EN_EXTRA=%#x\n",
		kx_orig_en, kx_seen_pend, readl(kx_decon + 0x64));
	if (stage < 1)
		return 0;	/* stage 0: read only */

	gic = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!gic) {
		ret = -ENODEV;
		goto unmap;
	}
	of_property_read_u32(gic, "#interrupt-cells", &cells);
	fw.fwnode = of_fwnode_handle(gic);
	fw.param_count = cells;
	fw.param[0] = 0;			/* GIC_SPI */
	fw.param[1] = spi;
	fw.param[2] = IRQ_TYPE_LEVEL_HIGH;
	kx_virq = irq_create_fwspec_mapping(&fw);
	of_node_put(gic);
	if (!kx_virq) {
		pr_err("kxvblank: no mapping for SPI %d (%u cells)\n", spi, cells);
		ret = -EINVAL;
		goto unmap;
	}
	writel(INT_FRAME_DONE | INT_FRAME_START, kx_decon + DECON_INT_PEND);
	ret = request_irq(kx_virq, kx_irq, 0, "kxvblank-decon0", NULL);
	if (ret) {
		pr_err("kxvblank: request_irq %u: %d\n", kx_virq, ret);
		goto dispose;
	}
	writel(kx_orig_en | INT_EN | INT_FRAME_DONE, kx_decon + DECON_INT_EN);
	kx_seen_en = readl(kx_decon + DECON_INT_EN);
	pr_info("kxvblank: SPI %d -> virq %u (%u cells), INT_EN %#x -> %#x\n", spi, kx_virq, cells, kx_orig_en, kx_seen_en);
	if (stage >= 2) {
		ret = kx_hook_simpledrm();
		if (ret)
			pr_err("kxvblank: simpledrm hook failed (%d), counting only\n", ret);
	}
	return 0;
dispose:
	irq_dispose_mapping(kx_virq);
unmap:
	iounmap(kx_decon);
	return ret;
}

static void __exit kxvblank_exit(void)
{
	/* only reachable when stage 2 did not hook (the hook pins the module) */
	if (kx_virq) {
		if (kx_dpu_on())
			writel(kx_orig_en, kx_decon + DECON_INT_EN);
		free_irq(kx_virq, NULL);
		irq_dispose_mapping(kx_virq);
	}
	if (kx_decon)
		iounmap(kx_decon);
}

module_init(kxvblank_init);
module_exit(kxvblank_exit);
MODULE_LICENSE("GPL");
