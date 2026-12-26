// SPDX-License-Identifier: GPL-2.0
/*
 * kx617 kxcamacpmreg: camera OIS/AF rails on the S2MPS26 sub-PMIC, as real regulators, switched over ACPM.
 *   VDDAFOIS_3.0V_SUB2    = S2MPS26 LDO14 (CTRL 0xE9)
 *   VDDA_AF_OIS_3.0V_SUB2 = S2MPS26 LDO15 (CTRL 0xEA)
 * ACPM ch2, SID 1, bank 5. Writes ONLY EN[7:6] of 0xE9/0xEA and only after:
 *   - bank check: LDO16 (vdd33_usb, 0xEB) enabled with vsel 0x30..0x3C (reads 0xF4 on 6.17)
 *   - per-LDO vsel 0x30 (3.0 V, 5.10 value) or 0x28 (2.8 V reset code); registered at that voltage, never changed
 * No SMC, no voltage writes.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

#define KX_COMPAT		"samsung,b0s-kexec-boot"
#define ACPM_INITDATA		0xF800
#define ACPM_MBOX_INTGR0	0x08
#define ACPM_CHAN_STRIDE	72
#define ACPM_SEQ_SHIFT		16
#define ACPM_SEQ_MASK		0x3f
#define S26_SID			1
#define S26_BANK		5
#define S26_EN_MASK		0xC0
#define S26_EN_ON		0xC0

static void __iomem *kx_sram, *kx_mbox;
static resource_size_t kx_sram_sz;
static u8 kx_seq = 40;
static DEFINE_MUTEX(kx_lock);
/* kx617 fix_acpmretry */
static bool kx_echo;	/* firmware echoes bank/reg in reply w[0][15:0] (checked at init) */
static u32 kx_lastw[4];
#define KX_TRIES	4
struct kx_chan { void __iomem *tx_front, *tx_base, *rx_read, *rx_write, *rx_base; u32 id, len, size; };
static struct kx_chan ch;
static struct platform_device *kx_pdev;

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
			if (((w[0] >> ACPM_SEQ_SHIFT) & ACPM_SEQ_MASK) == kx_seq &&
			    (!kx_echo || (w[0] & 0xffff) == (cmd[0] & 0xffff))) {
				memcpy(kx_lastw, w, sizeof(w));
				if (rp)
					memcpy(rp, w, sizeof(w));
				return 0;
			}
		}
		udelay(20);
	}
	return -ETIMEDOUT;
}

static int s26_rd(u8 reg, u8 *out)
{
	u32 cmd[4] = { ((u32)S26_BANK << 8) | reg, (u32)S26_SID << 24, 0, 0 };
	u32 rp[4] = { 0 };
	int ret;

	int t;

	mutex_lock(&kx_lock);
	for (t = 0; t < KX_TRIES; t++) {
		ret = kx_xfer(cmd, rp);
		if (!ret)
			break;
		pr_warn_ratelimited("kxcamacpmreg: rd %02x try %d timed out (ch2 shared), retrying\n", reg, t);
	}
	mutex_unlock(&kx_lock);
	*out = (rp[1] >> 8) & 0xff;
	return ret;
}

static int s26_wr(u8 reg, u8 val)
{
	u32 cmd[4] = { ((u32)S26_BANK << 8) | reg, ((u32)S26_SID << 24) | ((u32)val << 8) | 1, 0, 0 };
	u32 rp[4] = { 0 };
	int ret;

	int t;

	if (reg != 0xE9 && reg != 0xEA)
		return -EPERM;
	mutex_lock(&kx_lock);
	for (t = 0; t < KX_TRIES; t++) {
		ret = kx_xfer(cmd, rp);
		if (!ret)
			break;
		pr_warn_ratelimited("kxcamacpmreg: wr %02x=%02x try %d timed out (ch2 shared), retrying\n", reg, val, t);
	}
	mutex_unlock(&kx_lock);
	return ret;
}

static u8 kx_vsel[2];	/* vsel seen at registration; never written by this module */

static int kx_set_en(struct regulator_dev *rdev, bool on)
{
	u8 reg = rdev->desc->enable_reg, v;
	int ret = s26_rd(reg, &v);

	if (ret)
		return ret;
	if ((v & 0x3F) != kx_vsel[rdev->desc->id])
		return -EIO;	/* voltage changed under us: refuse */
	v = (v & ~S26_EN_MASK) | (on ? S26_EN_ON : 0);
	ret = s26_wr(reg, v);
	if (ret) {	/* reply may have been swallowed by another ch2 user: check what the PMIC has */
		u8 chk;

		if (!s26_rd(reg, &chk) && (chk & S26_EN_MASK) == (v & S26_EN_MASK)) {
			pr_warn("kxcamacpmreg: %s: write reply lost but CTRL %02x is right, ok\n", rdev->desc->name, chk);
			ret = 0;
		}
	}
	if (!ret && on)
		usleep_range(1000, 1500);
	return ret;
}

static int kx_enable(struct regulator_dev *rdev) { return kx_set_en(rdev, true); }
static int kx_disable(struct regulator_dev *rdev) { return kx_set_en(rdev, false); }
static int kx_is_enabled(struct regulator_dev *rdev)
{
	u8 v;
	int ret = s26_rd(rdev->desc->enable_reg, &v);

	return ret ? ret : !!(v & S26_EN_MASK);
}

static const struct regulator_ops kx_ops = {
	.enable = kx_enable,
	.disable = kx_disable,
	.is_enabled = kx_is_enabled,
	.list_voltage = regulator_list_voltage_linear,
};

static struct regulator_desc kx_desc[] = {
	{ .name = "VDDAFOIS_3.0V_SUB2", .id = 0, .ops = &kx_ops, .type = REGULATOR_VOLTAGE, .owner = THIS_MODULE,
	  .n_voltages = 1, .min_uV = 3000000, .enable_reg = 0xE9 },
	{ .name = "VDDA_AF_OIS_3.0V_SUB2", .id = 1, .ops = &kx_ops, .type = REGULATOR_VOLTAGE, .owner = THIS_MODULE,
	  .n_voltages = 1, .min_uV = 3000000, .enable_reg = 0xEA },
};

static struct regulator_init_data kx_init[2];

static int __init kxcamacpmreg_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, KX_COMPAT);
	u8 v16, v;
	int ret = -ENODEV, i, n = 0;

	if (np) {
		kx_sram = kx_map(np, "acpm-sram", &kx_sram_sz);
		kx_mbox = kx_map(np, "apm-mbox", NULL);
		of_node_put(np);
	}
	if (!kx_sram || !kx_mbox)
		goto fail;
	ret = kx_chan_fill(2);
	if (ret)
		goto fail;
	/* bank sanity: LDO16 (vdd33_usb) is on and in the 3.0-3.3 V code range (reads 0xF4 = on, 3.1 V) */
	ret = s26_rd(0xEB, &v16);
	kx_echo = !ret && (kx_lastw[0] & 0xffff) == ((S26_BANK << 8) | 0xEB);
	pr_info("kxcamacpmreg: fix_acpmretry reply w0 %08x w1 %08x -> bank/reg echo %s\n",
		kx_lastw[0], kx_lastw[1], kx_echo ? "yes (matched)" : "no (seq only)");
	if (ret || !(v16 & S26_EN_MASK) || (v16 & 0x3F) < 0x30 || (v16 & 0x3F) > 0x3C) {
		pr_err("kxcamacpmreg: bank check failed (LDO16 CTRL %02x, ret %d), refusing\n", v16, ret);
		ret = -EIO;
		goto fail;
	}
	kx_pdev = platform_device_register_simple("kxcamacpmreg", -1, NULL, 0);
	if (IS_ERR(kx_pdev)) {
		ret = PTR_ERR(kx_pdev);
		kx_pdev = NULL;
		goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(kx_desc); i++) {
		struct regulator_config cfg = { };
		struct regulator_dev *rdev;

		/* 5.10 programs 3.0 V (0x30); 6.17 may leave LDO15 at its 2.8 V reset code (0x28). Register the
		 * rail at whatever of these two it has, without writing the voltage. */
		if (s26_rd(kx_desc[i].enable_reg, &v) || ((v & 0x3F) != 0x30 && (v & 0x3F) != 0x28)) {
			pr_err("kxcamacpmreg: %s CTRL %02x unexpected vsel, skipped\n", kx_desc[i].name, v);
			continue;
		}
		kx_vsel[i] = v & 0x3F;
		kx_desc[i].min_uV = 1800000 + kx_vsel[i] * 25000;
		kx_init[i].constraints.name = kx_desc[i].name;
		kx_init[i].constraints.min_uV = kx_desc[i].min_uV;
		kx_init[i].constraints.max_uV = kx_desc[i].min_uV;
		kx_init[i].constraints.valid_ops_mask = REGULATOR_CHANGE_STATUS;
		cfg.dev = &kx_pdev->dev;
		cfg.init_data = &kx_init[i];
		rdev = devm_regulator_register(&kx_pdev->dev, &kx_desc[i], &cfg);
		if (IS_ERR(rdev)) {
			pr_err("kxcamacpmreg: %s register failed %ld\n", kx_desc[i].name, PTR_ERR(rdev));
			continue;
		}
		pr_info("kxcamacpmreg: %s registered (CTRL %02x)\n", kx_desc[i].name, v);
		n++;
	}
	pr_info("kxcamacpmreg: LDO16 check %02x ok, %d regulators\n", v16, n);
	return 0;
fail:
	if (kx_sram)
		iounmap(kx_sram);
	if (kx_mbox)
		iounmap(kx_mbox);
	return ret;
}

static void __exit kxcamacpmreg_exit(void)
{
	if (kx_pdev)
		platform_device_unregister(kx_pdev);
	iounmap(kx_sram);
	iounmap(kx_mbox);
}

module_init(kxcamacpmreg_init);
module_exit(kxcamacpmreg_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("kx617: camera OIS/AF rails on S2MPS26 LDO14/15 via ACPM (enable bits only)");
