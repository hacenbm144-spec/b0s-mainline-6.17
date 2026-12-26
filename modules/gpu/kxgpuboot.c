// SPDX-License-Identifier: GPL-2.0
/*
 * kxgpuboot - Xclipse 920 bring-up on NATIVE mainline 6.17 (b0s), one module, no helpers, no devmem.
 * = kxver/kxnat_run.sh 1 (proven 2026-10-30, full pipeline with kxgfx10 stage 7), in stock sgpu order:
 *   1 G3D core power-on   (pmucal g3dcore_on_evt1_1 + tz_restore + g3dcore_cmu_init; = kxgpu5 stage 2)
 *   2 CMU_G3DCORE re-apply (+0x100 bit4=0, +0x104=0x38000002 - lost natively, written pre-power-on by pmucal)
 *   3 ACPM G3D DVFS at a gpu_freq_table rate over channel 12 (default 303000 kHz) - programs CMU_TOP feeds + PLL_G3D
 *   4 BG3D_PWRCTL+0x58 = 1 (stock sgpu_governor init)
 *   5 SYSREG_G3D+0x8 = 6   (stock vangogh_lite_gc_set_sysregs, before the autoload)
 *   6 signed firmware -> sgpu_rmem 0x8ff00000 (EMBEDDED: the image that verifies), D-cache clean to PoC
 *   7 HVC verify G3D_TMR, HVC REQUEST_FW_STAGE2_AP, SMC 0x82000520 trigger; wait BG3D status bit5 (GC opens)
 *   8 wait RLC autoload complete (BOOTLOAD bit31, CP_STAT 0)
 *   9 GL2ACEM_BIN0 / LLC0_RD / LLC_MTY_32DG + SX_DEBUG_1 (stock Exynos fw_init)
 *  10 MEC unhalt (stock kcq_resume order) - REQUIRED, else the gfx PFP stalls at 0xAB
 * Leaves the gfx CP halted and idle for the driver (kxgfx10 go=1 stage=7 proves it).
 * No GC register is touched before step 7 reports bit5. Each step logs "kxgpuboot: N ..." and stops on failure.
 * stop=N : stop after step N (0 = run all). rate=kHz. Returns -EAGAIN (nothing stays loaded).
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/arm-smccc.h>

static int stop;
static uint rate = 303000;
module_param(stop, int, 0);
module_param(rate, uint, 0);
/* 2026-11-26 (A25): stock sgpu writes BG3D_PWRCTL_CTL2 = 0x28 before cal_pd_control(PD_G3DCORE, 1), so the pmucal
 * conditional write latches 0x2a (COLDVSGFXOFF|FAXI_MODE|GPUPWRREQ). Without it 6.17 latched 0x12.
 * ctl2pre = value of CTL2[5:0] written before power-on; -1 = old behaviour (no write). */
static int ctl2pre = 0x28;
module_param(ctl2pre, int, 0);

/* --- embedded verified firmware (sgpu_rmem_verified.bin, first 0xdc000 bytes) --- */
asm(".section .rodata.kxfw,\"a\"\n"
    ".balign 64\n"
    ".global kxfw_start\nkxfw_start:\n"
    ".incbin \"" KXFW_PATH "\"\n"
    ".global kxfw_end\nkxfw_end:\n"
    ".previous\n");
extern const u8 kxfw_start[], kxfw_end[];

#define RMEM_BASE	0x8ff00000UL
#define RMEM_SIZE	0xe0000UL
#define FW_BIN		0xdc000UL

static void __iomem *pmu, *pm, *cmu, *dd, *sm, *sysreg, *top, *gc;

#define TAG "kxgpuboot: "
#define STEP(n) do { if (stop && (n) > stop) { pr_info(TAG "stop=%d reached\n", stop); goto out; } } while (0)

static void rmw(void __iomem *a, u32 mask, u32 val) { writel((readl(a) & ~mask) | (val & mask), a); }

static int wait_bits(void __iomem *a, u32 mask, u32 val, int us)
{
	while (us-- > 0) {
		if ((readl(a) & mask) == val)
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

/* ---------------- ACPM channel 12 (from kxch12, proven) ---------------- */
#define ACPM_INITDATA		0xF800
#define ACPM_CHAN_STRIDE	72
#define ACPM_MBOX_INTGR0	0x08
#define ACPM_INTCR1		0x20
#define ACPM_INTSR1		0x28
struct kx_chan { void __iomem *tx_front, *tx_base, *rx_read, *rx_write, *rx_base; u32 id, len, size; };
static void __iomem *acpm_sram, *acpm_mbox, *acpm_timer;
static resource_size_t acpm_sram_sz;

static void __iomem *dt_map(struct device_node *np, const char *name, resource_size_t *sz)
{
	struct resource r;
	int i = of_property_match_string(np, "reg-names", name);

	if (i < 0 || of_address_to_resource(np, i, &r))
		return NULL;
	if (sz)
		*sz = resource_size(&r);
	return ioremap(r.start, resource_size(&r));
}

static int chan_fill(u32 cid, struct kx_chan *ch)
{
	u32 chans = readl(acpm_sram + ACPM_INITDATA + 8), nch = readl(acpm_sram + ACPM_INITDATA + 24), i;

	if (!chans || chans >= acpm_sram_sz || !nch || nch > 32)
		return -EIO;
	for (i = 0; i < nch; i++) {
		void __iomem *c = acpm_sram + chans + i * ACPM_CHAN_STRIDE;

		if (readl(c) != cid)
			continue;
		ch->tx_front = acpm_sram + readl(c + 20);
		ch->tx_base  = acpm_sram + readl(c + 24);
		ch->rx_read  = acpm_sram + readl(c + 40);
		ch->rx_write = acpm_sram + readl(c + 44);
		ch->rx_base  = acpm_sram + readl(c + 48);
		ch->id = cid; ch->len = readl(c + 52); ch->size = readl(c + 56);
		return (!ch->len || ch->len > 64 || ch->size < 16 || ch->size > 64) ? -EIO : 0;
	}
	return -ENOENT;
}

static u32 peri_timer(void) { return acpm_timer ? (0xffff - readl(acpm_timer + 0x08)) & 0xffff : 0; }

static int acpm_xfer(struct kx_chan *ch, u32 id, u32 val, u32 op, u32 seq, u32 *rp)
{
	u32 cmd[4] = { (id & 0xffff) | ((seq & 0x3f) << 16), val, op, op ? 0 : peri_timer() };
	u32 bit = BIT(ch->id), front, i, r, f, e0, got = 0;

	writel(bit, acpm_mbox + ACPM_INTCR1);
	front = readl(ch->tx_front) % ch->len;
	__iowrite32_copy(ch->tx_base + ch->size * front, cmd, 4);
	writel((front + 1) % ch->len, ch->tx_front);
	writel(bit << 16, acpm_mbox + ACPM_MBOX_INTGR0);
	for (i = 0; i < 5000 && !got; i++) {
		if (readl(acpm_mbox + ACPM_INTSR1) & bit) {
			r = readl(ch->rx_read) % ch->len;
			f = readl(ch->rx_write) % ch->len;
			while (r != f) {
				e0 = readl(ch->rx_base + ch->size * r);
				if (((e0 >> 16) & 0x3f) == (seq & 0x3f)) {
					rp[0] = e0; rp[1] = readl(ch->rx_base + ch->size * r + 4);
					got = 1;
				}
				r = (r + 1) % ch->len;
				writel(r, ch->rx_read);
			}
		}
		if (!got) udelay(10);
	}
	writel(bit, acpm_mbox + ACPM_INTCR1);
	return got ? 0 : -ETIMEDOUT;
}

static int acpm_g3d_rate(u32 khz)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "samsung,b0s-kexec-boot");
	struct kx_chan ch;
	u32 rp[4] = { 0 };
	int r;

	if (!np) return -ENODEV;
	acpm_sram = dt_map(np, "acpm-sram", &acpm_sram_sz);
	acpm_mbox = dt_map(np, "apm-mbox", NULL);
	of_node_put(np);
	acpm_timer = ioremap(0x15830000, 0x1000);
	if (!acpm_sram || !acpm_mbox) return -ENOMEM;
	r = chan_fill(12, &ch);
	if (r) return r;
	r = acpm_xfer(&ch, 13, khz, 0 /* FREQ_REQ */, 50, rp);	/* G3D = ACPM DVFS domain 13 (cal id 0xb04000d) */
	pr_info(TAG "3 ACPM ch12 FREQ_REQ G3D %u kHz -> r=%d reply %08x %08x\n", khz, r, rp[0], rp[1]);
	return r;
}

/* ---------------- secure calls ---------------- */
static unsigned long hvc(unsigned long fid, unsigned long a1, unsigned long a2, unsigned long a3, unsigned long a4)
{
	struct arm_smccc_res res;
	arm_smccc_hvc(fid, a1, a2, a3, a4, 0, 0, 0, &res);
	return res.a0;
}

static unsigned long smc(unsigned long fid, unsigned long a1, unsigned long a2, unsigned long a3, unsigned long *a1o)
{
	struct arm_smccc_res res;
	arm_smccc_smc(fid, a1, a2, a3, 0, 0, 0, 0, &res);
	if (a1o) *a1o = res.a1;
	return res.a0;
}

static int __init kxgpuboot_init(void)
{
	ktime_t t0 = ktime_get();
	unsigned long a, a1;
	u32 v;
	int i;
	void *rm;

	pmu = ioremap(0x15860000, 0x10000);
	pm = ioremap(0x16cd0000, 0x1000);
	cmu = ioremap(0x16c30000, 0x2000);
	dd = ioremap(0x16c60000, 0x1000);
	sm = ioremap(0x16c80000, 0x1000);
	sysreg = ioremap(0x16c00000, 0x2000);
	top = ioremap(0x1a320000, 0x4000);
	gc = NULL;

	pr_info(TAG "start: fw %zu bytes embedded, rate %u kHz, G3D_STAT=%08x BG3D=%08x\n",
		(size_t)(kxfw_end - kxfw_start), rate, readl(pmu + 0x2284), readl(pm + 8));
	if (kxfw_end - kxfw_start != FW_BIN) { pr_err(TAG "embedded fw size wrong\n"); goto out; }

	/* 1 power-on (pmucal g3dcore_on_evt1_1) + tz_restore + cmu_init */
	if (readl(pmu + 0x2284) & 1) {
		pr_err(TAG "1 G3D core already ON - refusing (this module does a cold bring-up only)\n");
		goto out;
	}
	if (ctl2pre >= 0) {
		v = readl(pm + 4);
		rmw(pm + 4, 0x3f, ctl2pre);
		pr_info(TAG "1 CTL2 preset 0x%02x (was %08x, now %08x)\n", ctl2pre, v, readl(pm + 4));
	}
	rmw(cmu + 0x100, BIT(4), 0);
	writel(0x38000002, cmu + 0x104);
	writel(0xa, pmu + (0x3ef0 | 0xc000));				/* V_PWREN set bit 10 (atomic set) */
	if (wait_bits(pmu + 0x0a10, BIT(7), BIT(7), 10000)) {
		writel(0xa, pmu + (0x3ef0 | 0x8000));			/* atomic clear: undo */
		pr_err(TAG "1 VGPIO_TX_MONITOR[7] timeout\n");
		goto out;
	}
	udelay(60);
	if (readl(pm + 4) & BIT(5)) rmw(pm + 4, 0x3f, 0x2a); else rmw(pm + 4, 0x3f, 0x12);
	if (wait_bits(pm + 8, BIT(1), BIT(1), 10000)) { pr_err(TAG "1 BG3D_PWRCTL_STATUS[1] timeout\n"); goto out; }
	rmw(dd + 0x700, 1, 1);
	rmw(sm + 0x000, 1, 1);
	rmw(cmu + 0x860, 1, 1);
	a = smc(0x82000410, 1, 0x16c10204, 2, &a1);			/* exynos_pd_tz_restore(need_smc) */
	writel(7, pmu + (0x3c14 | 0xc000));				/* g3dcore_cmu_init: SPARE_CTRL set bit 7 */
	wait_bits(pmu + 0x3c14, BIT(7), 0, 100000);
	rmw(dd + 0x700, 1, 1);
	pr_info(TAG "1 power-on: G3D_STAT=%08x BG3D=%08x CTL2=%08x tz_restore a0=%lx a1=%lx\n",
		readl(pmu + 0x2284), readl(pm + 8), readl(pm + 4), a, a1);
	if (!(readl(pmu + 0x2284) & 1)) { pr_err(TAG "1 core did not come on\n"); goto out; }
	STEP(1);

	/* 2 CMU_G3DCORE re-apply */
	rmw(cmu + 0x100, BIT(4), 0);
	writel(0x38000002, cmu + 0x104);
	pr_info(TAG "2 CMU_G3DCORE +0x100=%08x +0x104=%08x\n", readl(cmu + 0x100), readl(cmu + 0x104));
	STEP(2);

	/* 3 ACPM G3D DVFS (must be after cmu_init, which resets the CMU_TOP feeds) */
	if (acpm_g3d_rate(rate)) { pr_err(TAG "3 ACPM request failed\n"); goto out; }
	for (i = 0; i < 1000 && (readl(top + 0x1100) & 3) != 2; i++) udelay(10);
	pr_info(TAG "3 CMU_TOP G3D NOCP mux=%08x div=%08x SWITCH mux=%08x div=%08x PLL_CON3=%08x\n",
		readl(top + 0x1100), readl(top + 0x1838), readl(top + 0x1104), readl(top + 0x1950), readl(cmu + 0x10c));
	if ((readl(top + 0x1100) & 3) != 2) { pr_err(TAG "3 G3D clock tree not programmed - is %u a table rate?\n", rate); goto out; }
	STEP(3);

	/* 4 + 5 */
	writel(1, pm + 0x58);
	writel(6, sysreg + 0x8);
	pr_info(TAG "4 BG3D+0x58=%08x ST=%08x  5 SYSREG_G3D+0x8=%08x\n", readl(pm + 0x58), readl(pm + 8), readl(sysreg + 0x8));
	STEP(5);

	/* 6 firmware -> sgpu_rmem, cleaned to PoC */
	rm = memremap(RMEM_BASE, RMEM_SIZE, MEMREMAP_WB);
	if (!rm) { pr_err(TAG "6 memremap sgpu_rmem failed\n"); goto out; }
	memcpy(rm, kxfw_start, FW_BIN);
	memset(rm + FW_BIN, 0, RMEM_SIZE - FW_BIN);
	for (a = (unsigned long)rm; a < (unsigned long)rm + RMEM_SIZE; a += 64)
		asm volatile("dc cvac, %0" : : "r"(a) : "memory");
	dsb(sy);
	pr_info(TAG "6 fw copied to sgpu_rmem (head %08x %08x)\n", ((u32 *)rm)[0], ((u32 *)rm)[1]);
	memunmap(rm);
	STEP(6);

	/* 7 secure hand-off */
	a = hvc(0xC6000110, 7, RMEM_BASE, FW_BIN, RMEM_SIZE);
	pr_info(TAG "7 verify G3D_TMR a0=%lx\n", a);
	if (a) { pr_err(TAG "7 verify failed\n"); goto out; }
	a = hvc(0xC6000111, 7, 0, 0, 0);
	pr_info(TAG "7 REQUEST_FW_STAGE2_AP a0=%lx\n", a);
	a = smc(0x82000520, 0, 0, 0, NULL);
	pr_info(TAG "7 RLC-boot trigger a0=%lx (0 = cold path, 0x10002 = already done)\n", a);
	if (wait_bits(pm + 8, BIT(5), BIT(5), 1000000)) {
		pr_err(TAG "7 BG3D status bit5 never set (%08x) - GC stays closed, NOT touching it\n", readl(pm + 8));
		goto out;
	}
	gc = ioremap(0x16e00000, 0x40000);
	v = readl(gc + 0x8084);
	pr_info(TAG "7 GC open: BG3D=%08x GRBM_CHIP_REVISION=%08x\n", readl(pm + 8), v);
	if (v != 0x00600201) { pr_err(TAG "7 unexpected chip revision\n"); goto out; }
	STEP(7);

	/* 8 autoload complete */
	for (i = 0; i < 100000; i++) {
		if ((readl(gc + 0x3ba34) & BIT(31)) && readl(gc + 0x08680) == 0)
			break;
		udelay(10);
	}
	pr_info(TAG "8 RLC autoload %s: BOOTLOAD=%08x CP_STAT=%08x ME_CNTL=%08x\n",
		i < 100000 ? "COMPLETE" : "TIMEOUT", readl(gc + 0x3ba34), readl(gc + 0x08680), readl(gc + 0x086d8));
	if (i >= 100000) goto out;
	STEP(8);

	/* 9 stock Exynos fw_init writes */
	writel(0x124D96DB, gc + 0x3f140);
	writel(0x0001B69A, gc + 0x3f144);
	writel(0x00000001, gc + 0x3f188);
	writel(0x00020020, gc + 0x09060);
	STEP(9);

	/* 10 MEC start (stock kcq_resume order) */
	writel(0, gc + 0x086d4);
	for (i = 0; i < 10000 && !(readl(gc + 0x0c4d4) & 1); i++) udelay(10);
	pr_info(TAG "10 MEC: MEC_CNTL=%08x MEC1_IP=%08x JT_STAT=%08x\n",
		readl(gc + 0x086d4), readl(gc + 0x086a0), readl(gc + 0x0c4d4));
	if (!(readl(gc + 0x0c4d4) & 1)) { pr_err(TAG "10 MEC did not load its jump table\n"); goto out; }

	pr_info(TAG "*** GPU READY in %lld ms: core on, clocks %u kHz, fw verified, RLC autoloaded, MEC running, gfx CP halted ***\n",
		ktime_ms_delta(ktime_get(), t0), rate);
out:
	if (gc) iounmap(gc);
	if (acpm_timer) iounmap(acpm_timer);
	if (acpm_mbox) iounmap(acpm_mbox);
	if (acpm_sram) iounmap(acpm_sram);
	iounmap(top); iounmap(sysreg); iounmap(sm); iounmap(dd); iounmap(cmu); iounmap(pm); iounmap(pmu);
	return -EAGAIN;
}
module_init(kxgpuboot_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("b0s native 6.17: Xclipse 920 bring-up (secure fw, clocks, RLC autoload, MEC)");
