// SPDX-License-Identifier: GPL-2.0
/*
 * kx_abox_shim.c - vendor SoC APIs that ABOX needs, re-implemented for mainline 6.17 on b0s (s5e9925).
 *  - exynos_pmu_read/write/update: MMIO on PMU_ALIVE 0x15860000
 *  - exynos_pm_qos_*: no-ops (no Exynos PM QoS on 6.17; AUD/MIF stay at boot clocks)
 *  - exynos_s2mpu_verify_subsystem_fw / request_fw_stage2_ap: the EL2 (H-Arx) HVCs, subsystem index taken
 *    from the stock s2mpu "subsystem-names" list (ABOX = 2, VTS = 3)
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/arm-smccc.h>
#include <soc/samsung/exynos-pmu-if.h>
#include <soc/samsung/exynos_pm_qos.h>

#define KX_PMU_BASE	0x15860000
#define KX_PMU_SIZE	0x10000
static void __iomem *kx_pmu;
static DEFINE_SPINLOCK(kx_pmu_lock);

static void __iomem *pmu(void)
{
	if (!kx_pmu)
		kx_pmu = ioremap(KX_PMU_BASE, KX_PMU_SIZE);
	return kx_pmu;
}

int exynos_pmu_read(unsigned int offset, unsigned int *val)
{
	if (!pmu() || offset >= KX_PMU_SIZE)
		return -EINVAL;
	*val = readl(pmu() + offset);
	return 0;
}

int exynos_pmu_write(unsigned int offset, unsigned int val)
{
	if (!pmu() || offset >= KX_PMU_SIZE)
		return -EINVAL;
	writel(val, pmu() + offset);
	return 0;
}

int exynos_pmu_update(unsigned int offset, unsigned int mask, unsigned int val)
{
	unsigned long f;

	if (!pmu() || offset >= KX_PMU_SIZE)
		return -EINVAL;
	spin_lock_irqsave(&kx_pmu_lock, f);
	writel((readl(pmu() + offset) & ~mask) | (val & mask), pmu() + offset);
	spin_unlock_irqrestore(&kx_pmu_lock, f);
	return 0;
}

/* --- Exynos PM QoS: accepted and ignored --- */
void exynos_pm_qos_add_request_trace(char *func, unsigned int line, struct exynos_pm_qos_request *req,
		int exynos_pm_qos_class, s32 value)
{
	req->exynos_pm_qos_class = exynos_pm_qos_class;
}
void exynos_pm_qos_update_request(struct exynos_pm_qos_request *req, s32 new_value) { }
void exynos_pm_qos_update_request_nosync(struct exynos_pm_qos_request *req, s32 new_value) { }
void exynos_pm_qos_update_request_timeout(struct exynos_pm_qos_request *req, s32 v, unsigned long t) { }
void exynos_pm_qos_remove_request(struct exynos_pm_qos_request *req) { req->exynos_pm_qos_class = 0; }
int exynos_pm_qos_request(int exynos_pm_qos_class) { return 0; }
int exynos_pm_qos_add_notifier(int c, struct notifier_block *nb) { return 0; }
int exynos_pm_qos_remove_notifier(int c, struct notifier_block *nb) { return 0; }
int exynos_pm_qos_request_active(struct exynos_pm_qos_request *req) { return req->exynos_pm_qos_class != 0; }

/* --- EL2 H-Arx subsystem firmware verification --- */
static const char * const kx_subsys[] = { "MFC0", "MFC1", "ABOX", "VTS", "DNC", "CHUB", "GNSS", "G3D_TMR",
	"PCIE_GEN2_WIFI", "PCIE_GEN3", "MODEM_PP", "DIT", "APM", "G3D_NORMAL", "DPU", "CAMERA", "DEFAULT" };

static int kx_subsys_idx(const char *name)
{
	int i;

	for (i = 0; name && i < ARRAY_SIZE(kx_subsys); i++)
		if (!strcmp(kx_subsys[i], name))
			return i;
	return -1;
}

unsigned long exynos_s2mpu_verify_subsystem_fw(const char *subsystem, unsigned int fw_id,
		unsigned long fw_base, size_t fw_bin_size, size_t fw_mem_size)
{
	struct arm_smccc_res r;
	int idx = kx_subsys_idx(subsystem);

	if (idx < 0 || !fw_base || !fw_bin_size || !fw_mem_size)
		return 1;
	arm_smccc_hvc(0xC6000110, ((unsigned long)fw_id << 32) | idx, fw_base, fw_bin_size, fw_mem_size,
		      0, 0, 0, &r);
	pr_info("kxabox: EL2 verify %s[%d] fw %u base %#lx bin %#zx mem %#zx -> %#lx\n", subsystem, idx, fw_id,
		fw_base, fw_bin_size, fw_mem_size, r.a0);
	return r.a0;
}

unsigned long exynos_s2mpu_request_fw_stage2_ap(const char *subsystem)
{
	struct arm_smccc_res r;
	int idx = kx_subsys_idx(subsystem);

	if (idx < 0)
		return 1;
	arm_smccc_hvc(0xC6000111, idx, 0, 0, 0, 0, 0, 0, &r);
	pr_info("kxabox: EL2 stage2 AP %s[%d] -> %#lx\n", subsystem, idx, r.a0);
	return r.a0;
}

unsigned long exynos_s2mpu_release_fw_stage2_ap(const char *subsystem, uint32_t fw_id)
{
	return 0;
}

/* --- one module: ABOX GIC driver first (abox probe looks it up), then ABOX (registers its sub-drivers) --- */
#include <linux/platform_device.h>
extern struct platform_driver *kx_abox_gic_driver, *kx_abox_driver;
int kx_cmu_aud_init(void);

static int __init kx_abox_init(void)
{
	int r;

	kx_cmu_aud_init();	/* real UAIF/DSIF bit clocks before any ABOX child probes */
	r = platform_driver_register(kx_abox_gic_driver);

	if (r)
		return r;
	r = platform_driver_register(kx_abox_driver);
	if (r)
		platform_driver_unregister(kx_abox_gic_driver);
	return r;
}

static void __exit kx_abox_exit(void)
{
	platform_driver_unregister(kx_abox_driver);
	platform_driver_unregister(kx_abox_gic_driver);
	if (kx_pmu)
		iounmap(kx_pmu);
}
module_init(kx_abox_init);
module_exit(kx_abox_exit);
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
