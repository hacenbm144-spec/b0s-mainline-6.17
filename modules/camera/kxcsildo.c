// SPDX-License-Identifier: GPL-2.0
/*
 * kx617 kxcsildo: MIPI CSI PHY analog rails like 5.10 (regulator-always-on there):
 *   AVDD_CSI_0P85 = S2MPS26 LDO7  (SID 1, bank 5, CTRL 0xD8)
 *   AVDD_CSI_1P2  = S2MPS25 LDO10 (SID 0, bank 5, CTRL 0xBE)
 * 6.17 leaves both in EN mode 01 (VGPIO/PWREN controlled, CTRL 0x52). on=1 sets EN[7:6] = 11 (always on),
 * on=0 restores 01. Only these two registers, only the EN bits, only from the expected 0x52 / 0xD2 values.
 * One-shot (returns -EAGAIN).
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

static int on = 1;
module_param(on, int, 0444);

static void __iomem *kx_sram, *kx_mbox;
static resource_size_t kx_sram_sz;
static u8 kx_seq = 20;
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
				memcpy(rp, w, sizeof(w));
				return 0;
			}
		}
		udelay(20);
	}
	return -ETIMEDOUT;
}

static int rd(u8 sid, u8 reg, u8 *v)
{
	u32 cmd[4] = { (5 << 8) | reg, (u32)sid << 24, 0, 0 }, rp[4] = { 0 };
	int ret = kx_xfer(cmd, rp);

	*v = (rp[1] >> 8) & 0xff;
	return ret;
}

static int wr(u8 sid, u8 reg, u8 v)
{
	u32 cmd[4] = { (5 << 8) | reg, ((u32)sid << 24) | ((u32)v << 8) | 1, 0, 0 }, rp[4] = { 0 };

	if (!((sid == 1 && reg == 0xD8) || (sid == 0 && reg == 0xBE)))
		return -EPERM;
	return kx_xfer(cmd, rp);
}

static void one(const char *name, u8 sid, u8 reg)
{
	u8 v, n;
	u8 want_from = on ? 0x52 : 0xD2;

	if (rd(sid, reg, &v)) {
		pr_err("kxcsildo: %s read failed\n", name);
		return;
	}
	if (v != want_from) {
		pr_info("kxcsildo: %s CTRL %02x (expected %02x), left alone\n", name, v, want_from);
		return;
	}
	n = (v & 0x3f) | (on ? 0xC0 : 0x40);
	wr(sid, reg, n);
	usleep_range(500, 600);
	rd(sid, reg, &v);
	pr_info("kxcsildo: %s CTRL %02x -> %02x (now %02x)\n", name, want_from, n, v);
}

static int __init kxcsildo_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, KX_COMPAT);

	if (np) {
		kx_sram = kx_map(np, "acpm-sram", &kx_sram_sz);
		kx_mbox = kx_map(np, "apm-mbox", NULL);
		of_node_put(np);
	}
	if (kx_sram && kx_mbox && !kx_chan_fill(2)) {
		one("AVDD_CSI_0P85 (S2MPS26 LDO7)", 1, 0xD8);
		one("AVDD_CSI_1P2 (S2MPS25 LDO10)", 0, 0xBE);
	}
	if (kx_sram)
		iounmap(kx_sram);
	if (kx_mbox)
		iounmap(kx_mbox);
	return -EAGAIN;
}
module_init(kxcsildo_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kx617: MIPI CSI PHY rails always-on like 5.10 (EN bits only)");
