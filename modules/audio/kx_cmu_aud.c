// SPDX-License-Identifier: GPL-2.0
/*
 * kx617: minimal CMU_AUD clock provider for the ABOX port (node /kx-cmu-aud, #clock-cells = 1, cells are the
 * stock s5e9925 clock ids, CLK_AUD_BASE = 200). Replaces the fixed-clock dummies for the clocks that must
 * really reach the hardware: UAIF/DSIF bit clocks (mux -> divider -> gate). Register map from the vendor
 * cmucal tables (cmucal-sfr.c / cmucal-node.c):
 *   PLL_AUD CON3 0x10c (EN 31, STABLE 29, M [25:16], P [13:8], S [2:0], FIN 76.8 MHz) - set up by ACPM AUD DVFS
 *   MUX_CLK_AUD_AUDIF 0x1000 [0] (0 = PLL_AUD) -> DIV_CLK_AUD_AUDIF 0x180c [8:0]
 *   MUX_CLK_AUD_UAIFn 0x1020+4n (UAIF6 0x1038) [2:0]: 0 OSC, 1 AUDIF0_USER, 2 AUDIF1_USER, 3 DIV_CLK_AUD_AUDIF
 *   DIV_CLK_AUD_UAIFn 0x1840.. (UAIF4.. 0x1850), DSIF 0x1824 [8:0], BUSY [16]
 *   GATE ABOX BCLK: DSIF 0x200c, UAIFn 0x2010+4n: CG_VAL [21], MANUAL [20]
 * Policy: every UAIF mux is pinned to DIV_CLK_AUD_AUDIF (the only parent whose rate is known exactly); the
 * divider is rounded to the requested bit clock. Unknown ids (PCMC/SCLK/NOC/CNT/...) are rate pass-throughs.
 */
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#define CMU_AUD_PA	0x18c00000
#define AUD_BASE	200
#define NIDS		32
#define FIN		76800000UL

enum { T_NONE, T_GATE, T_MUX, T_DIV };

struct kx_aclk {
	struct clk_hw hw;
	int id, type;
	u32 reg;
};
#define to_ka(h) container_of(h, struct kx_aclk, hw)

static void __iomem *cmu;
static struct kx_aclk *aclks[NIDS];
static DEFINE_SPINLOCK(kx_cmu_lock);

static unsigned long pll_aud_rate(void)
{
	u32 c = readl(cmu + 0x10c);
	u32 m = (c >> 16) & 0x3ff, p = (c >> 8) & 0x3f, s = c & 7;

	/* kx617: PLL_AUD is auto-gated while idle, so LOCK (bit 29) reads 0 between streams - use the programmed rate */
	if (!(c & BIT(31)) || !p)
		return FIN;
	return (unsigned long)div_u64((u64)FIN * m, p) >> s;
}

static unsigned long audif_rate(void)
{
	unsigned long src = (readl(cmu + 0x1000) & 1) ? FIN : pll_aud_rate();

	return src / ((readl(cmu + 0x180c) & 0x1ff) + 1);
}

static unsigned long ka_recalc(struct clk_hw *hw, unsigned long prate)
{
	struct kx_aclk *k = to_ka(hw);

	switch (k->type) {
	case T_MUX:
		return audif_rate();
	case T_DIV:
		return audif_rate() / ((readl(cmu + k->reg) & 0x1ff) + 1);
	default:
		return audif_rate();
	}
}

static long ka_round(struct clk_hw *hw, unsigned long rate, unsigned long *prate)
{
	struct kx_aclk *k = to_ka(hw);
	unsigned long src = audif_rate();
	unsigned long d;

	if (k->type != T_DIV || !rate)
		return src;
	d = clamp_t(unsigned long, DIV_ROUND_CLOSEST(src, rate), 1, 512);
	return src / d;
}

static int ka_set_rate(struct clk_hw *hw, unsigned long rate, unsigned long prate)
{
	struct kx_aclk *k = to_ka(hw);
	unsigned long flags, src = audif_rate();
	u32 v;
	int i;

	spin_lock_irqsave(&kx_cmu_lock, flags);
	if (k->type == T_MUX) {
		v = readl(cmu + k->reg);
		writel((v & ~7) | 3, cmu + k->reg);	/* DIV_CLK_AUD_AUDIF */
	} else if (k->type == T_DIV && rate) {
		u32 d = clamp_t(unsigned long, DIV_ROUND_CLOSEST(src, rate), 1, 512) - 1;

		v = readl(cmu + k->reg);
		writel((v & ~0x1ff) | d, cmu + k->reg);
		for (i = 0; i < 1000 && (readl(cmu + k->reg) & BIT(16)); i++)
			udelay(1);
	}
	spin_unlock_irqrestore(&kx_cmu_lock, flags);
	pr_info("kx-cmu-aud: id %d %s rate %lu -> %lu (audif %lu)\n", k->id,
		k->type == T_MUX ? "mux" : "div", rate, ka_recalc(hw, 0), src);
	return 0;
}

static int ka_enable(struct clk_hw *hw)
{
	struct kx_aclk *k = to_ka(hw);

	if (k->type == T_GATE)
		writel(readl(cmu + k->reg) | BIT(21) | BIT(20), cmu + k->reg);	/* manual + on */
	return 0;
}

static void ka_disable(struct clk_hw *hw)
{
	/* keep the bit clock gate on: gating it mid-stream glitches the amps; ABOX q-channel handles idle */
}

static const struct clk_ops ka_ops = {
	.recalc_rate = ka_recalc,
	.round_rate = ka_round,
	.set_rate = ka_set_rate,
	.enable = ka_enable,
	.disable = ka_disable,
};

static void ka_layout(int id, int *type, u32 *reg)
{
	*type = T_NONE; *reg = 0;
	if (id == 202) { *type = T_GATE; *reg = 0x200c; }
	else if (id >= 203 && id <= 209) { *type = T_GATE; *reg = 0x2010 + 4 * (id - 203); }
	else if (id == 212) { *type = T_MUX; *reg = 0x1038; }
	else if (id >= 213 && id <= 218) { *type = T_MUX; *reg = 0x1020 + 4 * (id - 213); }
	else if (id == 221) { *type = T_DIV; *reg = 0x1824; }
	else if (id >= 222 && id <= 225) { *type = T_DIV; *reg = 0x1840 + 4 * (id - 222); }
	else if (id >= 228 && id <= 230) { *type = T_DIV; *reg = 0x1850 + 4 * (id - 228); }
}

static struct clk_hw *ka_get(struct of_phandle_args *a, void *data)
{
	int id = a->args[0];
	struct kx_aclk *k;
	struct clk_init_data init = {};
	char name[24];

	if (id < AUD_BASE || id >= AUD_BASE + NIDS)
		return ERR_PTR(-EINVAL);
	k = aclks[id - AUD_BASE];
	if (k)
		return &k->hw;
	k = kzalloc(sizeof(*k), GFP_KERNEL);
	if (!k)
		return ERR_PTR(-ENOMEM);
	k->id = id;
	ka_layout(id, &k->type, &k->reg);
	snprintf(name, sizeof(name), "kx_aud_%d", id);
	init.name = name;
	init.ops = &ka_ops;
	init.flags = CLK_GET_RATE_NOCACHE;
	k->hw.init = &init;
	if (clk_hw_register(NULL, &k->hw)) {
		kfree(k);
		return ERR_PTR(-EINVAL);
	}
	aclks[id - AUD_BASE] = k;
	return &k->hw;
}

/*
 * The overlay node gets a platform device, and fw_devlink makes every clock consumer (the whole ABOX
 * subtree) wait until that device has a driver - so the provider is registered from a real probe.
 */
static int kx_cmu_aud_probe(struct platform_device *pdev)
{
	int ret;

	cmu = devm_ioremap(&pdev->dev, CMU_AUD_PA, 0x3000);
	if (!cmu)
		return -ENOMEM;
	/*
	 * PLL_AUD = 1179.648 MHz (76.8 MHz * 384 / 25), the 48 kHz-family audio master (stock pll_aud), and
	 * DIV_CLK_AUD_AUDIF = /6 -> 196.608 MHz, so UAIF bit clocks divide exactly (6.144 MHz = /32).
	 * Done at abox.ko load, before the ABOX DSP boots on it. Only if ACPM has not already set it up.
	 */
	if (!(readl(cmu + 0x10c) & BIT(31))) {
		int i;

		writel(0x81801900, cmu + 0x10c);
		for (i = 0; i < 2000 && !(readl(cmu + 0x10c) & BIT(29)); i++)
			udelay(5);
		dev_info(&pdev->dev, "PLL_AUD CON3 %08x after %d polls\n", readl(cmu + 0x10c), i);
	}
	writel((readl(cmu + 0x180c) & ~0x1ff) | 5, cmu + 0x180c);
	{	/* pin every UAIF bit-clock mux to DIV_CLK_AUD_AUDIF (sel 3): its rate is the one we compute */
		static const u32 mux[] = { 0x1020, 0x1024, 0x1028, 0x102c, 0x1030, 0x1034, 0x1038 };
		int i;

		for (i = 0; i < ARRAY_SIZE(mux); i++)
			writel((readl(cmu + mux[i]) & ~7) | 3, cmu + mux[i]);
	}
	ret = of_clk_add_hw_provider(pdev->dev.of_node, ka_get, NULL);
	dev_info(&pdev->dev, "provider %d, PLL_AUD %lu Hz, AUDIF %lu Hz\n", ret, pll_aud_rate(), audif_rate());
	return ret;
}

static const struct of_device_id kx_cmu_aud_of[] = {
	{ .compatible = "kx,cmu-aud" },
	{ }
};

static struct platform_driver kx_cmu_aud_driver = {
	.driver = { .name = "kx-cmu-aud", .of_match_table = kx_cmu_aud_of },
	.probe = kx_cmu_aud_probe,
};

int kx_cmu_aud_init(void)
{
	return platform_driver_register(&kx_cmu_aud_driver);
}
