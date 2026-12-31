// SPDX-License-Identifier: GPL-2.0
/*
 * kxrebootmode v1 (2026-12-29) - "reboot recovery" / "reboot download" for the b0s on mainline 6.17.
 *
 * The bootloader learns the wanted mode from two PMU registers that survive the software reset. The values are
 * those of Samsung's 5.10 sec_reboot driver, the offsets those of its device node:
 *   magic-inform 0x808: bits 23:16 = 0x4e  (a wanted restart)
 *   panic-inform 0x80c: 0x12345670 | mode  (recovery 4, download 1, bootloader 0xd, no command 0)
 * No storage is written. The handler runs before syscon-reboot (192) and lets it do the reset.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/string.h>

#define KX_PMU_BASE	0x15860000
#define KX_MAGIC	0x808
#define KX_MODE		0x80c
#define KX_PREFIX	0x12345670

static void __iomem *pmu;
static struct sys_off_handler *soh;
static bool dry;
module_param(dry, bool, 0644);
MODULE_PARM_DESC(dry, "only log what would be written");

static int kx_restart(struct sys_off_data *d)
{
	const char *cmd = d->cmd;
	u32 mode, magic;

	if (cmd && !strcmp(cmd, "recovery"))
		mode = 4;
	else if (cmd && !strcmp(cmd, "download"))
		mode = 1;
	else if (cmd && !strcmp(cmd, "bootloader"))
		mode = 0xd;
	else if (readl(pmu + KX_MODE) == (KX_PREFIX | 4) || readl(pmu + KX_MODE) == (KX_PREFIX | 1))
		mode = 0;	/* never leave an old request behind */
	else
		return NOTIFY_DONE;	/* plain restart or crash: exactly as before */

	magic = (readl(pmu + KX_MAGIC) & ~0x00ff0000) | 0x004e0000;
	pr_emerg("kxrebootmode: '%s' -> %08x\n", cmd ? cmd : "", KX_PREFIX | mode);
	if (dry)
		return NOTIFY_DONE;
	writel(magic, pmu + KX_MAGIC);
	writel(KX_PREFIX | mode, pmu + KX_MODE);
	readl(pmu + KX_MODE);
	return NOTIFY_DONE;
}

static int __init kx_init(void)
{
	if (!of_machine_is_compatible("samsung,exynos9925") && !of_find_node_by_path("/sec-reboot"))
		return -ENODEV;
	pmu = ioremap(KX_PMU_BASE, 0x1000);
	if (!pmu)
		return -ENOMEM;
	soh = register_sys_off_handler(SYS_OFF_MODE_RESTART, 250, kx_restart, NULL);
	if (IS_ERR(soh)) {
		iounmap(pmu);
		return PTR_ERR(soh);
	}
	pr_info("kxrebootmode v1: ready (magic %08x mode %08x)\n", readl(pmu + KX_MAGIC), readl(pmu + KX_MODE));
	return 0;
}

static void __exit kx_exit(void)
{
	unregister_sys_off_handler(soh);
	iounmap(pmu);
}

module_init(kx_init);
module_exit(kx_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("hacenbm144");
MODULE_DESCRIPTION("kx617: tell the b0s bootloader which mode to start (recovery, download)");
