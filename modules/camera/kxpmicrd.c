// SPDX-License-Identifier: GPL-2.0
/*
 * kx617 kxpmicrd: READ-ONLY main-PMIC register reader over ACPM ch2. One-shot (returns -EAGAIN).
 *   insmod kxpmicrd.ko regs=1:5:d8,1:5:d9,0:5:be,0:5:bf      (sid:bank:reg, hex)
 * No write path exists in this module.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/slab.h>

#define KX_COMPAT		"samsung,b0s-kexec-boot"
#define ACPM_INITDATA		0xF800
#define ACPM_MBOX_INTGR0	0x08
#define ACPM_CHAN_STRIDE	72
#define ACPM_SEQ_SHIFT		16
#define ACPM_SEQ_MASK		0x3f

static char *regs = "";
module_param(regs, charp, 0444);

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
				memcpy(rp, w, sizeof(w));
				return 0;
			}
		}
		udelay(20);
	}
	return -ETIMEDOUT;
}

static int __init kxpmicrd_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, KX_COMPAT);
	char *buf, *p, *tok;
	int ret = -ENODEV;

	if (np) {
		kx_sram = kx_map(np, "acpm-sram", &kx_sram_sz);
		kx_mbox = kx_map(np, "apm-mbox", NULL);
		of_node_put(np);
	}
	if (!kx_sram || !kx_mbox || kx_chan_fill(2))
		goto out;
	buf = kstrdup(regs, GFP_KERNEL);
	for (p = buf; p && (tok = strsep(&p, ",")) != NULL;) {
		unsigned int sid, bank, reg;
		u32 cmd[4] = { 0 }, rp[4] = { 0 };

		if (sscanf(tok, "%x:%x:%x", &sid, &bank, &reg) != 3)
			continue;
		cmd[0] = ((bank & 0xf) << 8) | (reg & 0xff);
		cmd[1] = (sid & 0xff) << 24;		/* func 0 = read */
		ret = kx_xfer(cmd, rp);
		pr_info("kxpmicrd: sid %x bank %x reg %02x = %02x (ret %d)\n", sid, bank, reg, (rp[1] >> 8) & 0xff, ret);
	}
	kfree(buf);
	ret = -EAGAIN;
out:
	if (kx_sram)
		iounmap(kx_sram);
	if (kx_mbox)
		iounmap(kx_mbox);
	return ret;
}
module_init(kxpmicrd_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kx617: read-only PMIC register reader over ACPM");
