/* SPDX-License-Identifier: GPL-2.0 */
/* kx617: what Samsung's gnssif expects from the 5.10 vendor kernel */
#ifndef KX_GNSS_H
#define KX_GNSS_H
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/io.h>
#include <linux/arm-smccc.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/vmalloc.h>
#ifndef CONFIG_SOC_S5E9925
#define CONFIG_SOC_S5E9925 1
#endif
#define SMC_CMD_CONN_IF		(0x82000710)
static inline unsigned long exynos_smc(unsigned long cmd, unsigned long a0, unsigned long a1, unsigned long a2)
{
	struct arm_smccc_res res;

	arm_smccc_smc(cmd, a0, a1, a2, 0, 0, 0, 0, &res);
	return res.a0;
}
int exynos_pmu_read(unsigned int offset, unsigned int *val);
int kx_s2(u64 base, u64 size, u64 max);
void cal_gnss_init(void);
int cal_gnss_status(void);
void cal_gnss_reset_assert(void);
void cal_gnss_reset_release(void);
void cal_gnss_active_clear(void);
#endif
