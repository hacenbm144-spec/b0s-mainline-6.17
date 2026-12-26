// SPDX-License-Identifier: GPL-2.0
/*
 * kxmfcpd (kx617 2026-12-10): power domains for the two MFC (video codec) cores of s5e9925 on native 6.17.
 * Same vendor sequence engine as kxcampd2: <blk>_on -> TZPC restore SMC (+S2MPU restore HVC) -> <blk>_cmu_init;
 * off = TZPC save SMC (+S2MPU backup HVC) -> <blk>_off.  Tables: kxmfc_tbl.h (mfc/gen_mfc.py).
 * Standalone (no camera dependency) so it can be loaded/unloaded while the camera stack runs.
 *
 * Step 1 (bring-up probe):  echo N > /sys/module/kxmfcpd/parameters/test   (N = 0 or 1)
 *   powers MFC core N on, reads its sysmmu VERSION (+0x34, expect v8.2 0x80400000) and MFC_VERSION (+0xF028),
 *   then powers it off.  Registers are read ONLY between power-on and power-off.
 * Step 2 (later): genpd provider "kx,s5e9925-mfcpd" for the ported MFC driver.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/arm-smccc.h>
#include <linux/mutex.h>

struct kx_step { u8 type; u32 base, off, mask, val; const char *name; };
#define KX_W 1
#define KX_WAIT 2
struct kx_blk { const char *name; u32 need_smc; const struct kx_step *on, *off, *cmu; };
#include "kxmfc_tbl.h"

#define SMC_CMD_PREAPRE_PD_ONOFF 0x82000410
#define HVC_FID_BACKUP_RESTORE_S2MPU 0xC6000108
#define HVC_FID_GET_S2MPU_PD_BITMAP 0xC6000109
#define PMU_STATUS(n) (0x15862804 + (n) * 0x80)

static const struct kx_blk *blks[] = { &kx_mfc0_blk, &kx_mfc1_blk };
static const unsigned long core_base[] = { 0x186d0000, 0x188d0000 };
static const unsigned long smmu_base[][2] = { { 0x18670000, 0x186a0000 }, { 0x18870000, 0x188a0000 } };

static u64 s2mpu_bitmap;
static DEFINE_MUTEX(kx_lock);
static int on_state[2];

static int run_seq(const struct kx_step *st, const char *what)
{
	for (; st->type; st++) {
		void __iomem *b = ioremap(st->base + (st->off & ~0xfffu), 0x1000);
		u32 v = 0, o = st->off & 0xfff;
		int t;

		if (!b)
			return -ENOMEM;
		if (st->type == KX_W) {
			v = readl(b + o);
			writel((v & ~st->mask) | (st->val & st->mask), b + o);
		} else {
			for (t = 0; t < 2000; t++) {
				v = readl(b + o);
				if ((v & st->mask) == (st->val & st->mask))
					break;
				udelay(10);
			}
			if (t >= 2000) {
				pr_err("kxmfcpd: %s WAIT %s timeout (%#x)\n", what, st->name, v);
				iounmap(b);
				return -ETIMEDOUT;
			}
		}
		iounmap(b);
	}
	return 0;
}

static int tz(const struct kx_blk *k, int wake)
{
	struct arm_smccc_res r;

	arm_smccc_smc(SMC_CMD_PREAPRE_PD_ONOFF, wake, k->need_smc, 2, 0, 0, 0, 0, &r);
	if (r.a0) {
		pr_err("kxmfcpd: %s TZPC %s SMC failed a0=%#lx\n", k->name, wake ? "restore" : "save", r.a0);
		return -EIO;
	}
	pr_info("kxmfcpd: %s TZPC %s ok, s2mpu pd %lu%s\n", k->name, wake ? "restore" : "save", r.a1,
		(r.a1 < 64 && (s2mpu_bitmap & BIT_ULL(r.a1))) ? " (S2MPU)" : "");
	if (r.a1 < 64 && (s2mpu_bitmap & BIT_ULL(r.a1))) {
		unsigned long pd = r.a1;

		arm_smccc_hvc(HVC_FID_BACKUP_RESTORE_S2MPU, wake, pd, 0, 0, 0, 0, 0, &r);
		if (r.a0)
			pr_err("kxmfcpd: %s S2MPU %s pd %lu -> %#lx\n", k->name, wake ? "restore" : "backup", pd, r.a0);
	}
	return 0;
}

static bool pmu_on(int n)
{
	void __iomem *b = ioremap(PMU_STATUS(n) & ~0xfffUL, 0x1000);
	bool on;

	if (!b)
		return false;
	on = readl(b + (PMU_STATUS(n) & 0xfff)) & 1;
	iounmap(b);
	return on;
}

/* kxmfcsmmu hooks this: (re)program the MFC sysmmus right after a core powers on (their state resets with the
 * domain), forget them right before it powers off. */
void (*kxmfcpd_notify)(const char *name, int on);
EXPORT_SYMBOL_GPL(kxmfcpd_notify);

int kxmfcpd_power(int n, int on)
{
	const struct kx_blk *k;
	int ret = 0;

	if (n < 0 || n > 1)
		return -EINVAL;
	k = blks[n];
	mutex_lock(&kx_lock);
	/* refcounted: only the first on / last off touches the hardware */
	if (on && on_state[n]++) {
		mutex_unlock(&kx_lock);
		return 0;
	}
	if (!on && on_state[n] > 1) {
		on_state[n]--;
		mutex_unlock(&kx_lock);
		return 0;
	}
	if (on) {
		on_state[n] = 0;	/* set to 1 below on success */
		ret = run_seq(k->on, k->name);
		if (!ret)
			ret = tz(k, 1);
		if (!ret)
			ret = run_seq(k->cmu, k->name);
		if (!ret) {
			on_state[n] = 1;
			if (kxmfcpd_notify)
				kxmfcpd_notify(k->name, 1);
		}
	} else if (!on && on_state[n]) {
		if (kxmfcpd_notify)
			kxmfcpd_notify(k->name, 0);
		ret = tz(k, 0);
		if (!ret)
			ret = run_seq(k->off, k->name);
		if (!ret)
			on_state[n] = 0;
	}
	mutex_unlock(&kx_lock);
	pr_info("kxmfcpd: %s %s -> %d (PMU status %d)\n", k->name, on ? "on" : "off", ret, pmu_on(n));
	return ret;
}
EXPORT_SYMBOL_GPL(kxmfcpd_power);

static u32 rd(unsigned long pa)
{
	void __iomem *b = ioremap(pa & ~0xfffUL, 0x1000);
	u32 v;

	if (!b)
		return 0xdeadbeef;
	v = readl(b + (pa & 0xfff));
	iounmap(b);
	return v;
}

static int test_set(const char *val, const struct kernel_param *kp)
{
	int n, ret;

	ret = kstrtoint(val, 0, &n);
	if (ret || n < 0 || n > 1)
		return -EINVAL;
	ret = kxmfcpd_power(n, 1);
	if (ret)
		return ret;
	if (!pmu_on(n)) {
		pr_err("kxmfcpd: MFC%d PMU status still off - not touching its registers\n", n);
		kxmfcpd_power(n, 0);
		return -EIO;
	}
	pr_info("kxmfcpd: MFC%d sysmmu D0 VERSION %08x, D1 VERSION %08x\n", n,
		rd(smmu_base[n][0] + 0x34), rd(smmu_base[n][1] + 0x34));
	pr_info("kxmfcpd: MFC%d MFC_VERSION %08x FW_VERSION %08x RISC_ON %08x\n", n,
		rd(core_base[n] + 0xF028), rd(core_base[n] + 0xF000), rd(core_base[n] + 0x0000));
	kxmfcpd_power(n, 0);
	return 0;
}
static const struct kernel_param_ops test_ops = { .set = test_set };
module_param_cb(test, &test_ops, NULL, 0200);

static int __init kxmfcpd_init(void)
{
	struct arm_smccc_res r;

	arm_smccc_hvc(HVC_FID_GET_S2MPU_PD_BITMAP, 0, 0, 0, 0, 0, 0, 0, &r);
	s2mpu_bitmap = (r.a0 >> 63) ? 0 : r.a0;
	pr_info("kxmfcpd: loaded, s2mpu bitmap %#llx, PMU mfc0 %d mfc1 %d\n", s2mpu_bitmap, pmu_on(0), pmu_on(1));
	return 0;
}

static void __exit kxmfcpd_exit(void)
{
	kxmfcpd_power(0, 0);
	kxmfcpd_power(1, 0);
}

module_init(kxmfcpd_init);
module_exit(kxmfcpd_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kx617 s5e9925 MFC power domains");
