// SPDX-License-Identifier: GPL-2.0
/*
 * kxpoweroff v2 (2026-11-17, hacenbm144) - real power-off for the b0s (Exynos 2200) on mainline 6.17.
 *
 * v1 only drove PS_HOLD low. night2 (2026-11-16 00:45) proved power was cut ("kxpoweroff: PS_HOLD low" is the last
 * pstore line), but the phone powered itself on again ~1 min later and drained 83 -> 37 % overnight.
 *
 * v2 follows the device's own power-off, read from the slot-A vendor modules (ref510 vendor_dlkm, disassembled):
 *   sec_reboot.ko sec_power_off():
 *     1. exynos_reboot_ops PMIC workarounds - on this phone only s2mps25-regulator.ko registers one (seq_wa):
 *        s2mps25_power_off_seq_wa = exynos_acpm_write_reg(sid 5, type 2, 0x15, 0x0F); udelay 1000 x 1 ms;
 *                                   exynos_acpm_write_reg(5, 2, 0x0E, 0x04); exynos_acpm_write_reg(5, 2, 0x40, 0x10)
 *        (DCXO power-off sequence)
 *     2. socinfo / power-key log, sec_power_off_notifier_list (not ported)
 *     3. loop until the power key is released (not ported: the key is not held in a shell/UI power-off)
 *     4. exynos_acpm_reboot() = ACPM IPC on the ACPM core channel with cmd[0] = BIT(22) (ACPM_IPC_PROTOCOL_STOP,
 *        from exynos_acpm.ko: mov w9,#0x400000 / check_id 0x16). NOT bit 27 (0x8000000 = STOP_WDT = forced APM WDT reset).
 *     5. PS_HOLD low: PMU 0x15860000 + 0x30c, clear bit 8 ("Set PS_HOLD Low.")
 * ACPM transport = the proven kx-b0s-boot/kxg3d SRAM ring: initdata +0xF800, channel table (72-byte entries), TX slot
 * + mailbox doorbell BIT(ch)<<16 at +0x08, reply matched by sequence (cmd[0] bits 21:16). PMIC write encoding
 * (confirmed earlier from exynos_acpm.ko): cmd[0] = bank<<8 | reg, cmd[1] = sid<<24 | val<<8 | 1.
 * Channels from the vendor DT: s2mps25mfd = 2 (PMIC), acpm = 4 (core).
 *
 * Nothing here runs before power-off. stock=0 -> v1 behaviour (PS_HOLD only).
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/reboot.h>

#define KX_PMU_BASE		0x15860000
#define KX_PS_HOLD_CONTROL	0x030c
#define KX_PS_HOLD_DATA		BIT(8)

#define KX_COMPAT		"samsung,b0s-kexec-boot"
#define ACPM_INITDATA		0xF800
#define ACPM_MBOX_INTGR0	0x08
#define ACPM_CHAN_STRIDE	72
#define ACPM_SEQ_SHIFT		16
#define ACPM_SEQ_MASK		0x3f
#define KX_CH_PMIC		2
#define KX_CH_CORE		4
#define ACPM_PROTOCOL_STOP	BIT(22)		/* exynos_acpm.ko acpm_enter_wfi / exynos_acpm_reboot */

static bool stock = true;
module_param(stock, bool, 0644);
MODULE_PARM_DESC(stock, "run the 5.10 power-off steps (DCXO sequence + ACPM STOP) before PS_HOLD (default 1)");

static void __iomem *kx_pmu, *kx_sram, *kx_mbox;
static resource_size_t kx_sram_sz;
static struct sys_off_handler *kx_soh;
static u8 kx_seq = 50;

struct kx_chan { void __iomem *tx_front, *tx_base, *rx_read, *rx_write, *rx_base; u32 id, len, size; };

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

static int kx_chan_fill(u32 id, struct kx_chan *ch)
{
	u32 chans = readl(kx_sram + ACPM_INITDATA + 8), nch = readl(kx_sram + ACPM_INITDATA + 24), i;

	if (!chans || chans >= kx_sram_sz || !nch || nch > 32)
		return -EIO;
	for (i = 0; i < nch; i++) {
		void __iomem *c = kx_sram + chans + i * ACPM_CHAN_STRIDE;

		if (readl(c) != id)
			continue;
		ch->tx_front = kx_sram + readl(c + 20);
		ch->tx_base = kx_sram + readl(c + 24);
		ch->rx_read = kx_sram + readl(c + 40);
		ch->rx_write = kx_sram + readl(c + 44);
		ch->rx_base = kx_sram + readl(c + 48);
		ch->id = id;
		ch->len = readl(c + 52);
		ch->size = readl(c + 56);
		return (!ch->len || ch->len > 64 || ch->size < 16 || ch->size > 64) ? -EIO : 0;
	}
	return -ENOENT;
}

/* one transaction, reply matched by sequence; busy-waits (power-off context) */
static int kx_xfer(struct kx_chan *ch, u32 *cmd, u32 *rp)
{
	u32 front, r, f, w[4];
	int i, n;

	if (++kx_seq > ACPM_SEQ_MASK)
		kx_seq = 1;
	cmd[0] = (cmd[0] & ~(ACPM_SEQ_MASK << ACPM_SEQ_SHIFT)) | ((u32)kx_seq << ACPM_SEQ_SHIFT);
	front = readl(ch->tx_front);
	__iowrite32_copy(ch->tx_base + ch->size * front, cmd, 4);
	writel((front + 1) % ch->len, ch->tx_front);
	writel(BIT(ch->id) << 16, kx_mbox + ACPM_MBOX_INTGR0);
	for (n = 0; n < 5000; n++) {		/* 100 ms */
		r = readl(ch->rx_read);
		f = readl(ch->rx_write);
		while (r != f) {
			for (i = 0; i < 4; i++)
				w[i] = readl(ch->rx_base + ch->size * r + 4 * i);
			r = (r + 1) % ch->len;
			writel(r, ch->rx_read);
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

static int kx_pmic_write(struct kx_chan *ch, u8 sid, u8 bank, u8 reg, u8 val)
{
	u32 cmd[4] = { ((u32)bank << 8) | reg, ((u32)sid << 24) | ((u32)val << 8) | 1, 0, 0 }, rp[4] = { 0 };
	int ret = kx_xfer(ch, cmd, rp);

	pr_emerg("kxpoweroff: PMIC sid %u bank %u reg 0x%02x <- 0x%02x: ret %d reply %08x %08x\n", sid, bank, reg, val, ret,
		 rp[0], rp[1]);
	return ret;
}

static void kx_stock_steps(void)
{
	struct kx_chan pmic, core;
	u32 cmd[4] = { ACPM_PROTOCOL_STOP, 0, 0, 0 }, rp[4] = { 0 };
	int i, ret;

	if (!kx_sram || !kx_mbox) {
		pr_emerg("kxpoweroff: no ACPM SRAM/mailbox mapping, PS_HOLD only\n");
		return;
	}
	/* 1. DCXO power-off sequence (s2mps25_power_off_seq_wa) */
	if (!kx_chan_fill(KX_CH_PMIC, &pmic)) {
		if (!kx_pmic_write(&pmic, 5, 2, 0x15, 0x0F)) {
			for (i = 0; i < 1000; i++)
				udelay(1000);
			if (!kx_pmic_write(&pmic, 5, 2, 0x0E, 0x04))
				kx_pmic_write(&pmic, 5, 2, 0x40, 0x10);
		}
	} else {
		pr_emerg("kxpoweroff: PMIC channel %d not found\n", KX_CH_PMIC);
	}
	/* 4. ACPM STOP (exynos_acpm_reboot -> acpm_enter_wfi) */
	if (!kx_chan_fill(KX_CH_CORE, &core)) {
		ret = kx_xfer(&core, cmd, rp);
		pr_emerg("kxpoweroff: ACPM STOP (bit22) on ch%d: ret %d reply %08x %08x\n", KX_CH_CORE, ret, rp[0], rp[1]);
	} else {
		pr_emerg("kxpoweroff: ACPM core channel %d not found\n", KX_CH_CORE);
	}
}

static int kx_power_off(struct sys_off_data *data)
{
	int i;

	if (stock)
		kx_stock_steps();
	pr_emerg("kxpoweroff: PS_HOLD low (PS_HOLD_CONTROL %08x)\n", readl(kx_pmu + KX_PS_HOLD_CONTROL));
	for (i = 0; i < 5; i++) {
		writel(readl(kx_pmu + KX_PS_HOLD_CONTROL) & ~KX_PS_HOLD_DATA, kx_pmu + KX_PS_HOLD_CONTROL);
		mdelay(1000);
		pr_emerg("kxpoweroff: still running after PS_HOLD low (try %d, %08x)\n", i + 1,
			 readl(kx_pmu + KX_PS_HOLD_CONTROL));
	}
	return NOTIFY_DONE;
}

static int __init kxpoweroff_init(void)
{
	struct device_node *np;

	kx_pmu = ioremap(KX_PMU_BASE, 0x1000);
	if (!kx_pmu)
		return -ENOMEM;
	np = of_find_compatible_node(NULL, NULL, KX_COMPAT);
	if (np) {
		kx_sram = kx_map(np, "acpm-sram", &kx_sram_sz);
		kx_mbox = kx_map(np, "apm-mbox", NULL);
		of_node_put(np);
	}
	kx_soh = register_sys_off_handler(SYS_OFF_MODE_POWER_OFF, SYS_OFF_PRIO_HIGH, kx_power_off, NULL);
	if (IS_ERR(kx_soh)) {
		iounmap(kx_pmu);
		return PTR_ERR(kx_soh);
	}
	pr_info("kxpoweroff v2: registered (PS_HOLD_CONTROL %08x, acpm sram %s mbox %s, stock=%d)\n",
		readl(kx_pmu + KX_PS_HOLD_CONTROL), kx_sram ? "ok" : "MISSING", kx_mbox ? "ok" : "MISSING", stock);
	return 0;
}

static void __exit kxpoweroff_exit(void)
{
	unregister_sys_off_handler(kx_soh);
	if (kx_sram)
		iounmap(kx_sram);
	if (kx_mbox)
		iounmap(kx_mbox);
	iounmap(kx_pmu);
}

module_init(kxpoweroff_init);
module_exit(kxpoweroff_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("hacenbm144");
MODULE_DESCRIPTION("kx617 kxpoweroff v2: Exynos 2200 power-off as sec_power_off (DCXO seq, ACPM STOP, PS_HOLD low)");
