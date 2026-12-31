// SPDX-License-Identifier: GPL-2.0
/*
 * kxwifil1 (6.17): PCIe link power states for the BCM4389 Wi-Fi chip, after Samsung's 5.10 exynos_pcie_config_l1ss_bcm_wifi() /
 * exynos_pcie_set_l1ss_wifi(). mode: 0 = off (as our kxpcie leaves it), 1 = L1 only, 2 = L1 + L1.1/L1.2 (as 5.10).
 * stat: reads the link state 2000 times and counts L0 (0x11) / L0s (0x12,0x13) / L1 (0x14).
 * The settings are lost when the link is trained again (Wi-Fi off and on): a check puts them back.
 * v2: while Wi-Fi moves more than fast_kb KiB/s the link stays awake (full speed), after hold seconds of quiet it may rest again.
 * The once-a-second check uses a deferrable timer: it never wakes a sleeping processor.
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <net/net_namespace.h>

#define EP_LNKCTL	0xBC
#define EP_L1SS_CTL1	0x248
#define EP_L1SS_CTL2	0x24C
#define RC_LNKCTL	0x80
#define RC_DEVCTL2	0x98
#define RC_L1SS_CTL1	0x158
#define RC_L1SS_CTL2	0x15C

static struct pci_dev *rc, *ep;
static void __iomem *elbi;
static int mode;
static unsigned int applied, fasts;
static int fast_kb = 700;	/* 0 = never stay awake for traffic */
module_param(fast_kb, int, 0644);
static int hold = 3;
module_param(hold, int, 0644);
static bool fast;
static u64 last_b;
static unsigned long last_j, quiet_j;
static DEFINE_MUTEX(lk);

static u32 rd(struct pci_dev *d, int o) { u32 v = ~0u; pci_read_config_dword(d, o, &v); return v; }

/* 16-bit control register: the upper half is status with write-one-to-clear bits */
static void lnk(struct pci_dev *d, int o, u16 clr, u16 set)
{
	u16 v = 0xffff;

	pci_read_config_word(d, o, &v);
	if (v != 0xffff)
		pci_write_config_word(d, o, (v & ~clr) | set);
}

/* Samsung switches the block's automatic clock gating (Q-channels) on after the link is up; kxpcie leaves it off as during training */
static int qch;
static void qch_put(void)
{
	writel(qch ? 0x577 : 0x0, elbi + 0x3A8);
	writel(qch ? 0x0 : 0x2, elbi + 0xD5C);
}

static bool alive(void)
{
	u32 s = readl(elbi + 0x2C8) & 0x3f;

	return s >= 0x11 && s <= 0x14 && ep->current_state == PCI_D0 && rd(ep, 0) == 0x444114e4;
}

static int apply(int m)
{
	if (!alive())
		return -ENOLINK;
	/* off first: end point, then root port */
	lnk(ep, EP_LNKCTL, 3, 0);
	lnk(rc, RC_LNKCTL, 3, 0);
	pci_write_config_dword(ep, EP_L1SS_CTL1, rd(ep, EP_L1SS_CTL1) & ~0xfu);
	pci_write_config_dword(rc, RC_L1SS_CTL1, rd(rc, RC_L1SS_CTL1) & ~0xfu);
	if (!m)
		return 0;
	if (m >= 2) {
		pci_write_config_dword(ep, EP_L1SS_CTL2, 0x69);		/* T_power_on 130 us */
		pci_write_config_dword(ep, 0x1B4, 0x10031003);		/* LTR 3 ms */
		pci_write_config_dword(ep, 0xD4, rd(ep, 0xD4) | BIT(10));
		pci_write_config_dword(rc, RC_L1SS_CTL2, 0x69);
		pci_write_config_word(rc, RC_DEVCTL2, 0x0402);		/* LTR on, completion timeout as kxpcie sets it */
		pci_write_config_dword(rc, RC_L1SS_CTL1, (0x40a0u << 16) | (0x46 << 8) | 0xf);
	}
	lnk(rc, RC_LNKCTL, 3, BIT(6) | 2);
	if (m >= 2)
		pci_write_config_dword(ep, EP_L1SS_CTL1, (rd(ep, EP_L1SS_CTL1) & 0xffffu) | (0xa << 8) | 0xf | (0x40a0u << 16));
	lnk(ep, EP_LNKCTL, 3, (m >= 2 ? BIT(8) : 0) | BIT(6) | 2);
	qch_put();
	applied++;
	return 0;
}

static int qch_set(const char *val, const struct kernel_param *kp)
{
	int m, e = kstrtoint(val, 0, &m);

	if (e)
		return e;
	mutex_lock(&lk);
	qch = !!m;
	if (elbi && alive())
		qch_put();
	mutex_unlock(&lk);
	return 0;
}
static int qch_get(char *b, const struct kernel_param *kp)
{
	return sysfs_emit(b, "%d (%08x %08x)\n", qch, elbi ? readl(elbi + 0x3A8) : 0, elbi ? readl(elbi + 0xD5C) : 0);
}
static const struct kernel_param_ops qch_ops = { .set = qch_set, .get = qch_get };
module_param_cb(qch, &qch_ops, NULL, 0644);

static void chk_fn(struct work_struct *w);
static struct delayed_work chk;

/* KiB/s over wlan0 since the last look */
static u32 rate(void)
{
	struct net_device *nd = dev_get_by_name(&init_net, "wlan0");
	struct rtnl_link_stats64 st;
	unsigned long dj = max(jiffies - last_j, 1UL);
	u64 b, d;

	if (!nd)
		return 0;
	dev_get_stats(nd, &st);
	dev_put(nd);
	b = st.rx_bytes + st.tx_bytes;
	d = b >= last_b ? b - last_b : 0;
	last_b = b;
	last_j = jiffies;
	return (u32)(d * HZ / dj >> 10);
}

static void chk_fn(struct work_struct *w)
{
	u32 kb = rate();

	mutex_lock(&lk);
	if (mode && alive()) {
		bool want = fast_kb && kb >= fast_kb;

		if (want)
			quiet_j = jiffies + hold * HZ;
		else if (fast && time_before(jiffies, quiet_j))
			want = true;
		if (mode >= 2 && (rd(rc, RC_L1SS_CTL1) & rd(ep, EP_L1SS_CTL1) & 0xf) != 0xf) {
			fast = false;
			apply(mode);
		} else if (want && !fast) {
			lnk(ep, EP_LNKCTL, 3, 0);
			lnk(rc, RC_LNKCTL, 3, 0);
			fast = true;
			fasts++;
		} else if (!want && (fast || (rd(ep, EP_LNKCTL) & 3) != 2 || (rd(rc, RC_LNKCTL) & 3) != 2)) {
			lnk(rc, RC_LNKCTL, 3, BIT(6) | 2);
			lnk(ep, EP_LNKCTL, 3, BIT(6) | 2);
			fast = false;
		}
	}
	mutex_unlock(&lk);
	if (mode)
		queue_delayed_work(system_power_efficient_wq, &chk, HZ);
}

static int mode_set(const char *val, const struct kernel_param *kp)
{
	int m, r = kstrtoint(val, 0, &m);

	if (r || m < 0 || m > 2)
		return -EINVAL;
	if (!elbi) {
		mode = m;
		return 0;
	}
	mutex_lock(&lk);
	r = apply(m);
	mode = m;
	fast = false;
	mutex_unlock(&lk);
	pr_info("kxwifil1: mode %d ret %d | RC lnk %08x l1ss %08x/%08x | EP lnk %08x l1ss %08x/%08x\n", m, r, rd(rc, RC_LNKCTL),
		rd(rc, RC_L1SS_CTL1), rd(rc, RC_L1SS_CTL2), rd(ep, EP_LNKCTL), rd(ep, EP_L1SS_CTL1), rd(ep, EP_L1SS_CTL2));
	if (m)
		mod_delayed_work(system_power_efficient_wq, &chk, HZ);
	return m && r != -ENOLINK ? r : 0;
}
static int mode_get(char *b, const struct kernel_param *kp) { return sysfs_emit(b, "%d\n", mode); }
static const struct kernel_param_ops mode_ops = { .set = mode_set, .get = mode_get };
module_param_cb(mode, &mode_ops, NULL, 0644);

static int stat_get(char *b, const struct kernel_param *kp)
{
	int i, l0 = 0, l0s = 0, l1 = 0, o = 0;
	u32 last = 0;

	if (!elbi)
		return -ENODEV;
	for (i = 0; i < 2000; i++) {
		last = readl(elbi + 0x2C8) & 0x3f;
		if (last == 0x11)
			l0++;
		else if (last == 0x12 || last == 0x13)
			l0s++;
		else if (last == 0x14)
			l1++;
		else
			o++;
		usleep_range(200, 260);
	}
	return sysfs_emit(b, "L0=%d L0s=%d L1=%d other=%d last=%02x applied=%u awake_for_traffic=%d(%u) d=%d\n", l0, l0s, l1, o, last, applied, fast, fasts, ep->current_state);
}
static const struct kernel_param_ops stat_ops = { .get = stat_get };
module_param_cb(stat, &stat_ops, NULL, 0444);

static int __init kx_init(void)
{
	INIT_DEFERRABLE_WORK(&chk, chk_fn);
	last_j = quiet_j = jiffies;
	ep = pci_get_device(0x14e4, 0x4441, NULL);
	rc = ep ? pci_dev_get(pcie_find_root_port(ep)) : NULL;
	if (!ep || !rc) {
		pci_dev_put(ep);
		return -ENODEV;
	}
	elbi = ioremap(0x113b0000, 0x1000);
	if (!elbi)
		return -ENOMEM;
	pr_info("kxwifil1: ready, EP %s RC %s link %02x lnk %08x/%08x\n", pci_name(ep), pci_name(rc), readl(elbi + 0x2C8) & 0x3f,
		rd(rc, RC_LNKCTL), rd(ep, EP_LNKCTL));
	if (mode) {
		mutex_lock(&lk);
		apply(mode);
		mutex_unlock(&lk);
		queue_delayed_work(system_power_efficient_wq, &chk, HZ);
	}
	return 0;
}
static void __exit kx_exit(void)
{
	mode = 0;
	cancel_delayed_work_sync(&chk);
	mutex_lock(&lk);
	apply(0);
	mutex_unlock(&lk);
	iounmap(elbi);
	pci_dev_put(rc);
	pci_dev_put(ep);
}
module_init(kx_init);
module_exit(kx_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PCIe L1/L1.2 for the BCM4389 Wi-Fi link");
