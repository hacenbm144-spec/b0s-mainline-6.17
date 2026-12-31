// SPDX-License-Identifier: GPL-2.0
/*
 * kxcampd2: genpd provider for the b0s (s5e9925) camera power domains on native 6.17.
 * DT:  kx_campd: kx-campd { compatible = "kx,s5e9925-campd"; #power-domain-cells = <1>; };
 *      consumer: power-domains = <&kx_campd KX_PD_ALLCSIS>;   (index = order of kx_blks[] in kxcampd_tbl.h)
 * Each domain runs the vendor sequence (see kxcampd.c): <blk>_on -> TZPC restore SMC -> S2MPU restore HVC
 * -> <blk>_cmu_init; off = TZPC save SMC -> S2MPU backup HVC -> <blk>_off.
 * Parents (vendor DT): nocl1c -> {csis, cstat, brp, mcsc, yuvp}; csis -> allcsis; lme none.
 * genpd powers a domain's parents in reverse order of pm_genpd_add_subdomain(): every parent must be
 * declared, a block powered before its NoC parent hangs the bus (watchdog reset).
 * Debug: dbg_on=<list> / dbg_off=<list> run the raw sequences at probe (outside genpd's refcounting).
 * NEVER read a camera block register while its domain is off (bus hang -> watchdog reset).
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/arm-smccc.h>
#include <linux/of.h>
#include <linux/slab.h>
#include "kxcampd_tbl.h"
#include "kxm2m_tbl.h"

#define SMC_CMD_PREAPRE_PD_ONOFF 0x82000410
#define HVC_FID_BACKUP_RESTORE_S2MPU 0xC6000108
#define HVC_FID_GET_S2MPU_PD_BITMAP 0xC6000109

static char *dbg_on = "";
module_param(dbg_on, charp, 0444);
static char *dbg_off = "";
module_param(dbg_off, charp, 0444);
static int verbose = 1;
module_param(verbose, int, 0644);

static u64 s2mpu_bitmap;

struct kx_pd {
	struct generic_pm_domain gpd;
	const struct kx_blk *blk;
	unsigned long ons, offs;
};
#define KX_NPD (ARRAY_SIZE(kx_blks) + 2)	/* + 9: "m2m" (kx617 2026-12-09) */
#define KX_NPD_OLD (ARRAY_SIZE(kx_blks) + 1)	/* + index 8: "camera" = child of every block domain */
static struct kx_pd kpd[KX_NPD];
static struct generic_pm_domain *gpds[KX_NPD];
static struct genpd_onecell_data onecell = { .domains = gpds, .num_domains = KX_NPD };
static DEFINE_MUTEX(kx_lock);

static int run_seq(const struct kx_step *st, const char *what)
{
	for (; st->type; st++) {
		void __iomem *b = ioremap(st->base + (st->off & ~0xfffu), 0x1000);
		u32 v, o = st->off & 0xfff;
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
				pr_err("kxcampd2: %s WAIT %s timeout (%#x)\n", what, st->name, v);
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

	if (!k->need_smc)
		return 0;
	arm_smccc_smc(SMC_CMD_PREAPRE_PD_ONOFF, wake, k->need_smc, 2, 0, 0, 0, 0, &r);
	if (r.a0) {
		pr_err("kxcampd2: %s TZPC %s SMC failed a0=%#lx\n", k->name, wake ? "restore" : "save", r.a0);
		return -EIO;
	}
	if (r.a1 < 64 && (s2mpu_bitmap & BIT_ULL(r.a1))) {
		unsigned long pd = r.a1;

		arm_smccc_hvc(HVC_FID_BACKUP_RESTORE_S2MPU, wake, pd, 0, 0, 0, 0, 0, &r);
		if (r.a0)
			pr_err("kxcampd2: %s S2MPU %s pd %lu -> %#lx\n", k->name, wake ? "restore" : "backup", pd, r.a0);
	}
	return 0;
}

static int blk_on(const struct kx_blk *k)
{
	int ret;

	mutex_lock(&kx_lock);
	ret = run_seq(k->on, k->name);
	if (!ret)
		ret = tz(k, 1);
	if (!ret)
		ret = run_seq(k->cmu, k->name);
	mutex_unlock(&kx_lock);
	return ret;
}

static int blk_off(const struct kx_blk *k)
{
	int ret;

	mutex_lock(&kx_lock);
	ret = tz(k, 0);
	if (!ret)
		ret = run_seq(k->off, k->name);
	mutex_unlock(&kx_lock);
	return ret;
}

/* 2026-12-04: kxcamsmmu hooks this to (re)program the camera sysmmus of a domain right after it powers on
 * (their registers reset with the domain) and to forget them right before it powers off. */
void (*kxcampd_notify)(const char *name, int on);
EXPORT_SYMBOL_GPL(kxcampd_notify);

static int kx_power_on(struct generic_pm_domain *g)
{
	struct kx_pd *p = container_of(g, struct kx_pd, gpd);
	int ret = p->blk ? blk_on(p->blk) : 0;
	void (*nf)(const char *, int) = READ_ONCE(kxcampd_notify);

	if (!ret && p->blk && nf)
		nf(p->blk->name, 1);
	p->ons++;
	if (verbose)
		pr_info("kxcampd2: %s on -> %d\n", g->name, ret);
	return ret;
}

static int kx_power_off(struct generic_pm_domain *g)
{
	struct kx_pd *p = container_of(g, struct kx_pd, gpd);
	void (*nf)(const char *, int) = READ_ONCE(kxcampd_notify);
	int ret;

	if (p->blk && nf)
		nf(p->blk->name, 0);
	ret = p->blk ? blk_off(p->blk) : 0;

	p->offs++;
	if (verbose)
		pr_info("kxcampd2: %s off -> %d\n", g->name, ret);
	return ret;
}

static int idx_of(const char *n, size_t len)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(kx_blks); i++)
		if (strlen(kx_blks[i].name) == len && !strncmp(kx_blks[i].name, n, len))
			return i;
	return -1;
}

static void dbg_list(const char *list, int on_)
{
	const char *p = list;

	while (*p) {
		const char *e = strchrnul(p, ',');
		int i = idx_of(p, e - p);

		if (i >= 0)
			pr_info("kxcampd2: dbg %s %s -> %d\n", on_ ? "on" : "off", kx_blks[i].name,
				on_ ? blk_on(&kx_blks[i]) : blk_off(&kx_blks[i]));
		p = *e ? e + 1 : e;
	}
}

static const char * const parent_of[][2] = {
	{ "csis", "nocl1c" }, { "cstat", "nocl1c" }, { "brp", "nocl1c" }, { "allcsis", "csis" },
	{ "mcsc", "nocl1c" }, { "yuvp", "nocl1c" },	/* vendor DT parents; lme has none */
};

static int kx_probe(struct platform_device *pdev)
{
	struct arm_smccc_res r;
	int i, ret;

	arm_smccc_hvc(HVC_FID_GET_S2MPU_PD_BITMAP, 0, 0, 0, 0, 0, 0, 0, &r);
	s2mpu_bitmap = (r.a0 >> 63) ? 0 : r.a0;

	for (i = 0; i < ARRAY_SIZE(kx_blks); i++) {
		/* current hardware state = PMU STATUS (safe to read) */
		const struct kx_step *st;
		bool is_off = true;

		for (st = kx_blks[i].on; st->type; st++)
			if (st->type == KX_WAIT) {
				void __iomem *b = ioremap(st->base + (st->off & ~0xfffu), 0x1000);

				if (b) {
					is_off = !(readl(b + (st->off & 0xfff)) & st->mask);
					iounmap(b);
				}
			}
		kpd[i].blk = &kx_blks[i];
		kpd[i].gpd.name = kx_blks[i].name;
		kpd[i].gpd.power_on = kx_power_on;
		kpd[i].gpd.power_off = kx_power_off;
		ret = pm_genpd_init(&kpd[i].gpd, NULL, is_off);
		if (ret)
			return ret;
		gpds[i] = &kpd[i].gpd;
	}
	kpd[ARRAY_SIZE(kx_blks)].gpd.name = "camera";
	kpd[ARRAY_SIZE(kx_blks)].gpd.power_on = kx_power_on;
	kpd[ARRAY_SIZE(kx_blks)].gpd.power_off = kx_power_off;
	ret = pm_genpd_init(&kpd[ARRAY_SIZE(kx_blks)].gpd, NULL, true);
	if (ret)
		return ret;
	gpds[ARRAY_SIZE(kx_blks)] = &kpd[ARRAY_SIZE(kx_blks)].gpd;
	{
		/* index 9: M2M (JPEG0/1, JSQZ) - own PMU domain, no parent; state from PMU M2M_STATUS */
		int m = ARRAY_SIZE(kx_blks) + 1;
		void __iomem *b = ioremap(0x15862000, 0x1000);
		bool m_off = true;

		if (b) {
			m_off = !(readl(b + 0x684) & 1);
			iounmap(b);
		}
		kpd[m].blk = &kx_m2m_blk;
		kpd[m].gpd.name = "m2m";
		kpd[m].gpd.power_on = kx_power_on;
		kpd[m].gpd.power_off = kx_power_off;
		ret = pm_genpd_init(&kpd[m].gpd, NULL, m_off);
		if (ret)
			return ret;
		gpds[m] = &kpd[m].gpd;
	}
	{
		static const char * const leaves[] = { "allcsis", "cstat", "brp", "lme", "mcsc", "yuvp" };

		for (i = 0; i < ARRAY_SIZE(leaves); i++) {
			int p = idx_of(leaves[i], strlen(leaves[i]));

			ret = pm_genpd_add_subdomain(&kpd[p].gpd, &kpd[ARRAY_SIZE(kx_blks)].gpd);
			if (ret)
				dev_err(&pdev->dev, "camera under %s: %d\n", leaves[i], ret);
		}
	}
	for (i = 0; i < ARRAY_SIZE(parent_of); i++) {
		int c = idx_of(parent_of[i][0], strlen(parent_of[i][0]));
		int p = idx_of(parent_of[i][1], strlen(parent_of[i][1]));

		ret = pm_genpd_add_subdomain(&kpd[p].gpd, &kpd[c].gpd);
		if (ret)
			dev_err(&pdev->dev, "subdomain %s -> %s: %d\n", parent_of[i][1], parent_of[i][0], ret);
	}
	ret = of_genpd_add_provider_onecell(pdev->dev.of_node, &onecell);
	/* There is no remove(): once registered, the domains live in this module. Unloading it left freed memory in
	 * the genpd list and the next device removal panicked (2026-12-23). So never let it go; reboot to unload. */
	if (!ret)
		__module_get(THIS_MODULE);
	dev_info(&pdev->dev, "camera power domains registered (%zu, s2mpu bitmap %#llx): %d\n",
		 KX_NPD, s2mpu_bitmap, ret);
	if (*dbg_off)
		dbg_list(dbg_off, 0);
	if (*dbg_on)
		dbg_list(dbg_on, 1);
	return ret;
}

static const struct of_device_id kx_of[] = { { .compatible = "kx,s5e9925-campd" }, { } };
MODULE_DEVICE_TABLE(of, kx_of);
static struct platform_driver kx_drv = {
	.probe = kx_probe,
	.driver = { .name = "kxcampd2", .of_match_table = kx_of, .suppress_bind_attrs = true },
};
module_platform_driver(kx_drv);
MODULE_LICENSE("GPL");
