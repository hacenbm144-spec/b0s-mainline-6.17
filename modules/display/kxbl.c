// SPDX-License-Identifier: GPL-2.0
/*
 * kxbl (2026-12-19, hacenbm144): panel brightness of the S22 Ultra (S6E3HAE rainbow b0) on mainline 6.17.
 * echo 0..255 > /sys/module/kxbl/parameters/level
 * Sends Samsung's own brightness commands through DSIM0: level-2 key, 53h 28 (smooth dimming), 51h <11-bit value from
 * Samsung's normal-mode table, no HBM>, F7h 0F, key off. Writes only, no panel reads. Refuses to load unless the DSIM
 * is the known version in command mode with all lanes on and 3088 lines.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/string.h>

#define R_VERSION	0x000
#define R_RESOL		0x03c
#define R_CONFIG	0x04c
#define R_INTSRC	0x050
#define R_PKTHDR	0x058
#define R_PAYLOAD	0x05c
#define R_FIFOCTRL	0x068
#define F_EMPTY		(BIT(10) | BIT(8))	/* header and payload FIFO empty */

static void __iomem *ds;
static void bl_fn(struct work_struct *w);
static DECLARE_WORK(bl_work, bl_fn);
static DEFINE_MUTEX(lk);
static int level = -1, sent = -1;
static bool dead, asleep, want_on = true, lit = true;	/* lit: 29h sent since the last wake */
static int autosleep = 1;			/* panel follows kxdecon's crtc enable / disable */
module_param(autosleep, int, 0644);
static u64 n_sleep, n_wake, n_fail;
static void pw_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(pw_work, pw_fn);
static u64 n_set;
static s64 us_last, us_max;

/* rainbow_b0_brt_table, normal range: 2..500 nit */
static const u16 brt[256] = {
	0x008, 0x00a, 0x00c, 0x00e, 0x011, 0x014, 0x018, 0x01b, 0x01f, 0x022, 0x026, 0x02a, 0x02e, 0x033, 0x037, 0x03b,
	0x040, 0x044, 0x049, 0x04e, 0x053, 0x057, 0x05c, 0x061, 0x066, 0x06c, 0x071, 0x076, 0x07b, 0x081, 0x086, 0x08c,
	0x091, 0x097, 0x09d, 0x0a2, 0x0a8, 0x0ae, 0x0b4, 0x0ba, 0x0bf, 0x0c5, 0x0cb, 0x0d2, 0x0d8, 0x0de, 0x0e4, 0x0ea,
	0x0f1, 0x0f7, 0x0fd, 0x104, 0x10a, 0x111, 0x117, 0x11e, 0x124, 0x12b, 0x131, 0x138, 0x13f, 0x146, 0x14c, 0x153,
	0x15a, 0x161, 0x168, 0x16f, 0x176, 0x17d, 0x184, 0x18b, 0x192, 0x199, 0x1a0, 0x1a7, 0x1af, 0x1b6, 0x1bd, 0x1c4,
	0x1cc, 0x1d3, 0x1db, 0x1e2, 0x1e9, 0x1f1, 0x1f8, 0x200, 0x207, 0x20f, 0x217, 0x21e, 0x226, 0x22d, 0x235, 0x23d,
	0x245, 0x24c, 0x254, 0x25c, 0x264, 0x26c, 0x274, 0x27b, 0x283, 0x28b, 0x293, 0x29b, 0x2a3, 0x2ab, 0x2b3, 0x2bc,
	0x2c4, 0x2cc, 0x2d4, 0x2dc, 0x2e4, 0x2ed, 0x2f5, 0x2fd, 0x305, 0x30e, 0x316, 0x31e, 0x327, 0x32f, 0x337, 0x340,
	0x348, 0x351, 0x359, 0x362, 0x36a, 0x373, 0x37b, 0x384, 0x38d, 0x395, 0x39e, 0x3a6, 0x3af, 0x3b8, 0x3c1, 0x3c9,
	0x3d2, 0x3db, 0x3e4, 0x3ec, 0x3f5, 0x3fe, 0x407, 0x410, 0x419, 0x422, 0x42b, 0x433, 0x43c, 0x445, 0x44e, 0x457,
	0x460, 0x469, 0x473, 0x47c, 0x485, 0x48e, 0x497, 0x4a0, 0x4a9, 0x4b2, 0x4bc, 0x4c5, 0x4ce, 0x4d7, 0x4e1, 0x4ea,
	0x4f3, 0x4fc, 0x506, 0x50f, 0x518, 0x522, 0x52b, 0x535, 0x53e, 0x548, 0x551, 0x55a, 0x564, 0x56d, 0x577, 0x580,
	0x58a, 0x594, 0x59d, 0x5a7, 0x5b0, 0x5ba, 0x5c4, 0x5cd, 0x5d7, 0x5e0, 0x5ea, 0x5f4, 0x5fe, 0x607, 0x611, 0x61b,
	0x625, 0x62e, 0x638, 0x642, 0x64c, 0x656, 0x660, 0x669, 0x673, 0x67d, 0x687, 0x691, 0x69b, 0x6a5, 0x6af, 0x6b9,
	0x6c3, 0x6cd, 0x6d7, 0x6e1, 0x6eb, 0x6f5, 0x6ff, 0x709, 0x713, 0x71d, 0x727, 0x732, 0x73c, 0x746, 0x750, 0x75a,
	0x764, 0x76f, 0x779, 0x783, 0x78d, 0x798, 0x7a2, 0x7ac, 0x7b7, 0x7c1, 0x7cb, 0x7d6, 0x7e0, 0x7ea, 0x7f5, 0x7ff,
};

/*
 * The panel hangs on DSIM0 at 0x19EB0000. S-Boot's DT NAMES the node drmdsim@0x19EC0000, its reg says 0x19eb0000; the
 * block at 0x19EC0000 is the unused DSIM1: it swallows 20 packets and then blocks, and nothing reaches the panel.
 * The hardware itself fits commands between frames (CMD_TE_CTRL0/1 are set up by the bootloader), so queue all five
 * and wait for empty FIFOs, like Samsung's dsim_wr_data. Never reset here: this link carries the picture.
 */
static bool fifo_empty(void)
{
	return (readl(ds + R_FIFOCTRL) & F_EMPTY) == F_EMPTY;
}

static bool wait_empty(void)
{
	int i;

	for (i = 0; i < 1000; i++) {		/* 50 ms or more, Samsung's limit */
		if (fifo_empty())
			return true;
		usleep_range(50, 100);
	}
	return false;
}

static void lng(u32 payload)		/* 3-byte DCS long write */
{
	writel(payload, ds + R_PAYLOAD);
	writel(0x39 | 3 << 8, ds + R_PKTHDR);
}

static void shrt(u32 cmd, u32 par)	/* DCS short write, 1 parameter */
{
	writel(0x15 | cmd << 8 | par << 16, ds + R_PKTHDR);
}

static bool send_level(unsigned int v)
{
	ktime_t t = ktime_get();

	if (!wait_empty())
		return false;
	lng(0x5a5af0);
	shrt(0x53, 0x28);
	lng(0x51 | (v >> 8) << 8 | (v & 0xff) << 16);
	shrt(0xf7, 0x0f);
	lng(0xa5a5f0);
	if (!wait_empty())
		return false;
	us_last = ktime_us_delta(ktime_get(), t);
	us_max = max(us_max, us_last);
	return true;
}

static void bl_fn(struct work_struct *w)
{
	int want;

	mutex_lock(&lk);
	while (!asleep && (want = READ_ONCE(level)) != sent && !dead) {
		if (send_level(brt[want])) {
			sent = want;
			n_set++;
			continue;
		}
		dead = true;
		pr_err("kxbl: command FIFO stuck (%08x), brightness stopped until reboot\n", readl(ds + R_FIFOCTRL));
	}
	mutex_unlock(&lk);
}

static int level_set(const char *val, const struct kernel_param *kp)
{
	unsigned int l;
	int r = kstrtouint(val, 0, &l);

	if (r)
		return r;
	if (l > 255 || !ds)
		return -EINVAL;
	WRITE_ONCE(level, l);
	schedule_work(&bl_work);
	return 0;
}

static void cmd0(u32 cmd)		/* DCS short write, no parameter */
{
	writel(0x05 | cmd << 8, ds + R_PKTHDR);
}

/*
 * sleep 1: Samsung's display-off and exit sequences (28h; F7h 0F; 10h; 120 ms). sleep 0: 11h, 120 ms, brightness, 29h.
 * The panel keeps its power and registers, so no init sequence is repeated.
 */
static int panel_sleep(bool on)
{
	int r = -EIO;

	mutex_lock(&lk);
	if ((dead && on) || on == asleep) {
		r = on == asleep ? 0 : -EIO;
		goto out;
	}
	if (!wait_empty())
		goto out;
	if (on) {
		lng(0xa5a59f);
		cmd0(0x28);
		lng(0x5a5a9f);
		if (!wait_empty())
			goto out;
		msleep(20);
		lng(0xa5a59f);
		lng(0x5a5af0);
		shrt(0xf7, 0x0f);
		cmd0(0x10);
		lng(0xa5a5f0);
		lng(0x5a5a9f);
		asleep = true;
		lit = false;
		n_sleep++;
		if (!wait_empty())
			goto out;
		msleep(120);
	} else {
		cmd0(0x11);
		if (!wait_empty())
			goto out;
		msleep(120);
		if (level >= 0 && send_level(brt[level]))
			sent = level;
		asleep = false;		/* 29h follows from display_on(), after the first new frame */
		n_wake++;
	}
	r = 0;
out:
	if (r) {
		n_fail++;
		pr_err("kxbl: panel sleep=%d rc=%d fifo %08x\n", on, r, readl(ds + R_FIFOCTRL));
	}
	mutex_unlock(&lk);
	return r;
}

static int display_on(void)
{
	int r = 0;

	mutex_lock(&lk);
	if (!asleep && !lit) {
		r = -EIO;
		if (wait_empty()) {
			lng(0xa5a59f);
			cmd0(0x29);
			lng(0x5a5a9f);
			if (wait_empty()) {
				lit = true;
				r = 0;
			}
		}
	}
	mutex_unlock(&lk);
	return r;
}

/* off: sleep 0.5 s after the crtc went off. on: 29h, or a retry of a wake that failed */
static void pw_fn(struct work_struct *w)
{
	if (!READ_ONCE(want_on)) {
		panel_sleep(true);
		return;
	}
	if (panel_sleep(false) || display_on())
		schedule_delayed_work(&pw_work, HZ / 4);
	schedule_work(&bl_work);
}

/* called by kxdecon: on = before the first frame (blocks about 120 ms if the panel sleeps), off = after the last one */
void kxbl_panel_power(bool on);
void kxbl_panel_power(bool on)
{
	if (!ds || (!on && !autosleep))
		return;
	WRITE_ONCE(want_on, on);
	if (!on) {
		mod_delayed_work(system_wq, &pw_work, HZ / 2);
		return;
	}
	cancel_delayed_work_sync(&pw_work);
	panel_sleep(false);
	mod_delayed_work(system_wq, &pw_work, msecs_to_jiffies(50));
}
EXPORT_SYMBOL_GPL(kxbl_panel_power);

static int sleep_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int r = kstrtobool(val, &on);

	if (r || !ds)
		return r ?: -ENODEV;
	r = panel_sleep(on);
	if (!r && !on)
		r = display_on();
	if (!r)
		schedule_work(&bl_work);
	return r;
}

static int sleep_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", asleep);
}

static const struct kernel_param_ops sleep_ops = { .set = sleep_set, .get = sleep_get };
module_param_cb(sleep, &sleep_ops, NULL, 0644);

static int level_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", level);
}

static const struct kernel_param_ops level_ops = { .set = level_set, .get = level_get };
module_param_cb(level, &level_ops, NULL, 0644);

/*
 * seq: raw DCS packets for panel experiments, "9f a5 a5;f0 5a 5a;w17;60 01". w<ms> waits. Each packet must leave the FIFO
 * before the next; the first failure stops the list. Same lock as brightness and panel sleep.
 */
static char seq_res[96] = "none";

static int seq_set(const char *val, const struct kernel_param *kp)
{
	char *buf = kstrdup(val, GFP_KERNEL), *p = buf, *item;
	int n = 0, r = 0;

	if (!buf)
		return -ENOMEM;
	mutex_lock(&lk);
	if (dead || asleep)
		r = -EBUSY;
	while (!r && (item = strsep(&p, ";"))) {
		u8 b[160];
		int len = 0, i;
		char *t;

		item = strim(item);
		if (!*item)
			continue;
		if (*item == 'w') {
			unsigned int ms;

			if (kstrtouint(item + 1, 10, &ms) || ms > 1000) {
				r = -EINVAL;
				break;
			}
			msleep(ms);
			continue;
		}
		while ((t = strsep(&item, " "))) {
			if (!*t)
				continue;
			if (len == sizeof(b) || kstrtou8(t, 16, &b[len])) {
				r = -EINVAL;
				break;
			}
			len++;
		}
		if (r || !len)
			break;
		if (len == 1) {
			writel(0x05 | b[0] << 8, ds + R_PKTHDR);
		} else if (len == 2) {
			shrt(b[0], b[1]);
		} else {
			for (i = 0; i < len; i += 4) {
				u32 w = 0;
				int k;

				for (k = 0; k < 4 && i + k < len; k++)
					w |= (u32)b[i + k] << (8 * k);
				writel(w, ds + R_PAYLOAD);
			}
			writel(0x39 | (len & 0xffff) << 8, ds + R_PKTHDR);
		}
		if (!wait_empty()) {
			r = -EIO;
			break;
		}
		n++;
	}
	snprintf(seq_res, sizeof(seq_res), "sent=%d rc=%d fifo=%08x", n, r, readl(ds + R_FIFOCTRL));
	mutex_unlock(&lk);
	kfree(buf);
	return r;
}

static int seq_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%s\n", seq_res);
}

static const struct kernel_param_ops seq_ops = { .set = seq_set, .get = seq_get };
module_param_cb(seq, &seq_ops, NULL, 0600);

static int stats_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "want=%d sent=%d count=%llu us_last=%lld us_max=%lld dead=%d asleep=%d lit=%d sleeps=%llu wakes=%llu pfail=%llu fifo=%08x intsrc=%08x\n", level,
			  sent, n_set, us_last, us_max, dead, asleep, lit, n_sleep, n_wake, n_fail, readl(ds + R_FIFOCTRL), readl(ds + R_INTSRC));
}

static const struct kernel_param_ops stats_ops = { .get = stats_get };
module_param_cb(stats, &stats_ops, NULL, 0444);

static int __init kxbl_init(void)
{
	u32 v, c, r;

	ds = ioremap(0x19eb0000, 0x300);
	if (!ds)
		return -ENOMEM;
	v = readl(ds + R_VERSION);
	c = readl(ds + R_CONFIG);
	r = readl(ds + R_RESOL);
	if (v != 0x02090000 || (c & BIT(18)) || (c & 0x1f) != 0x1f || r >> 16 != 3088 || !fifo_empty()) {
		pr_err("kxbl: refusing: version %08x config %08x resol %08x fifo %08x\n", v, c, r, readl(ds + R_FIFOCTRL));
		iounmap(ds);
		ds = NULL;
		return -ENODEV;
	}
	pr_info("kxbl: ready\n");
	return 0;
}

static void __exit kxbl_exit(void)
{
	cancel_delayed_work_sync(&pw_work);
	panel_sleep(false);
	display_on();
	cancel_work_sync(&bl_work);
	iounmap(ds);
}
module_init(kxbl_init);
module_exit(kxbl_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("b0s 6.17: panel brightness over DSIM command mode");
