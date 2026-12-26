// SPDX-License-Identifier: GPL-2.0
/*
 * kxvss: tell the ABOX firmware the CP modem is online (ABOX_START_VSS).
 * On stock, cpif calls abox_notify_modem_event() on every modem state change; on 6.17 cpif loads before
 * abox, so that code is compiled out and the Calliope firmware never starts its VSS (CP voice) link.
 * insmod kxvss.ko [evt=2]   (0 RESET, 1 EXIT, 2 ONLINE, 3 OFFLINE, 4 WATCHDOG). Sends once at load.
 */
#include <linux/module.h>

extern int abox_notify_modem_event(int event);

static int evt = 2;
module_param(evt, int, 0644);

static int __init kxvss_init(void)
{
	int r = abox_notify_modem_event(evt);

	pr_info("kxvss: abox_notify_modem_event(%d) = %d\n", evt, r);
	return 0;
}

static void __exit kxvss_exit(void) { }

module_init(kxvss_init);
module_exit(kxvss_exit);
MODULE_LICENSE("GPL");
