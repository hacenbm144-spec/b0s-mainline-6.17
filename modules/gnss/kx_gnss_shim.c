// SPDX-License-Identifier: GPL-2.0
/*
 * kx617: glue for Samsung's gnssif on mainline 6.17 (Exynos 2200). GNSS block power sequences as plain PMU accesses, values from
 * cal-if/s5e9925/pmucal/pmucal_gnss_s5e9925.h (GPL). One module registers mailbox + interface driver.
 *   stage=0 (default)  read only: prints the PMU state of the GNSS block and leaves (-EAGAIN)
 *   stage=1            registers the drivers: /dev/gnss_ipc. The block is powered only when gpsd asks for it
 */
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/platform_device.h>
#include <linux/device.h>
#include "kx_gnss.h"

#define PMU		0x15860000
#define CONFIGURATION	0x3940
#define STATUS		0x3944
#define CTRL_NS		0x3950
#define CTRL_S		0x3954
#define IN		0x3964

static int stage;
module_param(stage, int, 0444);
static int stage2;
module_param(stage2, int, 0444);
MODULE_PARM_DESC(stage2, "1: ask the hypervisor to check the GPS firmware and open its memory (off by default)");
static int s2idx = -1;
module_param(s2idx, int, 0444);
MODULE_PARM_DESC(s2idx, "number of GNSS in the hypervisor's subsystem list");
static void __iomem *pmu;

/* same two calls as exynos_verify_subsystem_fw() and exynos_request_fw_stage2_ap() of 5.10 */
int kx_s2(u64 base, u64 size, u64 max)
{
	struct arm_smccc_res a, b;

	if (!stage2 || s2idx < 0) {
		pr_info("kxgnss: hypervisor step is off\n");
		return 0;
	}
	arm_smccc_hvc(0xC6000110, ((u64)0 << 32) | s2idx, base, size, max, 0, 0, 0, &a);
	pr_info("kxgnss: firmware check %lx\n", a.a0);
	if (a.a0)
		return -EIO;
	arm_smccc_hvc(0xC6000111, s2idx, 0, 0, 0, 0, 0, 0, &b);
	pr_info("kxgnss: memory access %lx\n", b.a0);
	return b.a0 ? -EACCES : 0;
}
extern struct platform_driver *kx_gnss_if, *kx_gnss_mb;

int exynos_pmu_read(unsigned int offset, unsigned int *val)
{
	*val = offset < 0x10000 ? readl(pmu + offset) : 0;
	return 0;
}

static void kx_wr(u32 off, u32 mask, u32 val)
{
	u32 o = readl(pmu + off), n = (o & ~mask) | val;

	writel(n, pmu + off);
	pr_info("kxgnss: pmu %04x %08x -> %08x reads %08x\n", off, o, n, readl(pmu + off));
}

static int kx_wait(u32 off, u32 mask, u32 val)
{
	int i;

	for (i = 0; i < 2000; i++) {
		if ((readl(pmu + off) & mask) == val)
			return 0;
		usleep_range(100, 200);
	}
	pr_err("kxgnss: timeout, pmu %04x = %08x, wanted %x/%x\n", off, readl(pmu + off), val, mask);
	return -ETIMEDOUT;
}

static void kx_up(void)
{
	kx_wr(CONFIGURATION, BIT(0), BIT(0));
	if (kx_wait(STATUS, BIT(0), BIT(0)) || kx_wait(IN, BIT(4), BIT(4)))
		return;
	kx_wr(CTRL_NS, BIT(8), 0);
	kx_wr(CTRL_NS, BIT(7), BIT(7));
}

void cal_gnss_init(void)
{
	kx_wr(CTRL_S, BIT(3), BIT(3));
	kx_up();
}

/* vendor code masks bit 0 and then compares with 5, so it always says "not initialised" and runs init: kept */
int cal_gnss_status(void)
{
	pr_info("kxgnss: status %08x\n", readl(pmu + STATUS));
	return 0;
}

void cal_gnss_reset_assert(void)
{
	kx_wr(CTRL_NS, BIT(7), 0);
	kx_wr(CONFIGURATION, BIT(0), 0);
	kx_wait(STATUS, BIT(0), 0);
}

void cal_gnss_reset_release(void)
{
	kx_up();
}

void cal_gnss_active_clear(void)
{
	kx_wr(CTRL_NS, BIT(8), BIT(8));
}

/* gpsd picks one of its two chip programs by /sys/devices/system/chip-id/evt_ver (exynos-chipid_v2 on 5.10); without it: the one for revision 0 */
static const struct bus_type kx_chipid = { .name = "chip-id", .dev_name = "chip-id" };
static u32 rev;

static ssize_t evt_ver_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return rev ? sysfs_emit(buf, "EVT%1X.%1X\n", rev >> 4, rev & 15) : sysfs_emit(buf, "EVT0\n");
}
static DEVICE_ATTR_RO(evt_ver);
static struct attribute *kx_chipid_attrs[] = { &dev_attr_evt_ver.attr, NULL };
ATTRIBUTE_GROUPS(kx_chipid);

static int __init kxgnss_init(void)
{
	void __iomem *id;
	int ret;

	pmu = ioremap(PMU, 0x10000);
	if (!pmu)
		return -ENOMEM;
	pr_info("kxgnss: CONFIGURATION %08x STATUS %08x CTRL_NS %08x CTRL_S %08x IN %08x\n", readl(pmu + CONFIGURATION),
		readl(pmu + STATUS), readl(pmu + CTRL_NS), readl(pmu + CTRL_S), readl(pmu + IN));
	if (stage != 1) {
		iounmap(pmu);
		return -EAGAIN;
	}
	id = ioremap(0x10000000, 0x20);
	if (id) {
		rev = (readl(id + 0x10) >> 16) & 0xff;
		iounmap(id);
	}
	ret = subsys_system_register(&kx_chipid, kx_chipid_groups);
	pr_info("kxgnss: chip revision %02x, chip-id %d\n", rev, ret);
	ret = platform_driver_register(kx_gnss_mb);
	if (ret)
		goto err;
	ret = platform_driver_register(kx_gnss_if);
	if (ret) {
		platform_driver_unregister(kx_gnss_mb);
		goto err;
	}
	return 0;
err:
	iounmap(pmu);
	return ret;
}
module_init(kxgnss_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Exynos 2200 GNSS interface (Samsung gnssif) for mainline 6.17");
