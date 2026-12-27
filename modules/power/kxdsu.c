// SPDX-License-Identifier: GPL-2.0
/*
 * kxdsu: shared CPU cache (DSU) clock follows the CPU clocks on Exynos 2200, like Samsung's exynos-dsufreq on 5.10.
 * Table = "dm-table" nodes of the stock device tree (CPU step -> lowest DSU step). Never above 1824 MHz, the stock limit:
 * 2208 MHz (also in the firmware's list) froze cores 6 and 7 on 27 Dec 2026.
 * Up: before the CPU gets faster. Down: 100 ms after nobody needs it.
 *  /sys/module/kxdsu/parameters/ on (1/0), cur, sent, fail, hold_ms, floor (kHz)
 */
#include <linux/module.h>
#include <linux/cpufreq.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/mutex.h>

#define DSU_ID	6
#define REST	1056000		/* asked for when switched off; near what the bootloader leaves */
#define TOP	1824000
int kxg3d_acpm_req(u32 id, u32 khz, u32 op);

struct lv { u32 cpu, dsu; };
static const struct lv t0[] = { { 576000, 384000 }, { 768000, 528000 }, { 960000, 624000 }, { 1152000, 768000 }, { 1344000, 912000 }, { 1536000, 1008000 }, { 1728000, 1152000 }, { ~0u, 1152000 } };
static const struct lv t1[] = { { 576000, 288000 }, { 768000, 528000 }, { 960000, 624000 }, { 1152000, 768000 }, { 1344000, 912000 }, { 1536000, 1008000 }, { 1728000, 1152000 }, { 1920000, 1248000 },
	{ 2112000, 1392000 }, { 2304000, 1536000 }, { 2400000, 1584000 }, { ~0u, 1728000 } };
static u32 want[3], cur, sent, fail, hold_ms = 100, floor_khz;
static bool on = true;
static DEFINE_MUTEX(lk);
module_param(cur, uint, 0444);
module_param(sent, uint, 0444);
module_param(fail, uint, 0444);
module_param(hold_ms, uint, 0644);
module_param_named(floor, floor_khz, uint, 0644);

static u32 need(void) { return clamp(max3(want[0], want[1], max(want[2], floor_khz)), 288000u, (u32)TOP); }

static int put(u32 khz)			/* lk held */
{
	int i, r = 0;

	if (khz == cur)
		return 0;
	for (i = 0; i < 8; i++) {
		r = kxg3d_acpm_req(DSU_ID, khz, 7);
		if (r != -EBUSY)
			break;
		usleep_range(200, 400);
	}
	if (r) {
		fail++;
		return r;
	}
	cur = khz;
	sent++;
	return 0;
}
static void down_fn(struct work_struct *w)
{
	mutex_lock(&lk);
	if (on)
		put(need());
	mutex_unlock(&lk);
}
static DECLARE_DELAYED_WORK(dn, down_fn);

static int note(struct notifier_block *nb, unsigned long ev, void *p)
{
	struct cpufreq_freqs *f = p;
	int c = f->policy->cpu, k = c < 4 ? 0 : c < 7 ? 1 : 2;
	const struct lv *t = k ? t1 : t0;

	if (!(ev == CPUFREQ_PRECHANGE && f->new > f->old) && !(ev == CPUFREQ_POSTCHANGE && f->new < f->old))
		return NOTIFY_DONE;
	while (t->cpu < f->new)
		t++;
	mutex_lock(&lk);
	want[k] = t->dsu;
	if (on && need() > cur)
		put(need());
	else if (on && need() < cur)
		schedule_delayed_work(&dn, msecs_to_jiffies(hold_ms));
	mutex_unlock(&lk);
	return NOTIFY_OK;
}
static struct notifier_block nb = { .notifier_call = note };

static int on_set(const char *v, const struct kernel_param *kp)
{
	bool n;
	int r = kstrtobool(v, &n);

	if (r)
		return r;
	mutex_lock(&lk);
	on = n;
	put(on ? need() : REST);
	mutex_unlock(&lk);
	return 0;
}
static const struct kernel_param_ops on_ops = { .set = on_set, .get = param_get_bool };
module_param_cb(on, &on_ops, &on, 0644);

static int __init kxdsu_init(void)
{
	static const int first[3] = { 0, 4, 7 };
	int k, r;

	for (k = 0; k < 3; k++) {
		u32 f = cpufreq_quick_get(first[k]);
		const struct lv *t = k ? t1 : t0;

		while (t->cpu < f)
			t++;
		want[k] = f ? t->dsu : 1152000;
	}
	mutex_lock(&lk);
	r = on ? put(need()) : 0;
	mutex_unlock(&lk);
	if (r)
		return r;
	r = cpufreq_register_notifier(&nb, CPUFREQ_TRANSITION_NOTIFIER);
	pr_info("kxdsu: cache clock follows the CPU, now %u kHz (%d)\n", cur, r);
	return r;
}
static void __exit kxdsu_exit(void)
{
	cpufreq_unregister_notifier(&nb, CPUFREQ_TRANSITION_NOTIFIER);
	cancel_delayed_work_sync(&dn);
	mutex_lock(&lk);
	put(REST);
	mutex_unlock(&lk);
}
module_init(kxdsu_init);
module_exit(kxdsu_exit);
MODULE_DESCRIPTION("Exynos 2200: DSU clock follows the CPU clocks");
MODULE_LICENSE("GPL");
