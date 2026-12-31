// SPDX-License-Identifier: MIT
/*
 * amdgpu_xclipse_ifpo.c - inter-frame power-off (IFPO) of the Xclipse 920 G3D core on mainline amdgpu.
 * Sequences: sgpu vangogh_lite_gc.c + cal-if g3dcore_ifpo_off_evt1_1 / g3dcore_on_evt1_1, proven on this phone with
 * kxifpo6.ko (2026-12-18, 60/60 cycles).
 *
 * Safety model: once enabled, every GC register access (amdgpu_device_rreg/wreg) and every gfx doorbell goes through
 * ifpo.lock and wakes the core first, so nothing in this driver can touch GC while it is off (= SError).
 * The core goes off only when: no holder (IRQ handler), all fences signalled, IH ring empty, CP/CPF idle, RLC reports
 * idle (BG3D STATUS bit 4) and nothing touched GC for delay_us.
 * Kill switch: echo 0 > /sys/module/amdgpu/parameters/xclipse_ifpo (wakes the core and keeps it on).
 */
#include <linux/hrtimer.h>
#include <linux/log2.h>
#include <linux/interrupt.h>
#include <linux/arm-smccc.h>
#include <linux/workqueue.h>
#include "amdgpu.h"
#include "amdgpu_ih.h"

/* GC byte offsets */
#define R_GRBM_STATUS		0x8010
#define R_CPF_STATUS		0x821c
#define R_CP_ME_CNTL		0x86d8
#define R_WPTR_POLL_CNTL	0x8708
#define R_MEC_DB_LOWER		0xc170
#define R_MEC_DB_UPPER		0xc174
#define R_CP_INT_CNTL		0xc1a8
#define R_CP_PQ_STATUS		0xc2e0
#define R_GFX_INDEX		0x30800
#define R_CP_PERFMON_CNTL	0x36020
#define R_GIH_WPTR		0x33d10
#define R_RLC_TIMER3		0x3b054
#define R_RLC_PG_CNTL		0x3b10c
#define R_RLC_OVR		0x3b120
#define R_RLC_CGCG		0x3b124
#define R_RLC_AON_WGP		0x3b14c
#define R_RLC_INT_DIS0		0x3b1f0
#define R_RLC_SRM_CNTL		0x3b200
#define R_RLC_SAFE		0x3b280
#define R_RLC_CGCG3D		0x3b314

enum { IFS_ON, IFS_OFFING, IFS_OFF, IFS_DEAD };

static struct {
	spinlock_t lock;
	struct amdgpu_device *adev;
	void __iomem *pmu, *pmuset, *cmu, *pwr, *strmux, *ddd, *gc;
	int state, want, hold;
	u32 rlc_run;			/* idle checks in a row that found the RLC busy with all work done */
	bool mapped, setup;
	u32 dmux, pll0, pll1;
	ktime_t last, t_off, t_on, t_en;
	struct hrtimer timer;
	struct work_struct work;
	/* statistics */
	u64 n_off, n_on, n_refused, n_pqfix, n_regwake, n_dbwake, n_irqoff;
	u64 off_ns, on_ns, on_max_ns, offack_ns, offack_max_ns;
	ktime_t t_ack;
	u32 w_s, w_v, w_p;		/* STATUS, VGPIO, PMU2288 as found at the last wake */
	u64 n_extwake, n_stale, n_wfail, n_wretry, n_settle;
	u64 b_hold, b_recent, b_fence, b_ih, b_cp, b_rlc, b_perf;
} ifpo = { .lock = __SPIN_LOCK_UNLOCKED(ifpo.lock) };

bool xclipse_ifpo_active;	/* set on first enable, never cleared: routes register access through the lock */
static int delay_us = 1000;
module_param_named(xclipse_ifpo_delay_us, delay_us, int, 0644);
MODULE_PARM_DESC(xclipse_ifpo_delay_us, "Xclipse IFPO: idle time before the G3D core is switched off (us)");

static bool ifpo_strict = true;
module_param_named(xclipse_ifpo_strict, ifpo_strict, bool, 0644);
MODULE_PARM_DESC(xclipse_ifpo_strict, "Xclipse IFPO: wake only from a settled off state (default 1; 0 = old race, test only)");
static int settle_us = 20;
module_param_named(xclipse_ifpo_settle_us, settle_us, int, 0644);
MODULE_PARM_DESC(xclipse_ifpo_settle_us, "Xclipse IFPO: least time between the settled off state and a wake (us)");
static int race_us = -1;
module_param_named(xclipse_ifpo_race_us, race_us, int, 0644);
MODULE_PARM_DESC(xclipse_ifpo_race_us, "Xclipse IFPO test: wake this many us after every off request (-1 = off)");
static int trace_n;
module_param_named(xclipse_ifpo_trace, trace_n, int, 0644);
MODULE_PARM_DESC(xclipse_ifpo_trace, "Xclipse IFPO test: log the next N power-offs state by state");

static void rmw(void __iomem *a, u32 mask, u32 val)
{
	writel((readl(a) & ~mask) | (val & mask), a);
}

static bool wait32(void __iomem *a, u32 m, u32 v, int us)
{
	ktime_t t0 = ktime_get();

	do {
		if ((readl(a) & m) == v)
			return true;
		cpu_relax();
	} while (ktime_us_delta(ktime_get(), t0) < us);
	return (readl(a) & m) == v;
}

static bool core_is_off(void)
{
	return !(readl(ifpo.pwr + 8) & 0x3) && !(readl(ifpo.pmu + 0x2284) & 1);
}

static bool power_good(void)
{
	return readl(ifpo.pmu + 0x0a10) & 0x80;
}

/* The power-good input stays high for a while after the core reports off. A wake in that window took the old
 * power-good for a new one and opened the core without a supply (reboot of 2026-12-19). */
static bool settled(void)
{
	return core_is_off() && (!ifpo_strict || !power_good());
}

static void trace_off(void)
{
	static struct { u32 us, s, p, q, v; } t[24];
	u32 s, pm, q, v;
	int n = 0, i;
	s64 us;

	do {
		s = readl(ifpo.pwr + 8);
		pm = readl(ifpo.pmu + 0x2284);
		q = readl(ifpo.pmu + 0x2288);
		v = readl(ifpo.pmu + 0x0a10);
		us = ktime_us_delta(ktime_get(), ifpo.t_off);
		if (!n || t[n - 1].s != s || t[n - 1].p != pm || t[n - 1].q != q || t[n - 1].v != v) {
			t[n].us = us; t[n].s = s; t[n].p = pm; t[n].q = q; t[n].v = v;
			n++;
		}
	} while (n < 24 && us < 600);
	for (i = 0; i < n; i++)
		pr_info("xclipse-ifpo: trace %u us STATUS %08x PMU %x/%x VGPIO %08x\n", t[i].us, t[i].s, t[i].p, t[i].q, t[i].v);
}

static void arm(void)
{
	hrtimer_start(&ifpo.timer, us_to_ktime(max(delay_us, 100)), HRTIMER_MODE_REL);
}

static void dead(const char *why)
{
	ifpo.state = IFS_DEAD;
	ifpo.want = 0;
	ifpo.adev->no_hw_access = true;		/* a closed core must never be touched again */
	pr_emerg("xclipse-ifpo: DEAD: %s (STATUS %08x PMU %08x VGPIO %08x)\n", why, readl(ifpo.pwr + 8),
		 readl(ifpo.pmu + 0x2284), readl(ifpo.pmu + 0x0a10));
}

/* off request was never executed and the core is still up: put the clocks and the request back */
static void undo_off(void)
{
	u32 s = readl(ifpo.pwr + 8);

	if (!(s & BIT(31)) || !(s & BIT(1)) || !(readl(ifpo.pmu + 0x2284) & 1)) {
		dead("partial power-off");
		return;
	}
	rmw(ifpo.cmu + 0x0860, 1, 1);
	rmw(ifpo.strmux, 1, 1);
	writel(ifpo.dmux, ifpo.cmu + 0x100c);
	rmw(ifpo.pwr + 4, 0x3f, 0x2a);
	udelay(100);
	if (!(readl(ifpo.pwr + 8) & BIT(31))) {
		dead("not ready after undo");
		return;
	}
	writel(2, ifpo.gc + R_RLC_SRM_CNTL);
	ifpo.state = IFS_ON;
	ifpo.last = ktime_get();
	ifpo.n_refused++;
	enable_irq(ifpo.adev->irq.irq);
	if (ifpo.n_refused >= 5 && ifpo.want) {
		ifpo.want = 0;
		pr_err("xclipse-ifpo: 5 refused power-offs, IFPO switched off (GPU stays on)\n");
	}
}

/* lock held */
static void power_on(void)
{
	struct arm_smccc_res res;
	ktime_t t0;
	s64 d;
	int try;

	if (ifpo.state == IFS_ON || ifpo.state == IFS_DEAD)
		return;
	t0 = ktime_get();
	if (ifpo.state == IFS_OFFING) {
		while (!settled()) {
			if (ktime_us_delta(ktime_get(), ifpo.t_off) > 20000) {
				undo_off();
				return;
			}
			cpu_relax();
		}
		ifpo.state = IFS_OFF;
		ifpo.t_ack = ktime_get();
	}
	if (ifpo_strict) {
		if (power_good()) {
			ifpo.n_stale++;
			if (!wait32(ifpo.pmu + 0x0a10, 0x80, 0, 5000))
				pr_warn_ratelimited("xclipse-ifpo: power-good still high before a wake\n");
		}
		while (ktime_us_delta(ktime_get(), ifpo.t_ack) < min(settle_us, 1000)) {
			ifpo.n_settle++;
			udelay(1);
		}
	}
	try = 0;
again:
	ifpo.w_s = readl(ifpo.pwr + 8);
	ifpo.w_v = readl(ifpo.pmu + 0x0a10);
	ifpo.w_p = readl(ifpo.pmu + 0x2288);
	rmw(ifpo.pwr + 4, 0x3f, 0x28);
	rmw(ifpo.cmu + 0x0100, 0x10, 0);
	writel(0x38000002, ifpo.cmu + 0x0104);
	writel(0xa, ifpo.pmuset + 0x3ef0);
	if (!wait32(ifpo.pmu + 0x0a10, 0x80, 0x80, 20000)) {
		dead("no VGPIO power-good");
		return;
	}
	udelay(60);
	rmw(ifpo.pwr + 4, 0x3f, 0x2a);
	if (!wait32(ifpo.pwr + 8, 0x2, 0x2, 3000) || !wait32(ifpo.pmu + 0x2284, 1, 1, 3000)) {
		ifpo.n_wfail++;
		pr_emerg("xclipse-ifpo: wake failed (try %d, %lld us after off): found STATUS %08x PMU %x VGPIO %08x, now STATUS %08x PMU %x/%x VGPIO %08x\n",
			try, ktime_us_delta(t0, ifpo.t_off), ifpo.w_s, ifpo.w_p, ifpo.w_v, readl(ifpo.pwr + 8),
			readl(ifpo.pmu + 0x2284), readl(ifpo.pmu + 0x2288), readl(ifpo.pmu + 0x0a10));
		if (try++ < 3 && !(readl(ifpo.pmu + 0x2284) & 1)) {
			/* still closed: take the request back, let the supply drop, ask again */
			rmw(ifpo.pwr + 4, 0x3f, 0x29);
			if (!wait32(ifpo.pmu + 0x0a10, 0x80, 0, 3000))
				pr_emerg("xclipse-ifpo: supply did not drop (STATUS %08x VGPIO %08x)\n",
					readl(ifpo.pwr + 8), readl(ifpo.pmu + 0x0a10));
			udelay(100);
			ifpo.n_wretry++;
			goto again;
		}
		dead("core did not power on");
		return;
	}
	if (try)
		pr_emerg("xclipse-ifpo: wake recovered after %d retries\n", try);
	rmw(ifpo.ddd + 0x700, 1, 1);
	rmw(ifpo.strmux, 1, 1);
	rmw(ifpo.cmu + 0x0860, 1, 1);
	arm_smccc_smc(0x82000410, 1, 0x16c10204, 2, 0, 0, 0, 0, &res);	/* exynos_pd_tz_restore */
	writel(ifpo.dmux, ifpo.cmu + 0x100c);
	rmw(ifpo.cmu + 0x0100, 0x10, ifpo.pll0);
	wait32(ifpo.cmu + 0x0100, 0x10000, 0, 1000);
	writel(ifpo.pll1, ifpo.cmu + 0x0104);
	if (!wait32(ifpo.pwr + 8, BIT(31), BIT(31), 50000)) {
		dead("GPU_READY did not come back");
		return;
	}
	writel(2, ifpo.gc + R_RLC_SRM_CNTL);
	/* the restore switches the compute doorbells on; there is no compute queue, so the next gfx doorbell
	 * would be latched as compute work and keep CPF (and the RLC) busy for ever */
	writel(0, ifpo.gc + R_CP_PQ_STATUS);
	readl(ifpo.gc + R_CP_PQ_STATUS);	/* must land before the doorbell that follows */
	writel(0x01000000, ifpo.gc + R_CP_ME_CNTL);	/* CE halted, as before the power-off */
	ifpo.state = IFS_ON;
	ifpo.t_on = ifpo.last = ktime_get();
	d = ktime_to_ns(ktime_sub(ifpo.t_on, t0));
	ifpo.on_ns += d;
	if (d > ifpo.on_max_ns)
		ifpo.on_max_ns = d;
	ifpo.off_ns += ktime_to_ns(ktime_sub(ifpo.t_on, ifpo.t_off));
	ifpo.n_on++;
	enable_irq(ifpo.adev->irq.irq);
	arm();
}

/* lock held; true = off requested */
static bool try_off(void)
{
	struct amdgpu_device *adev = ifpo.adev;
	struct amdgpu_ring *ring = &adev->gfx.gfx_ring[0];
	u32 s;

	if (!ifpo.want || ifpo.state != IFS_ON)
		return false;
	if (ifpo.hold) {
		ifpo.b_hold++;
		return false;			/* the put re-arms */
	}
	if (atomic_read(&ring->fence_drv.last_seq) != ring->fence_drv.sync_seq) {
		ifpo.b_fence++;
		return false;			/* the completion interrupt re-arms */
	}
	if (ktime_us_delta(ktime_get(), ifpo.last) < max(delay_us, 100) - 20) {
		ifpo.b_recent++;
		goto again;
	}
	/* BG3D STATUS first: it is outside GC. Any GC read makes the RLC drop its idle bit for a while. */
	s = readl(ifpo.pwr + 8);
	if (!(s & BIT(31)) || (s & 0x13) != 0x13) {
		ifpo.b_rlc++;
		ifpo.rlc_run++;
		/* seldom, because the read itself keeps the RLC busy for a while: a doorbell latched as compute work? */
		if ((s & BIT(31)) && ifpo.rlc_run >= 8 && is_power_of_2(ifpo.rlc_run) &&
		    (readl(ifpo.gc + R_CP_PQ_STATUS) & 3)) {
			writel(0, ifpo.gc + R_CP_PQ_STATUS);
			readl(ifpo.gc + R_CP_PQ_STATUS);
			ifpo.n_pqfix++;
			pr_info_ratelimited("xclipse-ifpo: released a latched compute doorbell (check %u)\n", ifpo.rlc_run);
		}
		if (ifpo.rlc_run > 100) {	/* really stuck: 20 looks a second are enough */
			hrtimer_start(&ifpo.timer, ms_to_ktime(50), HRTIMER_MODE_REL);
			return false;
		}
		goto again;
	}
	ifpo.rlc_run = 0;
	if (readl(ifpo.gc + R_CP_PERFMON_CNTL) & 0xff) {
		ifpo.b_perf++;
		goto again;
	}
	if ((readl(ifpo.gc + R_GIH_WPTR) & adev->irq.ih.ptr_mask) != adev->irq.ih.rptr) {
		ifpo.b_ih++;
		goto again;
	}
	s = readl(ifpo.gc + R_CPF_STATUS);
	if ((s & BIT(27)) && (readl(ifpo.gc + R_CP_PQ_STATUS) & 3)) {
		writel(0, ifpo.gc + R_CP_PQ_STATUS);
		ifpo.n_pqfix++;
		goto again;
	}
	if (s || (readl(ifpo.gc + R_GRBM_STATUS) & (BIT(31) | BIT(29)))) {
		ifpo.b_cp++;
		goto again;
	}

	disable_irq_nosync(adev->irq.irq);
	writel(3, ifpo.gc + R_RLC_SRM_CNTL);
	readl(ifpo.gc + R_RLC_SRM_CNTL);
	ifpo.dmux = readl(ifpo.cmu + 0x100c);
	ifpo.pll0 = readl(ifpo.cmu + 0x0100);
	ifpo.pll1 = readl(ifpo.cmu + 0x0104);
	rmw(ifpo.cmu + 0x100c, 1, 0);
	rmw(ifpo.cmu + 0x0860, 1, 0);
	rmw(ifpo.strmux, 1, 0);
	ifpo.state = IFS_OFFING;
	ifpo.t_off = ktime_get();
	rmw(ifpo.pwr + 4, 0x3f, 0x29);
	return true;
again:
	arm();
	return false;
}

static void off_work(struct work_struct *w)
{
	unsigned long f;
	bool off, wait;
	s64 d;

	spin_lock_irqsave(&ifpo.lock, f);
	off = try_off();
	spin_unlock_irqrestore(&ifpo.lock, f);
	if (!off)
		return;
	if (trace_n > 0 || race_us >= 0) {
		spin_lock_irqsave(&ifpo.lock, f);
		if (trace_n > 0 && ifpo.state == IFS_OFFING) {
			trace_n--;
			trace_off();
		} else if (race_us >= 0 && ifpo.state == IFS_OFFING) {
			while (ktime_us_delta(ktime_get(), ifpo.t_off) < min(race_us, 2000))
				cpu_relax();
			power_on();
		}
		spin_unlock_irqrestore(&ifpo.lock, f);
	}
	do {
		usleep_range(60, 120);
		wait = false;
		spin_lock_irqsave(&ifpo.lock, f);
		if (ifpo.state == IFS_OFFING) {
			d = ktime_to_ns(ktime_sub(ktime_get(), ifpo.t_off));
			if (settled()) {
				ifpo.t_ack = ktime_get();
				ifpo.state = IFS_OFF;
				ifpo.n_off++;
				ifpo.offack_ns += d;
				if (d > ifpo.offack_max_ns)
					ifpo.offack_max_ns = d;
			} else if (d > 20 * NSEC_PER_MSEC) {
				undo_off();
			} else {
				wait = true;
			}
		}
		spin_unlock_irqrestore(&ifpo.lock, f);
	} while (wait);
}

static enum hrtimer_restart timer_fn(struct hrtimer *t)
{
	queue_work(system_highpri_wq, &ifpo.work);
	return HRTIMER_NORESTART;
}

/* ---- hooks ---- */
u32 xclipse_ifpo_rreg(u32 byte_off)
{
	unsigned long f;
	u32 v = 0;

	spin_lock_irqsave(&ifpo.lock, f);
	if (ifpo.state != IFS_ON) {
		ifpo.n_regwake++;
		power_on();
	}
	if (ifpo.state == IFS_ON)
		v = readl(ifpo.gc + byte_off);
	ifpo.last = ktime_get();
	spin_unlock_irqrestore(&ifpo.lock, f);
	return v;
}

void xclipse_ifpo_wreg(u32 byte_off, u32 v)
{
	unsigned long f;

	spin_lock_irqsave(&ifpo.lock, f);
	if (ifpo.state != IFS_ON) {
		ifpo.n_regwake++;
		power_on();
	}
	if (ifpo.state == IFS_ON)
		writel(v, ifpo.gc + byte_off);
	ifpo.last = ktime_get();
	spin_unlock_irqrestore(&ifpo.lock, f);
}

void xclipse_ifpo_doorbell(struct amdgpu_ring *ring)
{
	struct amdgpu_device *adev = ring->adev;
	unsigned long f;

	spin_lock_irqsave(&ifpo.lock, f);
	if (ifpo.state != IFS_ON) {
		ifpo.n_dbwake++;
		power_on();
	}
	if (ifpo.state == IFS_ON) {
		WDOORBELL64(ring->doorbell_index, ring->wptr);
		ifpo.rlc_run = 0;
		ifpo.last = ktime_get();
		arm();
	}
	spin_unlock_irqrestore(&ifpo.lock, f);
}

/* false = the core is off, the interrupt cannot be ours */
bool xclipse_ifpo_irq_get(void)
{
	unsigned long f;
	bool on;

	spin_lock_irqsave(&ifpo.lock, f);
	on = ifpo.state == IFS_ON;
	if (on)
		ifpo.hold++;
	else
		ifpo.n_irqoff++;
	spin_unlock_irqrestore(&ifpo.lock, f);
	return on;
}

void xclipse_ifpo_irq_put(void)
{
	unsigned long f;

	spin_lock_irqsave(&ifpo.lock, f);
	ifpo.hold--;
	if (ifpo.want)
		arm();
	spin_unlock_irqrestore(&ifpo.lock, f);
}

/* Keep the core on across something outside this driver that needs it, i.e. a G3D clock/voltage change by the power
 * firmware. Always paired. Must not be called from inside the driver with ifpo.lock held. */
void xclipse_ifpo_get(void)
{
	unsigned long f;

	spin_lock_irqsave(&ifpo.lock, f);
	if (ifpo.state != IFS_ON) {
		ifpo.n_extwake++;
		power_on();
	}
	ifpo.hold++;
	spin_unlock_irqrestore(&ifpo.lock, f);
}
EXPORT_SYMBOL_GPL(xclipse_ifpo_get);

void xclipse_ifpo_put(void)
{
	unsigned long f;

	spin_lock_irqsave(&ifpo.lock, f);
	ifpo.hold--;
	ifpo.last = ktime_get();
	if (ifpo.want)
		arm();
	spin_unlock_irqrestore(&ifpo.lock, f);
}
EXPORT_SYMBOL_GPL(xclipse_ifpo_put);

/* ---- enable / disable ---- */
static bool safe_mode(bool on)
{
	writel(on ? 3 : 1, ifpo.gc + R_RLC_SAFE);
	return wait32(ifpo.gc + R_RLC_SAFE, 0xffffffff, on ? 2 : 0, 20000);
}

/* stock order: gfx_v10_0_update_gfx_clock_gating(enable), vangogh_lite_ifpo_init, gui idle interrupts */
static int gpu_setup(void)
{
	void __iomem *gc = ifpo.gc;

	writel(0, gc + R_RLC_INT_DIS0);
	if (!safe_mode(true)) {
		writel(1, gc + R_RLC_SAFE);
		return -ETIMEDOUT;
	}
	writel(0xfffefc51, gc + R_RLC_OVR);
	writel(0x3601, gc + R_RLC_CGCG3D);
	writel(0x3601, gc + R_RLC_CGCG);
	writel(0xe0000000, gc + R_GFX_INDEX);
	writel(0, gc + R_RLC_AON_WGP);
	writel(0x1000, gc + R_RLC_TIMER3);
	writel(1, gc + R_RLC_PG_CNTL);
	writel(0x2a, ifpo.pwr + 4);
	if (!safe_mode(false))
		return -ETIMEDOUT;
	writel(0x00900100, gc + R_WPTR_POLL_CNTL);
	writel(readl(gc + R_CP_INT_CNTL) | 0x3c0000, gc + R_CP_INT_CNTL);	/* CP busy/idle signals to the RLC */
	return 0;
}

static int ifpo_enable(void)
{
	struct amdgpu_device *adev = ifpo.adev;
	struct amdgpu_ring *ring;
	unsigned long f;
	int r = 0, i;

	if (!adev || !adev->gfx.gfx_ring[0].sched.ready)
		return -ENODEV;
	if (!ifpo.mapped) {
		ifpo.pmu = ioremap(0x15860000, 0x4000);
		ifpo.pmuset = ioremap(0x1586c000, 0x4000);
		ifpo.cmu = ioremap(0x16c30000, 0x2000);
		ifpo.pwr = ioremap(0x16cd0000, 0x1000);
		ifpo.strmux = ioremap(0x16c80000, 0x1000);
		ifpo.ddd = ioremap(0x16c60000, 0x1000);
		ifpo.gc = adev->rmmio;
		if (!ifpo.pmu || !ifpo.pmuset || !ifpo.cmu || !ifpo.pwr || !ifpo.strmux || !ifpo.ddd)
			return -ENOMEM;
		INIT_WORK(&ifpo.work, off_work);
		hrtimer_setup(&ifpo.timer, timer_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		ifpo.mapped = true;
	}
	WRITE_ONCE(xclipse_ifpo_active, true);
	synchronize_rcu();			/* every later register access and IRQ sees the guard */
	synchronize_irq(adev->irq.irq);
	ring = &adev->gfx.gfx_ring[0];
	/* RLC safe mode is only granted between jobs: wait for an idle moment, never spin for it with IRQs off */
	for (i = 0; ; i++) {
		spin_lock_irqsave(&ifpo.lock, f);
		if (ifpo.state != IFS_ON || ifpo.want ||
		    (atomic_read(&ring->fence_drv.last_seq) == ring->fence_drv.sync_seq &&
		     !(readl(ifpo.gc + R_GRBM_STATUS) & BIT(31))))
			break;
		spin_unlock_irqrestore(&ifpo.lock, f);
		if (i >= 1000) {
			pr_info("xclipse-ifpo: enable: GPU never idle\n");
			return -EBUSY;
		}
		usleep_range(1000, 2000);
	}
	if (ifpo.state == IFS_DEAD) {
		r = -EIO;
	} else if (!ifpo.want) {
		power_on();
		ifpo.last = ktime_get();
		/* the settings survive power cycles and a disable; a second safe-mode request is not answered */
		r = ifpo.setup ? 0 : gpu_setup();
		if (!r) {
			ifpo.setup = true;
			ifpo.want = 1;
			ifpo.n_refused = 0;
			ifpo.t_en = ktime_get();
			arm();
		}
	}
	spin_unlock_irqrestore(&ifpo.lock, f);
	pr_info("xclipse-ifpo: enable -> %d (delay %d us)\n", r, delay_us);
	return r;
}

void xclipse_ifpo_stop(void)
{
	unsigned long f;

	if (!xclipse_ifpo_active)
		return;
	spin_lock_irqsave(&ifpo.lock, f);
	ifpo.want = 0;
	power_on();
	spin_unlock_irqrestore(&ifpo.lock, f);
	pr_info("xclipse-ifpo: disabled, core on (state %d)\n", ifpo.state);
}

void xclipse_ifpo_register(struct amdgpu_device *adev)
{
	ifpo.adev = adev;
}

static int p_set(const char *v, const struct kernel_param *kp)
{
	bool on;
	int r = kstrtobool(v, &on);

	if (r)
		return r;
	if (on)
		return ifpo_enable();
	xclipse_ifpo_stop();
	return 0;
}

static int p_get(char *b, const struct kernel_param *kp)
{
	return sysfs_emit(b, "%d\n", ifpo.want);
}
static const struct kernel_param_ops p_ops = { .set = p_set, .get = p_get };
module_param_cb(xclipse_ifpo, &p_ops, NULL, 0644);
MODULE_PARM_DESC(xclipse_ifpo, "Xclipse inter-frame power-off: write 1 to enable after the GPU is up, 0 to disable (default 0)");

static int s_get(char *b, const struct kernel_param *kp)
{
	static const char * const st[] = { "on", "offing", "off", "DEAD" };
	unsigned long f;
	u64 up, off;
	int n;

	spin_lock_irqsave(&ifpo.lock, f);
	up = ifpo.t_en ? ktime_to_us(ktime_sub(ktime_get(), ifpo.t_en)) : 0;
	off = ifpo.off_ns;
	if (ifpo.state == IFS_OFF)
		off += ktime_to_ns(ktime_sub(ktime_get(), ifpo.t_off));
	n = sysfs_emit(b, "state=%s want=%d hold=%d\nenabled_us=%llu off_us=%llu\noff=%llu on=%llu refused=%llu pqfix=%llu\n"
		"wake_doorbell=%llu wake_reg=%llu irq_while_off=%llu\non_avg_us=%llu on_max_us=%llu offack_avg_us=%llu offack_max_us=%llu\n"
		"blocked: hold=%llu recent=%llu fence=%llu ih=%llu cp=%llu rlc=%llu perfmon=%llu\n"
		"ext_wake=%llu stale_good=%llu settle_us=%llu wake_fail=%llu wake_retry=%llu last_wake: %08x %x %08x\n",
		st[ifpo.state], ifpo.want, ifpo.hold, up, off / 1000, ifpo.n_off, ifpo.n_on, ifpo.n_refused, ifpo.n_pqfix,
		ifpo.n_dbwake, ifpo.n_regwake, ifpo.n_irqoff,
		ifpo.n_on ? ifpo.on_ns / ifpo.n_on / 1000 : 0, ifpo.on_max_ns / 1000,
		ifpo.n_off ? ifpo.offack_ns / ifpo.n_off / 1000 : 0, ifpo.offack_max_ns / 1000,
		ifpo.b_hold, ifpo.b_recent, ifpo.b_fence, ifpo.b_ih, ifpo.b_cp, ifpo.b_rlc, ifpo.b_perf,
		ifpo.n_extwake, ifpo.n_stale, ifpo.n_settle, ifpo.n_wfail, ifpo.n_wretry, ifpo.w_s, ifpo.w_p, ifpo.w_v);
	spin_unlock_irqrestore(&ifpo.lock, f);
	return n;
}
static const struct kernel_param_ops s_ops = { .get = s_get };
module_param_cb(xclipse_ifpo_stats, &s_ops, NULL, 0444);
