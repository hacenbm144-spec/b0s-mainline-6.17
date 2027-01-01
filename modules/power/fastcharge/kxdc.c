// SPDX-License-Identifier: GPL-2.0
/*
 * kxdc: direct charger PCA9468 (i2c 0x57, same bus as the MAX77705) on native 6.17. Logic in kxdc_core.h, tested in sim.c.
 * Loading does nothing. Needs the normal charger paused (kxbatt slate=1) and kxbatt hv=0, see dc.sh.
 *   echo test > /proc/kxdc   ask the charger for a voltage and measure it, the chip stays off
 *   echo run  > /proc/kxdc   direct charging with the parameters below, echo stop ends it
 *   cat /proc/kxdc           log of the last run
 */
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kthread.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/seq_file.h>
#include <linux/vmalloc.h>

static int iin = 1000, secs = 60, vstop = 4200, tstop = 380, trise = 30, socmax = 70;
module_param(iin, int, 0644);		/* mA from the charger, half of what the battery gets */
module_param(secs, int, 0644);
module_param(vstop, int, 0644);		/* mV */
module_param(tstop, int, 0644);		/* 0.1 C */
module_param(trise, int, 0644);		/* 0.1 C in 2 minutes */
module_param(socmax, int, 0644);

static struct i2c_adapter *ad;
static struct power_supply *bp;
static struct task_struct *th;
static DEFINE_MUTEX(lk);
static bool stop_it, busy;
#define LOGSZ 65536
static char *lb;
static int ln;

static int xf(int a, char rw, int reg, int val)
{
	union i2c_smbus_data d = { .byte = val };
	int i, r = -EIO;

	for (i = 0; i < 3; i++) {
		r = i2c_smbus_xfer(ad, a, 0, rw, reg, I2C_SMBUS_BYTE_DATA, &d);
		if (!r)
			return rw == I2C_SMBUS_READ ? d.byte : 0;
		usleep_range(500, 1000);
	}
	return r;
}
static int dc_rd(int r) { return xf(0x57, I2C_SMBUS_READ, r, 0); }
static int dc_wr(int r, int v) { return xf(0x57, I2C_SMBUS_WRITE, r, v); }
static int uc_rd(int r) { return xf(0x25, I2C_SMBUS_READ, r, 0); }
static int uc_wr(int r, int v) { return xf(0x25, I2C_SMBUS_WRITE, r, v); }
static int mc_rd(int r) { return xf(0x69, I2C_SMBUS_READ, r, 0); }
static void dms(int m) { if (m < 20) usleep_range(m * 1000, m * 1000 + 500); else msleep(m); }
static int halt(void) { return READ_ONCE(stop_it) || kthread_should_stop(); }
#define say(f, ...) do { ln += scnprintf(lb + ln, LOGSZ - ln, "%5lld.%lld " f, ktime_get_boottime_seconds(), (ktime_to_ms(ktime_get_boottime()) / 100) % 10, ##__VA_ARGS__); } while (0)
struct bst;
static int bat_get(struct bst *b);
#include "kxdc_core.h"

static int bprop(enum power_supply_property p, int div, int *v)
{
	union power_supply_propval x = { 0 };
	int r = power_supply_get_property(bp, p, &x);

	if (!r)
		*v = x.intval / div;
	return r;
}

static int bat_get(struct bst *b)
{
	return bprop(POWER_SUPPLY_PROP_CAPACITY, 1, &b->soc) || bprop(POWER_SUPPLY_PROP_VOLTAGE_NOW, 1000, &b->mv) ||
	       bprop(POWER_SUPPLY_PROP_CURRENT_NOW, 1000, &b->ma) || bprop(POWER_SUPPLY_PROP_TEMP, 1, &b->temp);
}

static int dc_thread(void *p)
{
	struct dc_cfg c = { iin, secs, vstop, tstop, trise, socmax, (long)p };
	struct dc_sta s = { 0 };

	dc_run(&c, &s);
	if (!strcmp(s.why, "?") || s.t == 0)
		say("result: %s\n", s.why);
	WRITE_ONCE(busy, false);
	while (!kthread_should_stop())
		msleep(50);
	return 0;
}

static void dc_halt(void)
{
	WRITE_ONCE(stop_it, true);
	if (th) {
		kthread_stop(th);	/* waits until the chip is in standby */
		th = NULL;
	}
}

static ssize_t dc_write(struct file *f, const char __user *u, size_t n, loff_t *o)
{
	char b[8] = "";
	ssize_t r = n;

	if (copy_from_user(b, u, min(n, sizeof(b) - 1)))
		return -EFAULT;
	mutex_lock(&lk);
	if (!strncmp(b, "stop", 4)) {
		dc_halt();
	} else if (!strncmp(b, "run", 3) || !strncmp(b, "test", 4)) {
		if (busy) {
			r = -EBUSY;
		} else {
			dc_halt();
			stop_it = false;
			busy = true;
			ln = 0;
			th = kthread_run(dc_thread, (void *)(long)(b[0] == 't'), "kxdc");
			if (IS_ERR(th)) {
				r = PTR_ERR(th);
				th = NULL;
				busy = false;
			}
		}
	} else {
		r = -EINVAL;
	}
	mutex_unlock(&lk);
	return r;
}

static int dc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%s\n", READ_ONCE(busy) ? "RUNNING" : "off");
	seq_write(m, lb, READ_ONCE(ln));
	return 0;
}
static int dc_open(struct inode *i, struct file *f) { return single_open_size(f, dc_show, NULL, LOGSZ + 64); }
static const struct proc_ops ops = { .proc_open = dc_open, .proc_read = seq_read, .proc_lseek = seq_lseek, .proc_release = single_release, .proc_write = dc_write };

static int on_reboot(struct notifier_block *nb, unsigned long a, void *p)
{
	mutex_lock(&lk);
	dc_halt();
	mutex_unlock(&lk);
	return NOTIFY_DONE;
}
static struct notifier_block rb = { .notifier_call = on_reboot };

static int find(struct device *d, void *p)
{
	struct i2c_client *c = i2c_verify_client(d);

	if (c && c->addr == 0x69 && !strncmp(c->name, "max77705", 8)) {
		*(int *)p = c->adapter->nr;	/* not i2c_get_adapter() here: the walk holds its lock */
		return 1;
	}
	return 0;
}

static int __init kxdc_init(void)
{
	int id, nr = -1;

	i2c_for_each_dev(&nr, find);
	ad = nr < 0 ? NULL : i2c_get_adapter(nr);
	if (!ad)
		return -ENODEV;
	bp = power_supply_get_by_name("battery");
	id = dc_rd(R_ID);
	lb = vzalloc(LOGSZ);
	if (!bp || id != 0x18 || !lb || !proc_create("kxdc", 0600, NULL, &ops)) {
		pr_err("kxdc: not started (id %d)\n", id);
		vfree(lb);
		if (bp)
			power_supply_put(bp);
		i2c_put_adapter(ad);
		return -ENODEV;
	}
	register_reboot_notifier(&rb);
	pr_info("kxdc: PCA9468 found, off\n");
	return 0;
}

static void __exit kxdc_exit(void)
{
	remove_proc_entry("kxdc", NULL);
	unregister_reboot_notifier(&rb);
	dc_halt();
	vfree(lb);
	power_supply_put(bp);
	i2c_put_adapter(ad);
}
module_init(kxdc_init);
module_exit(kxdc_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PCA9468 direct charging (b0s, native 6.17)");
