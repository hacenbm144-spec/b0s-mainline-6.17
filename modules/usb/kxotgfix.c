// SPDX-License-Identifier: GPL-2.0
/*
 * kxotgfix - b0s on mainline 6.17: the Android side of USB OTG. Driven by kxotgd through two parameters.
 *  otg=1    our own 5 V is on the charger input: power supplies "battery" and "max77705-charger" then report
 *           discharging / offline instead of a charger.
 *  disk="add 8 80 ASA INC" | "remove 8 80"
 *           vold takes USB disks only from /devices/platform/10b00000.usb* (vendor fstab, 5.10 path); on 6.17 the path is
 *           /devices/platform/soc/... . This sends vold the same block event from a device that has the expected path.
 *           The disk itself is the real one (major:minor).
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/string.h>

static bool otg;
static struct platform_device *pd;
static char vendor[32] = "USB";

/* ---- power supply view ---- */
struct wrap { const char *name; struct power_supply *psy; const struct power_supply_desc *old; struct power_supply_desc desc; };
static struct wrap w[2] = { { .name = "battery" }, { .name = "max77705-charger" } };

static int wrap_get(struct power_supply *psy, enum power_supply_property p, union power_supply_propval *v)
{
	int i = psy == w[0].psy ? 0 : 1, r = w[i].old->get_property(psy, p, v);

	if (r || !READ_ONCE(otg))
		return r;
	if (p == POWER_SUPPLY_PROP_ONLINE)
		v->intval = 0;
	else if (p == POWER_SUPPLY_PROP_STATUS)
		v->intval = POWER_SUPPLY_STATUS_DISCHARGING;
	else if (p == POWER_SUPPLY_PROP_CHARGE_TYPE)
		v->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
	return 0;
}

static int otg_set(const char *val, const struct kernel_param *kp)
{
	int i, r = param_set_bool(val, kp);

	for (i = 0; !r && i < 2; i++)
		if (w[i].psy)
			power_supply_changed(w[i].psy);
	return r;
}
static const struct kernel_param_ops otg_ops = { .set = otg_set, .get = param_get_bool };
module_param_cb(otg, &otg_ops, &otg, 0644);

/* ---- disk announcer ---- */
static ssize_t vendor_show(struct device *d, struct device_attribute *a, char *b) { return sysfs_emit(b, "%s\n", vendor); }
static DEVICE_ATTR_RO(vendor);
static struct attribute *dev_attrs[] = { &dev_attr_vendor.attr, NULL };
static const struct attribute_group dev_group = { .name = "device", .attrs = dev_attrs };	/* vold reads <path>/device/vendor */

static int disk_set(const char *val, const struct kernel_param *kp)
{
	char act[8] = "", ven[32] = "", e1[24], e2[24];
	char *env[] = { "SUBSYSTEM=block", "DEVTYPE=disk", e1, e2, NULL };
	unsigned int maj, min;
	int n = sscanf(val, "%7s %u %u %31[^\n]", act, &maj, &min, ven);

	if (n < 3 || !pd || maj == 0)
		return -EINVAL;
	if (n == 4)
		strscpy(vendor, strim(ven), sizeof(vendor));
	snprintf(e1, sizeof(e1), "MAJOR=%u", maj);
	snprintf(e2, sizeof(e2), "MINOR=%u", min);
	pr_info("kxotgfix: disk %s %u:%u \"%s\"\n", act, maj, min, vendor);
	if (!strcmp(act, "add"))
		return kobject_uevent_env(&pd->dev.kobj, KOBJ_ADD, env);
	if (!strcmp(act, "change"))
		return kobject_uevent_env(&pd->dev.kobj, KOBJ_CHANGE, env);
	if (!strcmp(act, "remove"))
		return kobject_uevent_env(&pd->dev.kobj, KOBJ_REMOVE, env);
	return -EINVAL;
}
static const struct kernel_param_ops disk_ops = { .set = disk_set };
module_param_cb(disk, &disk_ops, NULL, 0200);

static int __init kxotgfix_init(void)
{
	int i, r;

	pd = platform_device_register_simple("10b00000.usb-otg", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pd))
		return PTR_ERR(pd);
	r = sysfs_create_group(&pd->dev.kobj, &dev_group);
	if (r) {
		platform_device_unregister(pd);
		return r;
	}
	for (i = 0; i < 2; i++) {
		w[i].psy = power_supply_get_by_name(w[i].name);
		if (!w[i].psy) {
			pr_warn("kxotgfix: no power supply %s\n", w[i].name);
			continue;
		}
		w[i].old = w[i].psy->desc;
		w[i].desc = *w[i].old;
		w[i].desc.get_property = wrap_get;
		smp_wmb();
		WRITE_ONCE(w[i].psy->desc, &w[i].desc);
	}
	pr_info("kxotgfix: ready, %s\n", dev_name(&pd->dev));
	return 0;	/* no exit: two live power supplies point here */
}
module_init(kxotgfix_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("b0s: Android side of USB OTG on native 6.17");
