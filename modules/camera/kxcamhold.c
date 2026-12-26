// SPDX-License-Identifier: GPL-2.0
/*
 * kx617 kxcamhold: hold one camera sensor powered for bus debugging (no Pablo involved).
 *   insmod kxcamhold.ko rails=A,B,C mclk=3 rst=0x10730000:3 [rst_dly_us=2400]
 * load : enable rails in order (1 ms apart), MCLK pin gpg1-<mclk> -> CIS_CLK, reset pin -> output high.
 * rmmod: reset low, MCLK pin -> output low, rails off in reverse.
 * rst = pinctrl bank base (CON +0, DAT +4; 4-bit CON fields, exynos850 layout) : pin.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/regulator/consumer.h>

#define KX_GPG1_BASE	0x10430100
#define KX_MAXR		16

static char *rails = "";
static int mclk = -1;
static char *rst = "";
static int rst_dly_us = 2400;
module_param(rails, charp, 0444);
module_param(mclk, int, 0444);
module_param(rst, charp, 0444);
module_param(rst_dly_us, int, 0444);

static struct regulator *kx_reg[KX_MAXR];
static int kx_nreg;
static unsigned long kx_rst_base;
static unsigned int kx_rst_pin;

static void kx_pin(unsigned long base, unsigned int pin, int func, int dat)
{
	void __iomem *b = ioremap(base, 0x10);
	u32 v;

	if (!b)
		return;
	if (dat >= 0) {
		v = readl(b + 4);
		writel(dat ? (v | BIT(pin)) : (v & ~BIT(pin)), b + 4);
	}
	v = readl(b) & ~(0xf << (pin * 4));
	writel(v | (func << (pin * 4)), b);
	if (dat >= 0) {
		v = readl(b + 4);
		writel(dat ? (v | BIT(pin)) : (v & ~BIT(pin)), b + 4);
	}
	pr_info("kxcamhold: pin %lx:%u func %d dat %d -> CON %08x DAT %08x\n", base, pin, func, dat,
		readl(b), readl(b + 4));
	iounmap(b);
}

static int __init kxcamhold_init(void)
{
	char *buf = kstrdup(rails, GFP_KERNEL), *p = buf, *tok;

	if (!buf)
		return -ENOMEM;
	while ((tok = strsep(&p, ",")) != NULL && kx_nreg < KX_MAXR) {
		struct regulator *r;

		if (!*tok)
			continue;
		r = regulator_get(NULL, tok);
		if (IS_ERR(r)) {
			pr_err("kxcamhold: %s get %ld\n", tok, PTR_ERR(r));
			continue;
		}
		if (regulator_enable(r)) {
			pr_err("kxcamhold: %s enable failed\n", tok);
			regulator_put(r);
			continue;
		}
		pr_info("kxcamhold: %s on (%d uV)\n", tok, regulator_get_voltage(r));
		kx_reg[kx_nreg++] = r;
		usleep_range(1000, 1200);
	}
	kfree(buf);
	if (mclk >= 0 && mclk <= 4)
		kx_pin(KX_GPG1_BASE, mclk, 2, -1);
	usleep_range(1000, 1200);
	if (*rst && sscanf(rst, "%lx:%u", &kx_rst_base, &kx_rst_pin) == 2 && kx_rst_pin < 8) {
		kx_pin(kx_rst_base, kx_rst_pin, 1, 1);
		usleep_range(rst_dly_us, rst_dly_us + 100);
	} else {
		kx_rst_base = 0;
	}
	pr_info("kxcamhold: holding %d rails, mclk %d, rst %s\n", kx_nreg, mclk, rst);
	return 0;
}

static void __exit kxcamhold_exit(void)
{
	if (kx_rst_base)
		kx_pin(kx_rst_base, kx_rst_pin, 1, 0);
	if (mclk >= 0 && mclk <= 4)
		kx_pin(KX_GPG1_BASE, mclk, 1, 0);
	while (kx_nreg--) {
		regulator_disable(kx_reg[kx_nreg]);
		regulator_put(kx_reg[kx_nreg]);
	}
	pr_info("kxcamhold: released\n");
}

module_init(kxcamhold_init);
module_exit(kxcamhold_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kx617: hold one camera sensor powered for bus debugging");
