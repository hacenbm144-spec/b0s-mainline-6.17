// SPDX-License-Identifier: GPL-2.0
/*
 * kxusbst - b0s on mainline 6.17: what Android's USB options need from the kernel and mainline does not have.
 *  /sys/class/android_usb/android0/state (and its USB_STATE uevents): Android starts its USB device manager only if
 *      this class exists, and follows the cable with it. Written by kxusbd through "set":
 *      echo DISCONNECTED|CONNECTED|CONFIGURED > /sys/class/android_usb/android0/set
 *  .../f_midi/alsa: "card device" of the MIDI gadget (written by kxusbd)
 *  /sys/class/typec/port0: a USB-C port that mirrors what the cable does, for the USB page in Settings:
 *      echo none|device|host > /sys/class/android_usb/android0/port
 * It never touches the USB controller.
 */
#include <linux/module.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/mutex.h>
#include <linux/usb/typec.h>

static DEFINE_MUTEX(lock);
static char state[16] = "DISCONNECTED", alsa[16] = "-1 -1";
static struct platform_device *pd;
static struct device *adev;
static struct typec_port *port;
static struct typec_partner *partner;
static int role;	/* 0 none, 1 device, 2 host */

static ssize_t state_show(struct device *d, struct device_attribute *a, char *b) { return sysfs_emit(b, "%s\n", state); }
static DEVICE_ATTR_RO(state);

static ssize_t set_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	static const char *const ok[] = { "DISCONNECTED", "CONNECTED", "CONFIGURED" };
	char ev[32], *envp[] = { ev, NULL };
	int i = sysfs_match_string(ok, b);

	if (i < 0)
		return i;
	mutex_lock(&lock);
	if (strcmp(state, ok[i])) {
		strscpy(state, ok[i], sizeof(state));
		snprintf(ev, sizeof(ev), "USB_STATE=%s", state);
		kobject_uevent_env(&d->kobj, KOBJ_CHANGE, envp);
	}
	mutex_unlock(&lock);
	return n;
}
static DEVICE_ATTR_WO(set);

static ssize_t port_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "%s\n", role == 2 ? "host" : role ? "device" : "none");
}
static ssize_t port_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	static const char *const ok[] = { "none", "device", "host" };
	struct typec_partner_desc desc = { .accessory = TYPEC_ACCESSORY_NONE };
	int i = sysfs_match_string(ok, b);

	if (i < 0)
		return i;
	mutex_lock(&lock);
	if (i != role) {
		if (partner)
			typec_unregister_partner(partner);
		partner = NULL;
		typec_set_data_role(port, i == 2 ? TYPEC_HOST : TYPEC_DEVICE);
		typec_set_pwr_role(port, i == 2 ? TYPEC_SOURCE : TYPEC_SINK);
		if (i) {
			partner = typec_register_partner(port, &desc);
			if (IS_ERR(partner))
				partner = NULL;
		}
		role = i;
	}
	mutex_unlock(&lock);
	return n;
}
static DEVICE_ATTR_RW(port);

static ssize_t alsa_show(struct device *d, struct device_attribute *a, char *b) { return sysfs_emit(b, "%s\n", alsa); }
static ssize_t alsa_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	int c, v;

	if (sscanf(b, "%d %d", &c, &v) != 2)
		return -EINVAL;
	snprintf(alsa, sizeof(alsa), "%d %d", c, v);
	return n;
}
static DEVICE_ATTR_RW(alsa);

static struct attribute *main_attrs[] = { &dev_attr_state.attr, &dev_attr_set.attr, &dev_attr_port.attr, NULL };
static struct attribute *midi_attrs[] = { &dev_attr_alsa.attr, NULL };
static const struct attribute_group main_group = { .attrs = main_attrs };
static const struct attribute_group midi_group = { .name = "f_midi", .attrs = midi_attrs };
static const struct attribute_group *groups[] = { &main_group, &midi_group, NULL };
static const struct class cls = { .name = "android_usb" };

static int __init kxusbst_init(void)
{
	struct typec_capability cap = {
		.type = TYPEC_PORT_DRP, .data = TYPEC_PORT_DRD, .revision = USB_TYPEC_REV_1_2,
		.prefer_role = TYPEC_NO_PREFERRED_ROLE,
	};
	int r;

	pd = platform_device_register_simple("kxusbst", -1, NULL, 0);
	if (IS_ERR(pd))
		return PTR_ERR(pd);
	port = typec_register_port(&pd->dev, &cap);
	if (IS_ERR(port)) {
		r = PTR_ERR(port);
		goto e_pd;
	}
	r = class_register(&cls);
	if (r)
		goto e_port;
	adev = device_create_with_groups(&cls, NULL, MKDEV(0, 0), NULL, groups, "android0");
	if (IS_ERR(adev)) {
		r = PTR_ERR(adev);
		goto e_cls;
	}
	pr_info("kxusbst: android_usb/android0 and typec port0 ready\n");
	return 0;
e_cls:
	class_unregister(&cls);
e_port:
	typec_unregister_port(port);
e_pd:
	platform_device_unregister(pd);
	return r;
}

static void __exit kxusbst_exit(void)
{
	device_unregister(adev);
	class_unregister(&cls);
	if (partner)
		typec_unregister_partner(partner);
	typec_unregister_port(port);
	platform_device_unregister(pd);
}
module_init(kxusbst_init);
module_exit(kxusbst_exit);
MODULE_DESCRIPTION("b0s: android_usb state and typec port for Android's USB options");
MODULE_LICENSE("GPL");
