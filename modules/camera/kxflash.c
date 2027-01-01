// SPDX-License-Identifier: GPL-2.0
/*
 * kxflash: torch and photo flash of the Galaxy S22 Ultra on native 6.17 (LED part of the S2MPB02 camera power chip).
 * Register use and current steps follow Samsung's leds-s2mpb02.c; the LED is switched over I2C, not by the torch pin.
 * /sys/class/camera/flash/rear_flash: 0 off, 1 = 60 mA, 100 = 240 mA, 1001..1010 = steps of the device tree table, 2000..2015 = n x 20 mA.
 * The photo flash (up to 1.55 A) is ended by the chip's own timer (500 ms) and once more by this driver after 700 ms.
 */
#include <linux/module.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/reboot.h>
#include <linux/workqueue.h>

#define R_CTRL1	0x12	/* bits 7:6 = 10 flash, 11 torch, 0x off; bit 3 low voltage mode */
#define R_CTRL2	0x13
#define R_CUR1	0x14	/* high half flash, low half torch */
#define R_TIME1	0x15	/* same order */
#define R_IRD2	0x1b	/* bit 1: discharge, no faint glow */

extern int s2mpb02_read_reg(struct i2c_client *i2c, u8 reg, u8 *dest);
extern int s2mpb02_update_reg(struct i2c_client *i2c, u8 reg, u8 val, u8 mask);
extern struct class *camera_class;	/* fimc_is */

static struct i2c_client *cl;
static struct device *fdev;
static DEFINE_MUTEX(lk);
static int torch_ma, flash_on;
static const u8 table[10] = { 3, 5, 5, 6, 6, 8, 8, 8, 10, 10 };	/* x 20 mA, device tree of the phone */

static void flash_end(struct work_struct *w);
static DECLARE_DELAYED_WORK(flash_wd, flash_end);

static int led_off(void)
{
	int ret = s2mpb02_update_reg(cl, R_CTRL1, 0, 0xc0);

	if (ret < 0)	/* never leave it on because of one failed transfer */
		ret = s2mpb02_update_reg(cl, R_CTRL1, 0, 0xc0);
	torch_ma = 0; flash_on = 0;
	return ret < 0 ? ret : 0;
}

static int torch(int step)
{
	int ret;

	if (step <= 0)
		return led_off();
	step = min(step, 15);
	ret = s2mpb02_update_reg(cl, R_CUR1, step, 0x0f);
	if (ret >= 0)
		ret = s2mpb02_update_reg(cl, R_CTRL1, 0xc0, 0xc0);
	if (ret < 0) {
		led_off();
		return ret;
	}
	torch_ma = step * 20;
	return 0;
}

static void flash_end(struct work_struct *w)
{
	mutex_lock(&lk);
	if (flash_on)
		led_off();
	mutex_unlock(&lk);
}

/* mode 0 = photo flash, 1 = torch; onoff = current step */
int s2mpb02_led_en(int mode, int onoff, int way)
{
	int ret;

	mutex_lock(&lk);
	if (onoff <= 0) {
		ret = led_off();
	} else if (mode == 1) {
		ret = torch(onoff);
	} else if (mode == 0) {
		ret = s2mpb02_update_reg(cl, R_CUR1, min(onoff, 15) << 4, 0xf0);
		if (ret >= 0) {
			mod_delayed_work(system_highpri_wq, &flash_wd, msecs_to_jiffies(700));	/* before the light */
			flash_on = 1;
			ret = s2mpb02_update_reg(cl, R_CTRL1, 0x80, 0xc0);
		}
		if (ret < 0)
			led_off();
		ret = min(ret, 0);
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&lk);
	return ret;
}
EXPORT_SYMBOL(s2mpb02_led_en);

int s2mpb02_set_torch_current(int mode, unsigned int ma)
{
	int ret;

	mutex_lock(&lk);
	ret = s2mpb02_update_reg(cl, R_CUR1, ma ? clamp(ma / 20, 1U, 15U) : 14, 0x0f);
	mutex_unlock(&lk);
	return min(ret, 0);
}
EXPORT_SYMBOL_GPL(s2mpb02_set_torch_current);

int s2mpb02_set_flash_current(unsigned int ma)
{
	int ret;

	mutex_lock(&lk);
	ret = s2mpb02_update_reg(cl, R_CUR1, (ma > 150 ? clamp((ma - 50) / 100, 1U, 15U) : 1) << 4, 0xf0);
	mutex_unlock(&lk);
	return min(ret, 0);
}
EXPORT_SYMBOL_GPL(s2mpb02_set_flash_current);

int s2mpb02_create_sysfs(const struct class *class) { return 0; }	/* made here already */
EXPORT_SYMBOL(s2mpb02_create_sysfs);

static ssize_t rear_flash_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	int v, step, ret;

	if (kstrtoint(buf, 10, &v))
		return -EINVAL;
	if (v <= 0)
		step = 0;
	else if (v == 1)
		step = 3;
	else if (v == 100)
		step = 12;
	else if (v >= 1001 && v <= 1010)
		step = table[v - 1001];
	else if (v >= 2000 && v <= 2015)
		step = v - 2000;
	else
		return -EINVAL;
	mutex_lock(&lk);
	ret = torch(step);
	mutex_unlock(&lk);
	return ret ? ret : n;
}
static ssize_t rear_flash_show(struct device *d, struct device_attribute *a, char *buf) { return sysfs_emit(buf, "%d\n", torch_ma); }
static DEVICE_ATTR(rear_flash, 0664, rear_flash_show, rear_flash_store);

static ssize_t regs_show(struct device *d, struct device_attribute *a, char *buf)
{
	int r, n = 0;
	u8 v;

	for (r = 0x0f; r <= 0x1d; r++)
		n += sysfs_emit_at(buf, n, s2mpb02_read_reg(cl, r, &v) < 0 ? "%02x=??%.0u " : "%02x=%02x ", r, v);
	return n + sysfs_emit_at(buf, n, "\n");
}
static DEVICE_ATTR(regs, 0400, regs_show, NULL);

static int on_reboot(struct notifier_block *nb, unsigned long a, void *p)
{
	mutex_lock(&lk);
	led_off();
	mutex_unlock(&lk);
	return NOTIFY_DONE;
}
static struct notifier_block rb = { .notifier_call = on_reboot };

static int find(struct device *d, void *p)
{
	struct i2c_client *c = i2c_verify_client(d);

	if (c && c->addr == 0x59 && d->driver && !strcmp(d->driver->name, "s2mpb02") && i2c_get_clientdata(c)) {
		cl = c;
		return 1;
	}
	return 0;
}

static int __init kxflash_init(void)
{
	int ret;

	i2c_for_each_dev(NULL, find);
	if (!cl || IS_ERR_OR_NULL(camera_class)) {
		pr_err("kxflash: camera power chip or camera class not there\n");
		return -ENODEV;
	}
	get_device(&cl->dev);
	ret = s2mpb02_update_reg(cl, R_CTRL1, 0, 0xc8);		/* off, low voltage mode off */
	ret |= s2mpb02_update_reg(cl, R_CUR1, 0xee, 0xff);
	ret |= s2mpb02_update_reg(cl, R_TIME1, 0x7f, 0xff);	/* flash 500 ms */
	ret |= s2mpb02_update_reg(cl, R_CTRL2, 0x04, 0x0f);
	ret |= s2mpb02_update_reg(cl, R_IRD2, 0x02, 0x02);
	if (ret < 0)
		goto fail;
	fdev = device_create(camera_class, NULL, MKDEV(0, 0), NULL, "flash");
	if (IS_ERR(fdev)) {
		ret = PTR_ERR(fdev);
		goto fail;
	}
	ret = device_create_file(fdev, &dev_attr_rear_flash);
	if (!ret)
		ret = device_create_file(fdev, &dev_attr_regs);
	if (ret) {
		device_unregister(fdev);
		goto fail;
	}
	register_reboot_notifier(&rb);
	pr_info("kxflash: torch and flash ready\n");
	return 0;
fail:
	put_device(&cl->dev);
	return ret;
}

static void __exit kxflash_exit(void)
{
	device_unregister(fdev);
	unregister_reboot_notifier(&rb);
	cancel_delayed_work_sync(&flash_wd);
	mutex_lock(&lk);
	led_off();
	mutex_unlock(&lk);
	put_device(&cl->dev);
}
module_init(kxflash_init);
module_exit(kxflash_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("S2MPB02 torch and flash LED (b0s, native 6.17)");
