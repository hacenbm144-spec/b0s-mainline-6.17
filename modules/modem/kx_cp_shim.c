// SPDX-License-Identifier: GPL-2.0
/*
 * kx_cp_shim.c - vendor SoC APIs that cpif needs, re-implemented for mainline 6.17 on b0s (s5e9925).
 *  - exynos_pmu_read/write/update: plain MMIO on PMU_ALIVE 0x15860000 (the vendor exynos-pmu-if did the same)
 *  - cal_cp_*: the s5e9925 pmucal_cp sequences (cal-if/s5e9925/pmucal/pmucal_cp_s5e9925.h), all plain MMIO on
 *    this SoC (the SMC CP_CTRL path in pmucal_cp.c is never used for s5e9925 - EL3 answers 0x23 to it anyway)
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/spinlock.h>
#include <soc/samsung/exynos-pmu-if.h>
#include <soc/samsung/cal-if.h>

#define KX_PMU_BASE	0x15860000
#define KX_PMU_SIZE	0x10000
static void __iomem *kx_pmu;
static DEFINE_SPINLOCK(kx_pmu_lock);

static void __iomem *pmu(void)
{
	if (!kx_pmu)
		kx_pmu = ioremap(KX_PMU_BASE, KX_PMU_SIZE);
	return kx_pmu;
}

int exynos_pmu_read(unsigned int offset, unsigned int *val)
{
	if (!pmu() || offset >= KX_PMU_SIZE)
		return -EINVAL;
	*val = readl(pmu() + offset);
	return 0;
}

int exynos_pmu_write(unsigned int offset, unsigned int val)
{
	if (!pmu() || offset >= KX_PMU_SIZE)
		return -EINVAL;
	writel(val, pmu() + offset);
	return 0;
}

int exynos_pmu_update(unsigned int offset, unsigned int mask, unsigned int val)
{
	unsigned long f;
	u32 r;

	if (!pmu() || offset >= KX_PMU_SIZE)
		return -EINVAL;
	spin_lock_irqsave(&kx_pmu_lock, f);
	r = readl(pmu() + offset);
	writel((r & ~mask) | (val & mask), pmu() + offset);
	spin_unlock_irqrestore(&kx_pmu_lock, f);
	return 0;
}

int exynos_check_cp_status(void)
{
	return cal_cp_status();
}

/* --- s5e9925 CP sequences --- */
#define CP_CONFIGURATION	0x3900
#define CP_STATUS		0x3904
#define CP_CTRL_S		0x3914
#define CP_OUT			0x3920
#define CP_IN			0x3924
#define CP_INT_EN		0x3934
#define V_PWREN			0x3ef0

static void kx_upd(u32 off, u32 mask, u32 val)
{
	exynos_pmu_update(off, mask, val);
	pr_info("kxcp: PMU +%04x <- %08x\n", off, readl(pmu() + off));
}

static int kx_wait(u32 off, u32 mask, u32 val)
{
	int t;

	for (t = 0; t < 200000; t++) {
		if ((readl(pmu() + off) & mask) == val)
			return 0;
		udelay(1);
	}
	pr_err("kxcp: wait PMU +%04x mask %x for %x timed out (%08x)\n", off, mask, val, readl(pmu() + off));
	return -ETIMEDOUT;
}

static void kx_atomic_set(u32 off, u32 bit)
{
	writel(bit, pmu() + (off | 0xc000));
}

int cal_cp_init(void)
{
	int r;

	if (!pmu())
		return -ENOMEM;
	pr_info("kxcp: cal_cp_init\n");
	kx_upd(CP_CTRL_S, BIT(3), BIT(3));
	kx_upd(CP_CONFIGURATION, BIT(0), BIT(0));
	r = kx_wait(CP_STATUS, BIT(0), BIT(0));
	if (!r)
		r = kx_wait(CP_IN, BIT(4), BIT(4));
	return r;
}

int cal_cp_status(void)
{
	if (!pmu())
		return -ENOMEM;
	return readl(pmu() + CP_STATUS) & BIT(0);
}

int cal_cp_reset_assert(void)
{
	pr_info("kxcp: cal_cp_reset_assert\n");
	kx_atomic_set(V_PWREN, 0xe); mdelay(1);
	kx_atomic_set(V_PWREN, 0xf); mdelay(1);
	kx_atomic_set(V_PWREN, 0x10); mdelay(1);
	kx_upd(CP_INT_EN, BIT(3), 0);
	kx_upd(CP_INT_EN, BIT(5), 0);
	kx_upd(CP_CONFIGURATION, BIT(0), 0);
	return kx_wait(CP_STATUS, BIT(0), 0);
}

int cal_cp_reset_release(void)
{
	int r;

	pr_info("kxcp: cal_cp_reset_release\n");
	kx_upd(CP_CONFIGURATION, BIT(0), BIT(0));
	r = kx_wait(CP_STATUS, BIT(0), BIT(0));
	kx_upd(CP_INT_EN, BIT(3), BIT(3));
	kx_upd(CP_INT_EN, BIT(5), BIT(5));
	if (!r)
		r = kx_wait(CP_IN, BIT(4), BIT(4));
	return r;
}

void cal_cp_active_clear(void) { }
void cal_cp_reset_req_clear(void) { }

void cal_cp_enable_dump_pc_no_pg(void)
{
	kx_upd(CP_OUT, BIT(16), BIT(16));
}

void cal_cp_disable_dump_pc_no_pg(void)
{
	kx_upd(CP_OUT, BIT(16), 0);
}

/* --- one-module init: DT overlay with the stock cpif nodes, then the three platform drivers --- */
#include <linux/of.h>
#include <linux/platform_device.h>
#include "kxcp_ov_dtbo.h"	/* generated: kxcp_ov_dtbo[], kxcp_ov_dtbo_len */

int kx_ect_init(void);
int kx_reg_cp_shmem_driver(void);
void kx_unreg_cp_shmem_driver(void);
int kx_reg_cp_mbox_driver(void);
void kx_unreg_cp_mbox_driver(void);
int kx_reg_cpif_driver(void);
void kx_unreg_cpif_driver(void);

static int kx_ovcs = -1;
static int nodt;
module_param(nodt, int, 0444);
MODULE_PARM_DESC(nodt, "1 = do not apply the built-in DT overlay (nodes already present)");

/*
 * S-Boot's board EDTBO already adds /cpif, /cp_mailbox, /cp_shmem to the 6.17 DT. /cpif keeps
 * pinctrl-0 = tray_detect (gpm14-0) whose phandle resolves to a stub on 6.17 -> probe deferred forever.
 * Drop the pinctrl properties (the vendor driver does not use the pin itself).
 */
static struct of_changeset kx_cs;
static bool kx_cs_applied;

static void kx_strip_pinctrl(void)
{
	struct device_node *np = of_find_node_by_path("/cpif");
	struct property *p;
	int r = 0;

	if (!np)
		return;
	of_changeset_init(&kx_cs);
	p = of_find_property(np, "pinctrl-0", NULL);
	if (p)
		r = of_changeset_remove_property(&kx_cs, np, p);
	p = of_find_property(np, "pinctrl-names", NULL);
	if (p && !r)
		r = of_changeset_remove_property(&kx_cs, np, p);
	if (!r)
		r = of_changeset_apply(&kx_cs);
	kx_cs_applied = !r;
	pr_info("kxcp: /cpif pinctrl stripped: %d\n", r);
	of_node_put(np);
}

static int __init kx_cpif_init(void)
{
	int r;

	pr_info("kxcp: cpif for b0s mainline 6.17 (CP_STATUS=%d)\n", cal_cp_status());
	if (!nodt && !of_find_compatible_node(NULL, NULL, "samsung,exynos-cp")) {
		r = of_overlay_fdt_apply(kxcp_ov_dtbo, kxcp_ov_dtbo_len, &kx_ovcs, NULL);
		if (r) {
			pr_err("kxcp: overlay apply failed %d\n", r);
			return r;
		}
		pr_info("kxcp: overlay applied (ovcs %d)\n", kx_ovcs);
	}
	kx_strip_pinctrl();
	kx_ect_init();	/* CP/MIF DVFS tables for the CP clk_table (stock: exynos-ect driver) */
	r = kx_reg_cp_shmem_driver();
	if (r)
		goto e0;
	r = kx_reg_cp_mbox_driver();
	if (r)
		goto e1;
	r = kx_reg_cpif_driver();
	if (r)
		goto e2;
	return 0;
e2:
	kx_unreg_cp_mbox_driver();
e1:
	kx_unreg_cp_shmem_driver();
e0:
	if (kx_ovcs >= 0)
		of_overlay_remove(&kx_ovcs);
	return r;
}

static void __exit kx_cpif_exit(void)
{
	kx_unreg_cpif_driver();
	kx_unreg_cp_mbox_driver();
	kx_unreg_cp_shmem_driver();
	if (kx_cs_applied)
		of_changeset_revert(&kx_cs);
	if (kx_ovcs >= 0)
		of_overlay_remove(&kx_ovcs);
	if (kx_pmu)
		iounmap(kx_pmu);
}
module_init(kx_cpif_init);
module_exit(kx_cpif_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Samsung cpif (Shannon 5300, s5000ap) for b0s on mainline 6.17");

/* --- CP window: phys<->virt for the no-map cp_rmem regions --- */
#include <linux/dma-mapping.h>
static const struct { phys_addr_t pa; size_t sz; } kx_win[] = {
	{ 0x880000000ULL, 0xd800000 },	/* cp_rmem  */
	{ 0x890000000ULL, 0xe000000 },	/* cp_rmem1 */
};
static void *kx_win_va[ARRAY_SIZE(kx_win)];
static DEFINE_MUTEX(kx_win_lock);

static void *kx_win_map(int i)
{
	if (!kx_win_va[i]) {
		mutex_lock(&kx_win_lock);
		if (!kx_win_va[i]) {
			kx_win_va[i] = memremap(kx_win[i].pa, kx_win[i].sz, MEMREMAP_WC);
			pr_info("kxcp: window %d %pa+%zx -> %px\n", i, &kx_win[i].pa, kx_win[i].sz, kx_win_va[i]);
		}
		mutex_unlock(&kx_win_lock);
	}
	return kx_win_va[i];
}

void *kx_p2v(phys_addr_t pa)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(kx_win); i++)
		if (pa >= kx_win[i].pa && pa < kx_win[i].pa + kx_win[i].sz) {
			u8 *b = kx_win_map(i);
			return b ? b + (pa - kx_win[i].pa) : NULL;
		}
	return phys_to_virt(pa);
}

static int kx_va_win(const volatile void *va, phys_addr_t *pa)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(kx_win); i++) {
		const u8 *b = kx_win_va[i];
		if (b && (const u8 *)va >= b && (const u8 *)va < b + kx_win[i].sz) {
			*pa = kx_win[i].pa + ((const u8 *)va - b);
			return 1;
		}
	}
	return 0;
}

phys_addr_t kx_v2p(const volatile void *va)
{
	phys_addr_t pa;

	if (kx_va_win(va, &pa))
		return pa;
	return virt_to_phys(va);
}

static int kx_pa_in_win(phys_addr_t a)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(kx_win); i++)
		if (a >= kx_win[i].pa && a < kx_win[i].pa + kx_win[i].sz)
			return 1;
	return 0;
}

void kx_dma_sync_for_cpu(struct device *dev, dma_addr_t a, size_t sz, int dir)
{
	if (kx_pa_in_win(a)) {
		dma_rmb();	/* WC mapping: no cache maintenance needed */
		return;
	}
	dma_sync_single_for_cpu(dev, a, sz, dir);
}

void kx_dma_sync_for_device(struct device *dev, dma_addr_t a, size_t sz, int dir)
{
	if (kx_pa_in_win(a)) {
		dma_wmb();
		return;
	}
	dma_sync_single_for_device(dev, a, sz, dir);
}
