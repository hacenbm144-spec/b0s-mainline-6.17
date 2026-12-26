// SPDX-License-Identifier: GPL-2.0
/*
 * kxotgdr - b0s on mainline 6.17: turn the running dwc3 (DT says peripheral) into a dual-role controller in place.
 * dwc3 ignores role changes unless dr_mode is OTG, and prepares its role work only then. Re-binding the driver is not
 * possible: the second probe reads the core while the PHY is off -> SError panic (2026-12-20). So: set dr_mode = OTG and
 * prepare the work item with the kernel's own __dwc3_set_mode (address from /proc/kallsyms, param fn, because it is static).
 *   insmod kxotgdr.ko fn=0x$(grep ' __dwc3_set_mode$' /proc/kallsyms | cut -d' ' -f1)
 *   echo host|device > /sys/kernel/debug/usb/10b00000.usb/mode
 * Nothing on the hardware changes until a role is written. Stays loaded only for its log; unloading is harmless.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/kallsyms.h>
#include "core.h"

static unsigned long fn;
module_param(fn, ulong, 0400);

static int __init kxotgdr_init(void)
{
	struct device *dev = bus_find_device_by_name(&platform_bus_type, NULL, "10b00000.usb");
	struct dwc3 *dwc;
	char sym[KSYM_SYMBOL_LEN];
	int r = -EINVAL;

	if (!dev)
		return -ENODEV;
	sprint_symbol(sym, fn);
	if (strncmp(sym, "__dwc3_set_mode+0x0/", 20)) {
		pr_err("kxotgdr: fn is %s, refused\n", sym);
		goto out;
	}
	dwc = dev_get_drvdata(dev);
	if (!dwc || !dev->driver || strcmp(dev->driver->name, "dwc3")) {
		r = -ENODEV;
		goto out;
	}
	/* layout check: every one of these must hold before anything is written */
	if (dwc->dev != dev || dwc->dr_mode != USB_DR_MODE_PERIPHERAL || dwc->current_dr_role != DWC3_GCTL_PRTCAP_DEVICE ||
	    !dwc->gadget || dwc->num_usb2_ports != 1 || dwc->drd_work.func || dwc->xhci) {
		pr_err("kxotgdr: state not as expected (dev %d mode %d role %d gadget %d ports %d work %d xhci %d), refused\n",
		       dwc->dev == dev, dwc->dr_mode, dwc->current_dr_role, !!dwc->gadget, dwc->num_usb2_ports,
		       !!dwc->drd_work.func, !!dwc->xhci);
		goto out;
	}
	__INIT_WORK(&dwc->drd_work, (work_func_t)fn, 0);
	smp_wmb();
	WRITE_ONCE(dwc->dr_mode, USB_DR_MODE_OTG);
	pr_info("kxotgdr: dual role on (ip %x rev %x, usb3 ports %d)\n", dwc->ip, dwc->revision, dwc->num_usb3_ports);
	r = 0;
out:
	put_device(dev);
	return r;
}
static void __exit kxotgdr_exit(void) { }
module_init(kxotgdr_init);
module_exit(kxotgdr_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("b0s: dual-role USB on native 6.17");
