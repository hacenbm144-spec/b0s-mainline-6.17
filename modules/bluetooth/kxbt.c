// SPDX-License-Identifier: GPL-2.0
/*
 * kxbt (2026-12-19, hacenbm144): BCM4389 Bluetooth transport for Samsung's Bluetooth HAL on b0s, mainline 6.17.
 *  - releases the USI v2 reset of UART1 (0x10840000), as JeyKul found (his patch 0061), and sets the stock pins
 *  - adds the UART with a runtime overlay -> /dev/ttySACn (samsung_tty, built in)
 *  - rfkill "bcm43xx Bluetooth": BT_REG_ON = S2MPS26 gpio_s17 over ACPM + AP VGPIO, next to WLAN_REG_ON (s18)
 *  - BT_WAKE (gpc8-1) is held high while powered: no Bluetooth low-power mode yet, host wake (gpa0-3) unused
 *  stage=0 (default) only reads and prints, then fails with -EAGAIN. stage=1 installs UART + rfkill (chip stays off).
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/rfkill.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/serial_core.h>
#include <linux/tty.h>
#include <dt-bindings/clock/samsung,exynos2200-cmu.h>
#include "kxbt-ov.h"

static uint stage;
module_param(stage, uint, 0444);

#define UART_PA		0x10840000
#define  USI_CON	0xc4	/* bit0: 1 = UART held in reset (reset value) */
#define  USI_OPTION	0xc8	/* [2:1] = 1: HWACG CLKREQ_ON */
#define GPQ0_PA		0x158500a0	/* pinctrl alive: CON +0 (4 bit/pin), DAT +4, PUD +8 (4 bit), DRV +0xc */
#define GPC8_PA		0x11c30180	/* pinctrl peric2, same layout */
#define VGPIO_PA	0x1582083c	/* SYSREG_ALIVE VGPIO word of gpio_s16..s19: value bit n, enable bit n + 4 */

static void __iomem *uart, *gpq0, *gpc8, *vgpio;
static struct rfkill *rfk;
static struct platform_device *pdev;
static int ovcs_id = -1;
static DEFINE_MUTEX(pwr_lock);

/* ---- ACPM PMIC access, identical to kxpcie: channel 2, sid 1 = S2MPS26 ---- */
#define SRAM_PA		0x02060000
#define SRAM_SZ		0x50000
#define INITDATA	0xF800
#define MBOX_PA		0x15900000
#define CH		2
static void __iomem *sram, *mbox;
static u32 qlen, mlen, tx_rear_o, tx_front_o, tx_base_o, rx_front_o, rx_base_o;
static u8 seq = 32;

static int xfer(u8 sid, u8 bank, u8 reg, bool write, u8 wval, u8 *rval)
{
	void __iomem *txf = sram + rx_front_o, *txb = sram + rx_base_o;
	void __iomem *rxr = sram + tx_rear_o, *rxf = sram + tx_front_o, *rxb = sram + tx_base_o;
	u32 cmd[4] = { 0 }, front, idx, r, f, w0, w1;
	ktime_t to;

	if (++seq >= 64)
		seq = 1;
	cmd[0] = ((u32)seq << 16) | ((u32)bank << 8) | reg;
	cmd[1] = ((u32)(sid & 0xF) << 24) | (write ? (((u32)wval << 8) | 1) : 0);
	cmd[3] = (u32)ktime_to_ms(ktime_get());
	front = readl(txf);
	idx = (front + 1) % qlen;
	__iowrite32_copy(txb + mlen * front, cmd, 4);
	writel(idx, txf);
	writel(BIT(CH) << 16, mbox + 0x08);
	to = ktime_add_ms(ktime_get(), 100);
	do {
		r = readl(rxr);
		f = readl(rxf);
		while (r != f) {
			w0 = readl(rxb + mlen * r);
			w1 = readl(rxb + mlen * r + 4);
			r = (r + 1) % qlen;
			writel(r, rxr);
			if (((w0 >> 16) & 0x3f) == seq) {
				if (rval)
					*rval = (w1 >> 8) & 0xff;
				return (w1 >> 24) & 0xff;
			}
		}
		udelay(20);
	} while (ktime_before(ktime_get(), to));
	return -ETIMEDOUT;
}

static int acpm_init(void)
{
	u32 chans, nch, i;
	void __iomem *c;

	sram = ioremap(SRAM_PA, SRAM_SZ);
	mbox = ioremap(MBOX_PA, 0x1000);
	if (!sram || !mbox)
		return -ENOMEM;
	chans = readl(sram + INITDATA + 8);
	nch = readl(sram + INITDATA + 24);
	if (!chans || chans >= SRAM_SZ || nch > 32 || CH >= nch)
		return -EINVAL;
	for (i = 0; i < nch; i++) {
		c = sram + chans + i * 72;
		if (readl(c) != CH)
			continue;
		rx_front_o = readl(c + 20); rx_base_o = readl(c + 24);
		tx_rear_o = readl(c + 40); tx_front_o = readl(c + 44); tx_base_o = readl(c + 48);
		qlen = readl(c + 52); mlen = readl(c + 56);
		break;
	}
	if (!qlen || qlen > 64 || mlen < 16 || mlen > 64 || rx_base_o >= SRAM_SZ || tx_base_o >= SRAM_SZ)
		return -EINVAL;
	return 0;
}

/* S2MPS26 GPIO block (bank 0x0B): SET 0x12 + pin (bit 6 output enable, [4:3] pull), level 0x0E + pin / 8 */
#define S26_SID		1
#define S26_GPIO	0x0B
#define BT_PIN		17
#define BT_SET		(0x12 + BT_PIN)
#define BT_STAT		(0x0E + BT_PIN / 8)
#define WL_PIN		18

static void show(const char *tag)
{
	u8 set = 0, st = 0;
	int r1 = xfer(S26_SID, S26_GPIO, BT_SET, false, 0, &set);
	int r2 = xfer(S26_SID, S26_GPIO, BT_STAT, false, 0, &st);

	pr_info("kxbt: [%s] BT_REG_ON set=0x%02x (r%d) level=%u WLAN_REG_ON level=%u (r%d) vgpio=0x%08x\n",
		tag, set, r1, (st >> (BT_PIN % 8)) & 1, (st >> (WL_PIN % 8)) & 1, r2, readl(vgpio));
	pr_info("kxbt: [%s] gpq0 CON=%08x DAT=%x PUD=%08x DRV=%08x | gpc8 CON=%08x DAT=%x PUD=%08x\n", tag,
		readl(gpq0), readl(gpq0 + 4), readl(gpq0 + 8), readl(gpq0 + 0xc),
		readl(gpc8), readl(gpc8 + 4), readl(gpc8 + 8));
}

static int bt_on(bool on)
{
	u8 set = 0;
	u32 v;
	int r;

	mutex_lock(&pwr_lock);
	r = xfer(S26_SID, S26_GPIO, BT_SET, false, 0, &set);
	if (r)
		goto out;
	set = (set & ~(3 << 3)) | (1 << 6);		/* pull-disable, output (stock bt-en) */
	r = xfer(S26_SID, S26_GPIO, BT_SET, true, set, NULL);
	if (r)
		goto out;
	/* BT_WAKE first, as Samsung's driver does without LPM */
	v = readl(gpc8 + 4);
	writel(on ? v | BIT(1) : v & ~BIT(1), gpc8 + 4);
	v = readl(vgpio);
	v = on ? v | BIT(BT_PIN % 4) : v & ~BIT(BT_PIN % 4);
	writel(v | BIT(BT_PIN % 4 + 4), vgpio);
	if (on)
		msleep(100);
out:
	mutex_unlock(&pwr_lock);
	pr_info("kxbt: power %s = %d\n", on ? "on" : "off", r);
	show(on ? "on" : "off");
	return r ? -EIO : 0;
}

static int rfk_set_block(void *data, bool blocked)
{
	return bt_on(!blocked);
}

static const struct rfkill_ops rfk_ops = { .set_block = rfk_set_block };

/* real rate of the Bluetooth UART clock, from the running clock driver */
static struct clk *cmu_clk(u32 id)
{
	struct of_phandle_args a = { .args_count = 1, .args = { id } };
	struct clk *c;

	a.np = of_find_compatible_node(NULL, NULL, "samsung,exynos2200-cmu-peric1");
	if (!a.np)
		return ERR_PTR(-ENODEV);
	c = of_clk_get_from_provider(&a);
	of_node_put(a.np);
	return c;
}

static int add_uart(unsigned long rate)
{
	static const u8 mark[4] = { 0xC1, 0x0C, 0xC1, 0x0C };
	u32 be = cpu_to_be32((u32)rate);
	unsigned int i;
	int r;
	u8 *b = kmemdup(kxbt_ov_dtbo, kxbt_ov_dtbo_len, GFP_KERNEL);

	if (!b)
		return -ENOMEM;
	for (i = 0; i + 4 <= kxbt_ov_dtbo_len; i += 4)
		if (!memcmp(b + i, mark, 4))
			break;
	if (i + 4 > kxbt_ov_dtbo_len) {
		kfree(b);
		return -EINVAL;
	}
	memcpy(b + i, &be, 4);
	r = of_overlay_fdt_apply(b, kxbt_ov_dtbo_len, &ovcs_id, NULL);	/* keeps its own copy */
	kfree(b);
	pr_info("kxbt: overlay apply = %d (uart clock %lu Hz)\n", r, rate);
	return r;
}

/*
 * samsung_tty 6.17 caps the rate: uart_get_baud_rate(port, termios, old, 0, 3000000). A 4 Mbaud request silently keeps the
 * old speed while the chip has already switched. Let it program 3 Mbaud, then set the real divisor here.
 */
static struct uart_ops kx_ops;
static void (*orig_termios)(struct uart_port *, struct ktermios *, const struct ktermios *);
static unsigned long uart_rate;

static void kx_set_termios(struct uart_port *port, struct ktermios *t, const struct ktermios *old)
{
	unsigned int want = tty_termios_baud_rate(t), div;
	unsigned long flags;

	if (want <= 3000000 || uart_rate / want < 16) {
		orig_termios(port, t, old);
		return;
	}
	tty_termios_encode_baud_rate(t, 3000000, 3000000);
	orig_termios(port, t, old);
	div = DIV_ROUND_CLOSEST(uart_rate, want);	/* in 1/16 steps of the bit clock */
	uart_port_lock_irqsave(port, &flags);
	writel(div / 16 - 1, uart + 0x28);		/* UBRDIV */
	writel(div & 15, uart + 0x2c);			/* UFRACVAL */
	uart_port_unlock_irqrestore(port, flags);
	tty_termios_encode_baud_rate(t, want, want);
	uart_update_timeout(port, t->c_cflag, want);
	pr_info("kxbt: %u baud, UBRDIV %u UFRACVAL %u UMCON %x UFCON %x\n", want, readl(uart + 0x28), readl(uart + 0x2c),
		readl(uart + 0x0c), readl(uart + 0x08));
}

static int hook_baud(unsigned long rate)
{
	struct device *d = bus_find_device_by_name(&platform_bus_type, NULL, "10840000.serial");
	struct uart_port *port = d ? dev_get_drvdata(d) : NULL;

	if (!port || port->mapbase != UART_PA || !port->ops || !port->ops->set_termios)
		return -ENODEV;
	uart_rate = rate;
	kx_ops = *port->ops;
	orig_termios = kx_ops.set_termios;
	kx_ops.set_termios = kx_set_termios;
	smp_wmb();
	WRITE_ONCE(port->ops, &kx_ops);
	pr_info("kxbt: rates above 3 Mbaud enabled\n");
	return 0;					/* device reference kept: no unload */
}

static void unmap(void)
{
	if (uart) iounmap(uart);
	if (gpq0) iounmap(gpq0);
	if (gpc8) iounmap(gpc8);
	if (vgpio) iounmap(vgpio);
	if (sram) iounmap(sram);
	if (mbox) iounmap(mbox);
}

static int __init kxbt_init(void)
{
	struct clk *uc = NULL, *ip0 = NULL, *mux = NULL;
	unsigned long rate = 0;
	u32 v;
	int r;

	gpq0 = ioremap(GPQ0_PA, 0x10);
	gpc8 = ioremap(GPC8_PA, 0x10);
	vgpio = ioremap(VGPIO_PA, 4);
	uart = ioremap(UART_PA, 0x100);
	if (!gpq0 || !gpc8 || !vgpio || !uart) {
		r = -ENOMEM;
		goto fail;
	}
	r = acpm_init();
	if (r) {
		pr_err("kxbt: ACPM table implausible (%d)\n", r);
		goto fail;
	}
	uc = cmu_clk(CLK_DOUT_PERIC1_UART_BT);
	mux = cmu_clk(CLK_MOUT_PERIC1_UART_BT);
	ip0 = cmu_clk(CLK_MOUT_PERIC1_IP0_USER);
	if (IS_ERR(uc) || IS_ERR(mux) || IS_ERR(ip0)) {
		pr_err("kxbt: no CMU_PERIC1 clocks (%pe %pe %pe)\n", uc, mux, ip0);
		r = -ENODEV;
		goto fail;
	}
	rate = clk_get_rate(uc);
	pr_info("kxbt: stage %u, uart_bt %lu Hz, mux %lu Hz, ip0_user %lu Hz\n", stage, rate, clk_get_rate(mux),
		clk_get_rate(ip0));
	show("init");
	if (stage == 2) {		/* only the baud fix, for a UART that is already there (kxbt2.ko) */
		r = hook_baud(rate);
		if (r)
			goto fail;
		return 0;
	}
	if (!stage) {
		r = -EAGAIN;		/* read-only pass: never stays loaded */
		goto fail;
	}

	r = clk_prepare_enable(uc);
	if (r)
		goto fail;
	if (rate < 64000000) {		/* 4 Mbaud needs 16x: leave the oscillator for the IP0 clock */
		r = clk_set_parent(mux, ip0);
		rate = clk_get_rate(uc);
		pr_info("kxbt: uart_bt moved to ip0_user = %d, now %lu Hz\n", r, rate);
	}

	/* stock pins: CTS/RTS/TX function 2 pull-up, RX no pull; BT_WAKE output low, no pull */
	writel((readl(gpq0 + 8) & ~0xffff) | 0x3330, gpq0 + 8);
	writel((readl(gpq0) & ~0xffff) | 0x2222, gpq0);
	writel(readl(gpc8 + 4) & ~BIT(1), gpc8 + 4);
	writel(readl(gpc8 + 8) & ~0xf0, gpc8 + 8);
	writel((readl(gpc8) & ~0xf0) | 0x10, gpc8);

	/* UART out of the USI reset before samsung_tty probes, or its register writes are lost */
	v = readl(uart + USI_CON);
	writel(0, uart + USI_CON);
	udelay(1);
	writel(BIT(1), uart + USI_OPTION);
	pr_info("kxbt: USI_CON %x -> %x, OPTION %x\n", v, readl(uart + USI_CON), readl(uart + USI_OPTION));

	r = add_uart(rate);
	if (r)
		goto fail_clk;
	r = hook_baud(rate);
	if (r)
		pr_warn("kxbt: baud hook failed (%d), 3 Mbaud maximum\n", r);

	pdev = platform_device_register_simple("kxbt", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		r = PTR_ERR(pdev);
		pdev = NULL;
		goto fail_ov;
	}
	rfk = rfkill_alloc("bcm43xx Bluetooth", &pdev->dev, RFKILL_TYPE_BLUETOOTH, &rfk_ops, NULL);
	if (!rfk) {
		r = -ENOMEM;
		goto fail_pdev;
	}
	rfkill_init_sw_state(rfk, true);	/* blocked = chip off until the HAL unblocks it */
	r = rfkill_register(rfk);
	if (r) {
		rfkill_destroy(rfk);
		goto fail_pdev;
	}
	show("ready");
	return 0;

fail_pdev:
	platform_device_unregister(pdev);
fail_ov:
	of_overlay_remove(&ovcs_id);
fail_clk:
	clk_disable_unprepare(uc);
fail:
	unmap();
	return r;
}

/* no module_exit: samsung_tty ports and a live HAL must not lose the UART under them; reboot to unload */
module_init(kxbt_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("b0s 6.17: BCM4389 Bluetooth UART overlay + BT_REG_ON rfkill");
