// SPDX-License-Identifier: GPL-2.0
/*
 * kx617 kxs26gpio: drive one S2MPS26 PMIC GPIO as an output, the way the vendor
 * pinctrl-samsung-s2mps26.c does it (2026-12-04).
 *
 * Why: the IMX754 mirror-flip tele (sensor position 6) gets its 2.8 V analog rail
 * VDDA_2.8V_SUB2 from S2MPS26 GPIO 19 (5.10 DT: gpio = <&s2mps26-gpio 19 1>).  6.17 has no
 * s2mps26-gpio controller, so that power_seq step resolves to pin 0 and the rail never turns
 * on -> the sensor NACKs on I2C and the HAL's logical rear camera can't be configured.
 *
 * Vendor sequence for output value V on pin P:
 *   1. PMIC GPIO page (ACPM ch2, SID 1, bank 0x0B), reg 0x12 + P: set OEN (bit 6) = output.
 *   2. AP VGPIO in SYSREG_ALIVE: reg 0x1582082C + (P/4)*4; bit (P%4) = V, bit (P%4)+4 = enable.
 *
 * One-shot: does its job in init and returns -EAGAIN (nothing stays loaded), like kxcsildo.
 *   insmod kxs26gpio.ko pin=19 val=1        drive pin 19 high
 *   insmod kxs26gpio.ko pin=19 dry=1        read-only: print the PMIC + VGPIO state
 * Only pin 19 is accepted.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/of_address.h>

#define KX_COMPAT		"samsung,b0s-kexec-boot"
#define ACPM_INITDATA		0xF800
#define ACPM_MBOX_INTGR0	0x08
#define ACPM_CHAN_STRIDE	72
#define ACPM_SEQ_SHIFT		16
#define ACPM_SEQ_MASK		0x3f
#define S26_SID			1
#define S26_GPIO_BANK		0x0B
#define S26_GPIO_SET0		0x12
#define S26_GPIO_STATUS1	0x0E
#define S26_OEN_BIT		BIT(6)
#define VGPIO_BASE		(0x15820000 + 0x82C)
#define VGPIO_SIZE		0x24

static int pin = 19;
module_param(pin, int, 0444);
static int val = 1;
module_param(val, int, 0444);
static int dry;
module_param(dry, int, 0444);

static void __iomem *kx_sram, *kx_mbox;
static resource_size_t kx_sram_sz;
static u8 kx_seq = 50;
struct kx_chan { void __iomem *tx_front, *tx_base, *rx_read, *rx_write, *rx_base; u32 id, len, size; };
static struct kx_chan ch;

static void __iomem *kx_map(struct device_node *np, const char *name, resource_size_t *sz)
{
	struct resource r;
	int i = of_property_match_string(np, "reg-names", name);

	if (i < 0 || of_address_to_resource(np, i, &r))
		return NULL;
	if (sz)
		*sz = resource_size(&r);
	return ioremap(r.start, resource_size(&r));
}

static int kx_chan_fill(u32 id)
{
	u32 chans = readl(kx_sram + ACPM_INITDATA + 8), nch = readl(kx_sram + ACPM_INITDATA + 24), i;

	if (!chans || chans >= kx_sram_sz || !nch || nch > 32)
		return -EIO;
	for (i = 0; i < nch; i++) {
		void __iomem *c = kx_sram + chans + i * ACPM_CHAN_STRIDE;

		if (readl(c) != id)
			continue;
		ch.tx_front = kx_sram + readl(c + 20);
		ch.tx_base = kx_sram + readl(c + 24);
		ch.rx_read = kx_sram + readl(c + 40);
		ch.rx_write = kx_sram + readl(c + 44);
		ch.rx_base = kx_sram + readl(c + 48);
		ch.id = id;
		ch.len = readl(c + 52);
		ch.size = readl(c + 56);
		return (!ch.len || ch.len > 64 || ch.size < 16 || ch.size > 64) ? -EIO : 0;
	}
	return -ENOENT;
}

static int kx_xfer(u32 *cmd, u32 *rp)
{
	u32 front, r, f, w[4];
	int i, n;

	if (++kx_seq > ACPM_SEQ_MASK)
		kx_seq = 1;
	cmd[0] = (cmd[0] & ~(ACPM_SEQ_MASK << ACPM_SEQ_SHIFT)) | ((u32)kx_seq << ACPM_SEQ_SHIFT);
	front = readl(ch.tx_front);
	__iowrite32_copy(ch.tx_base + ch.size * front, cmd, 4);
	writel((front + 1) % ch.len, ch.tx_front);
	writel(BIT(ch.id) << 16, kx_mbox + ACPM_MBOX_INTGR0);
	for (n = 0; n < 5000; n++) {
		r = readl(ch.rx_read);
		f = readl(ch.rx_write);
		while (r != f) {
			for (i = 0; i < 4; i++)
				w[i] = readl(ch.rx_base + ch.size * r + 4 * i);
			r = (r + 1) % ch.len;
			writel(r, ch.rx_read);
			if (((w[0] >> ACPM_SEQ_SHIFT) & ACPM_SEQ_MASK) == kx_seq) {
				if (rp)
					memcpy(rp, w, sizeof(w));
				return 0;
			}
		}
		udelay(20);
	}
	return -ETIMEDOUT;
}

static int gp_rd(u8 reg, u8 *out)
{
	u32 cmd[4] = { ((u32)S26_GPIO_BANK << 8) | reg, (u32)S26_SID << 24, 0, 0 };
	u32 rp[4] = { 0 };
	int ret = kx_xfer(cmd, rp);

	*out = (rp[1] >> 8) & 0xff;
	return ret;
}

static int gp_wr(u8 reg, u8 v)
{
	u32 cmd[4] = { ((u32)S26_GPIO_BANK << 8) | reg, ((u32)S26_SID << 24) | ((u32)v << 8) | 1, 0, 0 };
	u32 rp[4] = { 0 };

	if (reg != S26_GPIO_SET0 + 19)	/* only GPIO 19 (VDDA_2.8V_SUB2) */
		return -EPERM;
	return kx_xfer(cmd, rp);
}

static void kx_dump(const char *when, void __iomem *vg)
{
	u8 set = 0, st = 0;
	int r1 = gp_rd(S26_GPIO_SET0 + pin, &set);
	int r2 = gp_rd(S26_GPIO_STATUS1 + pin / 8, &st);
	u32 v = readl(vg + (pin / 4) * 4);

	pr_info("kxs26gpio: %s pin%d SET(0x%02x)=0x%02x [%s, pull %d, drv %d] ret %d | STATUS(0x%02x)=0x%02x level %d ret %d | VGPIO(0x%08x)=0x%08x val %d en %d\n",
		when, pin, S26_GPIO_SET0 + pin, set, (set & S26_OEN_BIT) ? "out" : "in", (set >> 3) & 3, set & 7, r1,
		S26_GPIO_STATUS1 + pin / 8, st, (st >> (pin % 8)) & 1, r2,
		VGPIO_BASE + (pin / 4) * 4, v, (v >> (pin % 4)) & 1, (v >> (pin % 4 + 4)) & 1);
}

static int __init kxs26gpio_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, KX_COMPAT);
	void __iomem *vg = NULL;
	u8 set;
	u32 v;
	int ret = -ENODEV;

	if (pin != 19) {
		pr_err("kxs26gpio: only pin 19 is allowed (got %d)\n", pin);
		return -EINVAL;
	}
	if (np) {
		kx_sram = kx_map(np, "acpm-sram", &kx_sram_sz);
		kx_mbox = kx_map(np, "apm-mbox", NULL);
		of_node_put(np);
	}
	vg = ioremap(VGPIO_BASE, VGPIO_SIZE);
	if (!kx_sram || !kx_mbox || !vg)
		goto out;
	ret = kx_chan_fill(2);
	if (ret)
		goto out;

	kx_dump("before", vg);
	if (dry) {
		ret = -EAGAIN;
		goto out;
	}

	/* 1. output enable on the PMIC side (keep pull / drive strength as they are) */
	ret = gp_rd(S26_GPIO_SET0 + pin, &set);
	if (ret)
		goto out;
	ret = gp_wr(S26_GPIO_SET0 + pin, set | S26_OEN_BIT);
	if (ret)
		goto out;

	/* 2. level through the AP VGPIO (value bit + enable bit), as vgpio_write() does */
	v = readl(vg + (pin / 4) * 4);
	if (val)
		v |= BIT(pin % 4);
	else
		v &= ~BIT(pin % 4);
	v |= BIT(pin % 4 + 4);
	writel(v, vg + (pin / 4) * 4);
	usleep_range(2000, 3000);

	kx_dump("after", vg);
	ret = -EAGAIN;	/* one-shot: nothing stays loaded */
out:
	if (ret != -EAGAIN)
		pr_err("kxs26gpio: failed %d\n", ret);
	if (vg)
		iounmap(vg);
	if (kx_sram)
		iounmap(kx_sram);
	if (kx_mbox)
		iounmap(kx_mbox);
	return ret;
}

module_init(kxs26gpio_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kx617: one-shot S2MPS26 GPIO 19 (VDDA_2.8V_SUB2) output via ACPM + AP VGPIO");
