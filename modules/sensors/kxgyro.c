// SPDX-License-Identifier: GPL-2.0
/* kxgyro: hand a new gyro zero to the sensor hub through the hub driver's own set_gyro_cal().
 * fn= address of set_gyro_cal from /proc/kallsyms (checked by name before use).
 * echo "x y z" > /sys/module/kxgyro/parameters/zero ; reading gives the last one sent
 */
#include <linux/module.h>
#include <linux/kallsyms.h>
#include <linux/device/class.h>
#include "ssp.h"

extern struct class *sensors_class;
static unsigned long fn;
module_param(fn, ulong, 0400);
static struct device *gdev;
static struct ssp_data *gd;
static int (*set_cal)(struct ssp_data *data);
static int last[3], sent;
static DEFINE_MUTEX(lk);

static int zero_set(const char *v, const struct kernel_param *kp)
{
	int a[3], ret;

	if (sscanf(v, "%d %d %d", &a[0], &a[1], &a[2]) != 3)
		return -EINVAL;
	if (abs(a[0]) > 40000 || abs(a[1]) > 40000 || abs(a[2]) > 40000 || !gd)
		return -ERANGE;
	mutex_lock(&lk);
	gd->gyrocal.x = a[0];
	gd->gyrocal.y = a[1];
	gd->gyrocal.z = a[2];
	ret = set_cal(gd);
	memcpy(last, a, sizeof(last));
	sent++;
	mutex_unlock(&lk);
	return ret == 1 ? 0 : -EIO;	/* SUCCESS = 1 */
}
static int zero_get(char *b, const struct kernel_param *kp)
{
	return sysfs_emit(b, "%d %d %d sent %d\n", last[0], last[1], last[2], sent);
}
static const struct kernel_param_ops zops = { .set = zero_set, .get = zero_get };
module_param_cb(zero, &zops, NULL, 0600);

static int __init kxgyro_init(void)
{
	char n[KSYM_SYMBOL_LEN];

	if (!fn)
		return -EINVAL;
	snprintf(n, sizeof(n), "%pS", (void *)fn);
	if (strncmp(n, "set_gyro_cal+0x0/", 17) || !strstr(n, "[nanohub]")) {
		pr_err("kxgyro: address is %s, refused\n", n);
		return -EINVAL;
	}
	set_cal = (void *)fn;
	gdev = class_find_device_by_name(sensors_class, "gyro_sensor");
	if (!gdev)
		return -ENODEV;
	gd = dev_get_drvdata(gdev);
	if (!gd || gd->gyro_device != gdev) {	/* proves that the layout fits */
		pr_err("kxgyro: layout does not fit, refused\n");
		put_device(gdev);
		return -EINVAL;
	}
	pr_info("kxgyro: ready, stored zero %d %d %d\n", gd->gyrocal.x, gd->gyrocal.y, gd->gyrocal.z);
	return 0;
}
static void __exit kxgyro_exit(void)
{
	put_device(gdev);
}
module_init(kxgyro_init);
module_exit(kxgyro_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("b0s: gyro zero for the sensor hub");
