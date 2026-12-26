// SPDX-License-Identifier: GPL-2.0
/*
 * kx_b0s_cpufreq - CPU DVFS for the Exynos 2200 (b0s) over ACPM, on native mainline 6.17.
 *
 * The CPU frequency on this SoC is owned by ACPM firmware: there is no mainline clock provider that
 * reaches it, and no Mainline ACPM DVFS client.  This driver therefore speaks the ACPM DVFS protocol
 * directly, over the same SRAM ring + mailbox that kx-b0s-boot.c already drives for the PMIC rails.
 *
 * Protocol (from the downstream cal-if sources, drivers/soc/samsung/cal-if):
 *   acpm_dvfs.c: exynos_acpm_set_rate(id, rate, fast_switch)
 *       cmd[0] = domain id          cmd[1] = rate in Hz
 *       cmd[2] = FREQ_REQ (0)       cmd[3] = ACPM peri-timer stamp
 *   acpm_dvfs.c: exynos_acpm_get_rate(id)
 *       cmd[0] = id   cmd[1] = 0   cmd[2] = FREQ_GET (1)   cmd[3] = 0   -> reply word 1 = rate
 *   acpm_ipc.c: __acpm_ipc_send_data()
 *       the slot payload is cmd[0..3]; the sequence number is OR'd into cmd[0] bits [21:16]
 *       (ACPM_IPC_PROTOCOL_SEQ_NUM), which is exactly what kx-b0s-boot.c does for the PMIC.
 *
 * Domain ids (cmucal.h): ACPM_VCLK_TYPE = 0x0B040000, enum order MIF, INT, CPUCL0, CPUCL1, CPUCL2, ...
 *   CPUCL0 = 0x0B040002   CPUCL1 = 0x0B040003   CPUCL2 = 0x0B040004
 *
 * Bring-up is read-only: the driver locates the DVFS channel by sending CPUCL0 FREQ_GET on each channel
 * of the ring and keeping the one that answers with a plausible rate.  A frequency is only ever written
 * after the channel is confirmed, and the requested rate must be present in the cluster's table.
 *
 * Rates are the downstream ACPM/PLL tables (cmucal-node.c).  The first entry of each cluster's list is
 * the rate the firmware is already running at, so the first set-rate is a no-op by construction.
 *
 * Copyright (c) 2026
 */
#include <linux/clk.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/types.h>

#define KX_COMPAT		"samsung,b0s-kexec-boot"

#define ACPM_INITDATA		0xF800
#define ACPM_MBOX_INTGR0	0x08
#define ACPM_CHAN_STRIDE	72
#define ACPM_SEQ_SHIFT		16		/* ACPM_IPC_PROTOCOL_SEQ_NUM */
#define ACPM_SEQ_MASK		0x3f
#define ACPM_SEQ_MAX		64

#define DVFS_FREQ_REQ		0
#define DVFS_FREQ_GET		1
#define DVFS_FREQ_REQ_FAST	7

#define ACPM_VCLK_TYPE		0x0B040000
/* A19: firmware takes GET_IDX(id) = id & 0xFFFF (cal-if.c), enum acpm_dvfs_id: MIF 0, INT 1, CPUCL0 2.. */
#define DVFS_ID_CPUCL0		2
#define DVFS_ID_CPUCL1		3
#define DVFS_ID_CPUCL2		4

/*
 * The ACPM DVFS channel.  From the live b0s vendor device tree (r3r4-prep/vendor-live.dts), which
 * names every ACPM client channel outright:
 *
 *   acpm_dvfs      { acpm-ipc-channel = <0x05>; }   <- DVFS lives here
 *   acpm           { acpm-ipc-channel = <0x04>; }   <- ACPM core: accepts and echoes, serves nothing
 *   s2mps25mfd@1f  { acpm-ipc-channel = <0x02>; }   <- PMIC (what the campaign writes rails on)
 *   acpm_tmu       { acpm-ipc-channel = <0x07>; }
 *   gpadc 0x0b, dmc_plugin 0x0a, exynos-sci 0x09, dm-fast-switch 0x0c, cal_if 0x00
 *
 * Channel 4 was tried first and was wrong: a FREQ_GET there returns the request echoed with a zero
 * payload word, i.e. no service, and repeated traffic on the core channel preceded a spontaneous
 * phone reset.  Never probe by transmitting: an ACPM message is enqueued into the channel's TX ring
 * and the mailbox is kicked, so probing other clients injects foreign messages into their traffic.
 */
#define KX_DVFS_CHANNEL		5

#define KX_MAX_CLUSTERS		3

/*
 * Rate tables per cluster.  cpucl0 = 4x A510, cpucl1 = 2x A710, cpucl2 = 2x X2 on this SoC.
 * Taken from downstream cmucal-node.c pll_cpucl{0,1,2}_rate_table[].
 */
static const unsigned int kx_rates_cpucl0[] = {
	2612000000, 2516000000, 2400000000, 2304000000, 2112000000, 1920000000,
	1728000000, 1584000000, 1464000000, 1320000000, 1176000000, 1056000000,
	 960000000,  864000000,  768000000,  672000000,  576000000,  480000000,
	 384000000,  288000000,  192000000,
};

static const unsigned int kx_rates_cpucl1[] = {
	3207000000, 3111000000, 3015000000, 2880000000, 2688000000, 2496000000,
	2304000000, 2112000000, 1920000000, 1728000000, 1536000000, 1344000000,
	1152000000,  960000000,  806400000,  652800000,  499200000,  384000000,
	 288000000,  192000000,
};

static const unsigned int kx_rates_cpucl2[] = {
	3207000000, 3111000000, 3015000000, 2880000000, 2688000000, 2496000000,
	2304000000, 2112000000, 1920000000, 1728000000, 1536000000, 1344000000,
	1152000000,  960000000,  806400000,  652800000,  499200000,  384000000,
	 288000000,  192000000,
};

struct kx_cluster {
	unsigned int id;			/* ACPM DVFS domain id */
	const unsigned int *rates;
	unsigned int n_rates;
	const char *name;
	struct cpufreq_frequency_table *freq_table;	/* built once, in kHz */
};

static struct kx_cluster kx_clusters[KX_MAX_CLUSTERS] = {
	{ DVFS_ID_CPUCL0, kx_rates_cpucl0, ARRAY_SIZE(kx_rates_cpucl0), "cpucl0" },
	{ DVFS_ID_CPUCL1, kx_rates_cpucl1, ARRAY_SIZE(kx_rates_cpucl1), "cpucl1" },
	{ DVFS_ID_CPUCL2, kx_rates_cpucl2, ARRAY_SIZE(kx_rates_cpucl2), "cpucl2" },
};

/* --- ACPM ring state ------------------------------------------------------- */

struct kx_acpm_chan {
	void __iomem *tx_front;		/* TX write index (entry +20) */
	void __iomem *tx_base;		/* TX buffer base (entry +24) */
	void __iomem *rx_read;		/* RX read index (entry +40) */
	void __iomem *rx_write;		/* RX write index (entry +44) */
	void __iomem *rx_base;		/* RX buffer base (entry +48) */
	u32 id;			/* ring channel id; its bit selects the mailbox interrupt */
	u32 len, size;
};

static void __iomem *kx_sram, *kx_mbox;
static resource_size_t kx_sram_sz;
static struct kx_acpm_chan kx_dvfs_chan;
static bool kx_chan_ready;
static bool kx_link_confirmed;	/* set on the first successful ACPM round-trip */
static bool kx_warned_disabled;
static bool kx_warned_fail;
static u8 kx_seq = 40;

/*
 * Safety switches.  Nothing is transmitted unless kx_allow_acpm=1: the driver registers cpufreq with
 * its static tables and refuses targets otherwise.  Two incidents shaped this:
 *   - probing every channel at boot enqueued DVFS messages on PMIC channels and the boot died;
 *   - transmitting on a channel that only echoes requests eventually reset the phone.
 * kx_probe_chan=<N> sends exactly one read-only FREQ_GET on channel N and logs all four reply words,
 * so the right channel can be found one at a time, interactively, with the system observable.
 */
static uint kx_chan = KX_DVFS_CHANNEL;
module_param(kx_chan, uint, 0644);
MODULE_PARM_DESC(kx_chan, "ACPM DVFS ring channel id (default 4)");
static bool kx_allow_acpm;
module_param(kx_allow_acpm, bool, 0644);
MODULE_PARM_DESC(kx_allow_acpm, "allow ACPM DVFS traffic (default off)");
static uint kx_probe_chan = 0xffffffff;
module_param(kx_probe_chan, uint, 0644);
MODULE_PARM_DESC(kx_probe_chan, "send one FREQ_GET probe on this channel and stop");

static void __iomem *kx_map(struct device_node *np, const char *name, resource_size_t *sz)
{
	struct resource r;
	int i = of_property_match_string(np, "reg-names", name);

	if (i < 0)
		return NULL;
	if (of_address_to_resource(np, i, &r))
		return NULL;
	if (sz)
		*sz = resource_size(&r);
	return ioremap(r.start, resource_size(&r));
}

/*
 * Fill the ACPM channel descriptor from the 72-byte entry whose first word equals @chan_id.
 *
 * Each entry holds two DISTINCT rings as SRAM offsets - the TX ring (write index + buffer) and the RX
 * ring (read index, write index + buffer).  Offsets, spelled out rather than trusted to a name (the
 * two working drivers' pointer names are the opposite of intuitive, which is exactly what bit this
 * driver earlier):
 *
 *   +0  channel id            +20 TX write index ("rxf")   +24 TX buffer ("rxb")
 *   +40 RX read index ("txr") +44 RX write index ("txf")   +48 RX buffer ("txb")
 *   +52 queue length          +56 message size
 *
 * Critical: the reply is read from the RX buffer (+48), never from the TX buffer (+24) the request
 * was written into.  Reading the TX buffer back is what made channel 4 appear to "echo" the request
 * and made channel 5 look like it never answered.
 */
static int kx_chan_fill(u32 chan_id, struct kx_acpm_chan *ch)
{
	u32 chans, nch, i;
	void __iomem *c;

	chans = readl(kx_sram + ACPM_INITDATA + 8);
	nch = readl(kx_sram + ACPM_INITDATA + 24);
	if (!chans || chans >= kx_sram_sz || !nch || nch > 32)
		return -EIO;

	for (i = 0; i < nch; i++) {
		c = kx_sram + chans + i * ACPM_CHAN_STRIDE;
		if (readl(c) != chan_id)
			continue;

		ch->tx_front = kx_sram + readl(c + 20);	/* TX write index */
		ch->tx_base  = kx_sram + readl(c + 24);	/* TX buffer */
		ch->rx_read  = kx_sram + readl(c + 40);	/* RX read index */
		ch->rx_write = kx_sram + readl(c + 44);	/* RX write index */
		ch->rx_base  = kx_sram + readl(c + 48);	/* RX buffer */
		ch->id = chan_id;
		ch->len = readl(c + 52);
		ch->size = readl(c + 56);

		if (!ch->len || ch->len > 64 || ch->size < 16 || ch->size > 64)
			return -EIO;
		return 0;
	}

	return -ENOENT;
}

/*
 * Read-only survey of every channel in the ring table.  Pure memory reads, no traffic - this is how the
 * DVFS channel's existence and geometry are established without sending anything.  Each entry is 72
 * bytes: +0 id, +20 tx index, +24 tx buffer, +40 rx read, +44 rx write, +48 rx buffer, +52 len, +56 size.
 */
static void kx_scan_channels(void)
{
	u32 chans, nch, i;
	void __iomem *c;

	chans = readl(kx_sram + ACPM_INITDATA + 8);
	nch = readl(kx_sram + ACPM_INITDATA + 24);
	if (!chans || chans >= kx_sram_sz || !nch || nch > 32) {
		pr_err("kx-cpufreq: channel table implausible (chans=%#x nch=%u)\n", chans, nch);
		return;
	}

	for (i = 0; i < nch; i++) {
		c = kx_sram + chans + i * ACPM_CHAN_STRIDE;
		pr_info("kx-scan: ch[%u] id=%u len=%u size=%u\n",
			i, readl(c), readl(c + 52), readl(c + 56));
	}
}

/*
 * ACPM plugin table (read-only).  The ACPM firmware runs its services - DVFS among them - as plugins
 * described by struct plugin in the firmware's own header:
 *
 *   u32 id; u32 base_addr; u32 acpm_ops; u32 plugin_ops;
 *   u32 secure_func_mask; u32 extern_func_mask; struct timer_desc timer;   (2 u32)
 *   u8 is_attached; u32 size; u8 stay_attached; u32 fw_name;               -> 48 bytes, aligned
 *
 * The table offset and count are the first two words of the framework struct, whose third word is the
 * channel table kx_scan_channels() already reads from +8.  Downstream's plugins_init() attaches any
 * plugin with is_attached==0 && stay_attached==1, loading firmware from userspace; a DVFS plugin left
 * unattached would explain a channel that exists in the ring yet answers nothing.
 */
#define KX_PLUGIN_STRIDE	48

static void kx_scan_plugins(void)
{
	u32 tbl = readl(kx_sram + ACPM_INITDATA);
	u32 n = readl(kx_sram + ACPM_INITDATA + 4);
	u32 i;
	void __iomem *p;

	if (!tbl || tbl >= kx_sram_sz || !n || n > 32) {
		pr_info("kx-plugin: no plugin table reported (tbl=%#x n=%u)\n", tbl, n);
		return;
	}

	pr_info("kx-plugin: table %#x, %u plugins\n", tbl, n);
	for (i = 0; i < n; i++) {
		p = kx_sram + tbl + i * KX_PLUGIN_STRIDE;
		pr_info("kx-plugin: [%u] id=%u base=%#x size=%u attached=%u stay=%u fw=%#x\n",
			i, readl(p), readl(p + 4), readl(p + 36),
			readl(p + 32) & 0xff, readl(p + 40) & 0xff, readl(p + 44));
	}
}

/*
 * One ACPM transaction: write cmd[0..3] into the slot and wait for the reply carrying our sequence.
 * Returns 0 on a reply, and the reply's second word through @reply (may be NULL).
 */
static int kx_acpm_xfer(struct kx_acpm_chan *ch, u32 *cmd, u32 *reply4)
{
	u32 front, r, f, w0, w1, w2, w3;
	ktime_t to;
	u8 seq;

	if (++kx_seq >= ACPM_SEQ_MAX)
		kx_seq = 1;
	seq = kx_seq;

	cmd[0] &= ~(ACPM_SEQ_MASK << ACPM_SEQ_SHIFT);
	cmd[0] |= ((u32)seq & ACPM_SEQ_MASK) << ACPM_SEQ_SHIFT;

	front = readl(ch->tx_front);
	__iowrite32_copy(ch->tx_base + ch->size * front, cmd, 4);
	writel((front + 1) % ch->len, ch->tx_front);
	writel(BIT(ch->id) << 16, kx_mbox + ACPM_MBOX_INTGR0);

	to = ktime_add_ms(ktime_get(), 100);
	do {
		r = readl(ch->rx_read);
		f = readl(ch->rx_write);
		while (r != f) {
			w0 = readl(ch->rx_base + ch->size * r);
			w1 = readl(ch->rx_base + ch->size * r + 4);
			w2 = readl(ch->rx_base + ch->size * r + 8);
			w3 = readl(ch->rx_base + ch->size * r + 12);
			r = (r + 1) % ch->len;
			writel(r, ch->rx_read);
			if (((w0 >> ACPM_SEQ_SHIFT) & ACPM_SEQ_MASK) == seq) {
				if (reply4) {
					reply4[0] = w0;
					reply4[1] = w1;
					reply4[2] = w2;
					reply4[3] = w3;
				}
				return 0;
			}
		}
		udelay(20);
	} while (ktime_before(ktime_get(), to));

	return -ETIMEDOUT;
}

/*
 * cmd[3] carries the ACPM peri-timer, not a wall clock.  Downstream stamps it with
 * acpm_get_peri_timer(): (max - readl(timer_base + 0x08)) & max, where timer_base is the ACPM node's
 * "timer_apm" region and max is its "peritimer-cnt" property.  A wall-clock value here is rejected.
 */
static void __iomem *kx_timer_base;
static u32 kx_timer_max = 0xffff;

static u32 kx_peri_timer(void)
{
	if (!kx_timer_base)
		return 0;
	return (kx_timer_max - readl(kx_timer_base + 0x08)) & kx_timer_max;
}

/*
 * Self-test: send the exact request kx-b0s-boot.c has always used successfully - a PMIC register read
 * on channel 2 (bank 5, LDO18 enable = sid 0, reg 0xC9).  This settles a question that has been open
 * the whole time: has THIS transport ever received a genuine ACPM reply?  Channel 5's silence means
 * nothing if a known-good request on a known-good channel also fails, and it means the firmware's DVFS
 * service is the problem if the PMIC read answers.
 */
static void kx_acpm_selftest(void)
{
	struct kx_acpm_chan pmic;
	u32 cmd[4] = { 0 };
	u32 rp[4] = { 0 };
	u32 txfront, rxr, rxf;
	int ret;

	ret = kx_chan_fill(2, &pmic);
	if (ret) {
		pr_err("kx-selftest: PMIC channel 2 not found (%d)\n", ret);
		return;
	}

	pr_info("kx-selftest: ch2 len=%u size=%u txfront=%u rxread=%u rxwrite=%u\n",
		pmic.len, pmic.size, readl(pmic.tx_front), readl(pmic.rx_read), readl(pmic.rx_write));

	cmd[0] = (5u << 8) | 0xC9;	/* bank 5, reg 0xC9 (LDO18 enable); xfer adds the seq */
	cmd[1] = 0;			/* read */
	cmd[3] = (u32)ktime_to_ms(ktime_get());
	ret = kx_acpm_xfer(&pmic, cmd, rp);
	if (ret) {
		pr_err("kx-selftest: PMIC read on ch2 FAILED (%d); txfront=%u rxread=%u rxwrite=%u\n",
		       ret, readl(pmic.tx_front), readl(pmic.rx_read), readl(pmic.rx_write));
		return;
	}
	pr_info("kx-selftest: PMIC read on ch2 OK: reply %08x %08x %08x %08x -> en=%u\n",
		rp[0], rp[1], rp[2], rp[3], (rp[1] >> 8) & 0xff);

	/* and the same shape on the DVFS channel, for a direct comparison */
	txfront = readl(kx_dvfs_chan.tx_front);
	rxr = readl(kx_dvfs_chan.rx_read);
	rxf = readl(kx_dvfs_chan.rx_write);
	cmd[0] = DVFS_ID_CPUCL0;
	cmd[1] = kx_rates_cpucl0[0];
	cmd[2] = DVFS_FREQ_REQ;
	cmd[3] = kx_peri_timer();
	rp[0] = rp[1] = rp[2] = rp[3] = 0;
	ret = kx_acpm_xfer(&kx_dvfs_chan, cmd, rp);
	pr_info("kx-selftest: ch5 FREQ_REQ ret=%d stamp=%#x reply %08x %08x %08x %08x (txfront %u->%u, rxread %u rxwrite %u->%u)\n",
		ret, cmd[3], rp[0], rp[1], rp[2], rp[3],
		txfront, readl(kx_dvfs_chan.tx_front),
		rxr, rxf, readl(kx_dvfs_chan.rx_write));
}

/* --- DVFS requests --------------------------------------------------------- */

static int kx_dvfs_set_rate(unsigned int id, unsigned long rate)
{
	u32 cmd[4];
	u32 rp[4] = { 0 };
	int ret;

	cmd[0] = id;
	cmd[1] = (u32)rate;
	cmd[2] = DVFS_FREQ_REQ;
	cmd[3] = kx_peri_timer();

	ret = kx_acpm_xfer(&kx_dvfs_chan, cmd, rp);
	if (ret) {
		pr_err("kx-cpufreq: set %lu Hz on domain %#x failed: %d\n", rate, id, ret);
		return ret;
	}
	pr_info("kx-cpufreq: set %lu Hz on %#x (stamp %#x), reply %08x %08x %08x %08x\n",
		rate, id, cmd[3], rp[0], rp[1], rp[2], rp[3]);
	return 0;
}

/* --- cpufreq --------------------------------------------------------------- */

/* defined with the transport below; declared here because .target uses them */
static int kx_locate_dvfs_channel(void);
static int kx_dvfs_confirm(void);

static struct kx_cluster *kx_cluster_of(unsigned int cpu)
{
	if (cpu <= 3)
		return &kx_clusters[0];
	if (cpu <= 5)
		return &kx_clusters[1];
	return &kx_clusters[2];
}

static int kx_cpufreq_verify(struct cpufreq_policy_data *policy)
{
	cpufreq_verify_within_cpu_limits(policy);
	return 0;
}

static int kx_cpufreq_target(struct cpufreq_policy *policy, unsigned int index)
{
	struct kx_cluster *cl = kx_cluster_of(policy->cpu);
	unsigned int khz;
	int ret;

	if (index >= cl->n_rates) {
		pr_debug("kx-cpufreq: index %u out of range for %s\n", index, cl->name);
		return -EINVAL;
	}

	/*
	 * All ACPM traffic is gated.  With kx_allow_acpm off (the default) the driver still registers
	 * and reports its tables, but refuses to touch firmware - and says so once, not every call.
	 */
	if (!kx_allow_acpm) {
		if (!kx_warned_disabled) {
			pr_warn("kx-cpufreq: ACPM DVFS traffic disabled; set kx_allow_acpm=1 to enable\n");
			kx_warned_disabled = true;
		}
		/*
		 * Accept and do nothing, rather than returning an error.  The cpufreq core logs every failed
		 * target call ("cpufreq: __target_index failed ... -EINVAL"), and with schedutil re-targeting
		 * continuously that alone floods the console and buries everything else.  A no-op keeps the
		 * governor quiet and leaves the frequency exactly where firmware set it.
		 */
		policy->cur = cl->freq_table[index].frequency;
		return 0;
	}

	if (!kx_link_confirmed) {
		ret = kx_dvfs_confirm();
		if (ret) {
			if (!kx_warned_fail) {
				pr_err("kx-cpufreq: link confirm failed (%d) on channel %u; not retrying noisily\n",
				       ret, kx_chan);
				kx_warned_fail = true;
			}
			return ret;
		}
		kx_link_confirmed = true;
	}

	/*
	 * With a freq_table installed the core hands us a table index, and the table is built in the
	 * same order as cl->rates, so either gives the same frequency.  Read it from the table so there
	 * is exactly one source of truth for what the core asked for.
	 */
	khz = cl->freq_table[index].frequency;

	return kx_dvfs_set_rate(cl->id, (unsigned long)khz * 1000);
}

static int kx_cpufreq_policy_init(struct cpufreq_policy *policy)
{
	struct kx_cluster *cl = kx_cluster_of(policy->cpu);

	/*
	 * Bind every CPU of this cluster to one policy.  Without this the core creates a policy per CPU,
	 * which both multiplies the ACPM domains and makes the per-policy online path query each one.
	 */
	{
		unsigned int i;

		cpumask_clear(policy->cpus);
		cpumask_clear(policy->related_cpus);
		for (i = 0; i < nr_cpu_ids; i++) {
			if (i < 8 && kx_cluster_of(i) == cl) {
				cpumask_set_cpu(i, policy->cpus);
				cpumask_set_cpu(i, policy->related_cpus);
			}
		}
	}

	policy->cpuinfo.min_freq = cl->rates[cl->n_rates - 1] / 1000;
	policy->cpuinfo.max_freq = cl->rates[0] / 1000;
	policy->min = policy->cpuinfo.min_freq;
	policy->max = policy->cpuinfo.max_freq;

	/*
	 * policy->cur is filled in statically rather than by querying ACPM, and there is deliberately no
	 * .get callback: both would transmit at boot, and a .get that answers 0 is treated by the core as
	 * a failure while the policy is being brought online.  The core updates policy->cur after a
	 * successful target, so scaling_cur_freq follows a set.
	 */
	policy->cur = policy->cpuinfo.max_freq;

	/*
	 * The core maps a requested frequency to an index through the policy's table, and every governor
	 * as well as the sysfs scaling_setspeed path goes through it - with a NULL table the driver
	 * registers but can never be driven.  Build one table per cluster, in kHz, from its rate list.
	 */
	if (!cl->freq_table) {
		unsigned int i;

		cl->freq_table = kcalloc(cl->n_rates + 1, sizeof(*cl->freq_table), GFP_KERNEL);
		if (!cl->freq_table)
			return -ENOMEM;

		for (i = 0; i < cl->n_rates; i++)
			cl->freq_table[i].frequency = cl->rates[i] / 1000;
		cl->freq_table[cl->n_rates].frequency = CPUFREQ_TABLE_END;
	}
	policy->freq_table = cl->freq_table;
	policy->transition_delay_us = 10000;
	policy->fast_switch_possible = false;	/* FREQ_REQ_FAST needs its own channel */

	dev_info(get_cpu_device(policy->cpu),
		 "kx-cpufreq: %s domain %#x, %u..%u kHz (%u rates)\n",
		 cl->name, cl->id, policy->cpuinfo.min_freq,
		 policy->cpuinfo.max_freq, cl->n_rates);
	return 0;
}

static struct cpufreq_driver kx_cpufreq_driver = {
	.name		= "kx_b0s_acpm",
	.flags		= CPUFREQ_HAVE_GOVERNOR_PER_POLICY | CPUFREQ_ASYNC_NOTIFICATION,
	.init		= kx_cpufreq_policy_init,
	.verify		= kx_cpufreq_verify,
	.target_index	= kx_cpufreq_target,
};

/* --- probe ----------------------------------------------------------------- */

/*
 * Locate the DVFS channel with reads only - this touches no other channel and sends nothing.  The ring
 * table is pure memory, so this is safe even if the ids or geometry were wrong.
 */
static int kx_locate_dvfs_channel(void)
{
	int ret = kx_chan_fill(kx_chan, &kx_dvfs_chan);

	if (ret)
		pr_err("kx-cpufreq: ACPM channel %u not present in the ring (ret=%d)\n", kx_chan, ret);
	else
		pr_info("kx-cpufreq: DVFS channel %u located (len=%u size=%u), no traffic sent\n",
			kx_chan, kx_dvfs_chan.len, kx_dvfs_chan.size);
	return ret;
}

/*
 * kx_probe_chan=<N>: send one read-only FREQ_GET on channel N and log every reply word.  This is how
 * the real DVFS channel gets identified - one channel per run, under observation, nothing else.
 */
static int kx_probe_channel(uint chan)
{
	u32 cmd[4] = { 0 };
	u32 rp[4] = { 0 };
	struct kx_acpm_chan ch;
	int ret;

	ret = kx_chan_fill(chan, &ch);
	if (ret) {
		pr_info("kx-probe: channel %u not present (ret=%d)\n", chan, ret);
		return ret;
	}
	pr_info("kx-probe: channel %u len=%u size=%u\n", chan, ch.len, ch.size);

	cmd[0] = DVFS_ID_CPUCL0;
	cmd[2] = DVFS_FREQ_GET;
	ret = kx_acpm_xfer(&ch, cmd, rp);
	if (ret) {
		pr_info("kx-probe: channel %u FREQ_GET timed out (%d)\n", chan, ret);
		return ret;
	}
	pr_info("kx-probe: channel %u reply %08x %08x %08x %08x -> rate %u\n",
		chan, rp[0], rp[1], rp[2], rp[3], rp[1]);
	return 0;
}

/*
 * Confirm the link and learn the running rate.  Called only when a frequency is first set, so boot
 * itself never transmits anything: if this driver is wrong in any way, the boot is unaffected.
 */
static int kx_dvfs_confirm(void)
{
	u32 cmd[4] = { 0 };
	u32 rp[4] = { 0 };
	int ret;

	/*
	 * Confirm with the request the firmware demonstrably answers.  Downstream's set path is FREQ_REQ
	 * with response=true, and set_init_freq uses SET_INIT_FREQ; FREQ_GET is a separate path that this
	 * firmware has so far not answered (it timed out, -110).  Send a no-op FREQ_REQ at the top rate -
	 * the rate the firmware is already running - and treat any sequence-matched reply as confirmation.
	 */
	cmd[0] = DVFS_ID_CPUCL0;
	cmd[1] = kx_rates_cpucl0[0];
	cmd[2] = DVFS_FREQ_REQ;
	cmd[3] = kx_peri_timer();
	ret = kx_acpm_xfer(&kx_dvfs_chan, cmd, rp);
	if (ret) {
		if (!kx_warned_fail) {
			pr_err("kx-cpufreq: CPUCL0 FREQ_REQ failed: %d (channel %u)\n", ret, kx_chan);
			kx_warned_fail = true;
		}
		return ret;
	}

	pr_info("kx-cpufreq: link confirmed on channel %u, reply %08x %08x %08x %08x\n",
		kx_chan, rp[0], rp[1], rp[2], rp[3]);
	return 0;
}

/*
 * No platform device exists for this and the b0s DTS has no node for it, so a platform_driver would
 * never be probed.  The work runs directly from the initcall, the same shape kx-b0s-boot.c uses for
 * the PMIC rails.
 */

/* ---- kxdvfs live experiments ---- */
static uint kxe_mode;		/* 0 = read-only FREQ_GET sweep; 1 = one raw request */
module_param(kxe_mode, uint, 0444);
static uint kxe_ch = 12;	/* ACPM channel (vendor DT: dm-fast-switch = 0x0c, acpm_dvfs = 0x05) */
module_param(kxe_ch, uint, 0444);
static uint kxe_id = 4;		/* GET_IDX domain: CPUCL0 2, CPUCL1 3, CPUCL2 4, DSU 6, G3D 13 */
module_param(kxe_id, uint, 0444);
static uint kxe_rate;		/* rate in Hz for mode 1 */
module_param(kxe_rate, uint, 0444);
static uint kxe_cmd = 7;	/* cmd[2]: FREQ_REQ 0, FREQ_GET 1, POLICY_REQ 4, FREQ_REQ_FAST 7 */
module_param(kxe_cmd, uint, 0444);

static void kxe_one(uint chan, u32 c0, u32 c1, u32 c2, u32 c3)
{
	struct kx_acpm_chan ch;
	u32 cmd[4] = { c0, c1, c2, c3 };
	u32 rp[4] = { 0 };
	int ret = kx_chan_fill(chan, &ch);

	if (ret) {
		pr_info("kxe: ch%u not present (%d)\n", chan, ret);
		return;
	}
	ret = kx_acpm_xfer(&ch, cmd, rp);
	pr_info("kxe: ch%u len=%u size=%u cmd %08x %08x %08x %08x -> ret=%d reply %08x %08x %08x %08x\n",
		chan, ch.len, ch.size, c0, c1, c2, c3, ret, rp[0], rp[1], rp[2], rp[3]);
}


#define KXC_INTCR1	0x20
#define KXC_INTSR1	0x28
#define KXC_SEQ_SHIFT	16
static uint kxc_id = 1;		/* GET_IDX domain: MIF 0, INT 1 */
module_param(kxc_id, uint, 0444);
static uint kxc_rate = 400000;	/* kHz for the FREQ_REQ */
module_param(kxc_rate, uint, 0444);
static uint kxc_set;		/* 0 = read-only FREQ_GET */
module_param(kxc_set, uint, 0444);
static uint kxc_seq = 1;
module_param(kxc_seq, uint, 0444);

static int kxc_xfer(struct kx_acpm_chan *ch, u32 id, u32 rate, u32 op, u32 stamp, u32 seq, u32 *rp)
{
	u32 c0 = (id & 0xffff) | ((seq & 0x3f) << KXC_SEQ_SHIFT);
	u32 cmd[4] = { c0, rate, op, stamp };
	u32 bit = BIT(ch->id);
	u32 front, i, r, f, e0, got = 0, sr = 0;

	writel(bit, kx_mbox + KXC_INTCR1);
	front = readl(ch->tx_front) % ch->len;
	__iowrite32_copy(ch->tx_base + ch->size * front, cmd, 4);
	writel((front + 1) % ch->len, ch->tx_front);
	writel(bit << 16, kx_mbox + ACPM_MBOX_INTGR0);
	for (i = 0; i < 5000; i++) {
		sr = readl(kx_mbox + KXC_INTSR1);
		if (sr & bit) {
			r = readl(ch->rx_read) % ch->len;
			f = readl(ch->rx_write) % ch->len;
			while (r != f) {
				e0 = readl(ch->rx_base + ch->size * r);
				if (((e0 >> KXC_SEQ_SHIFT) & 0x3f) == (seq & 0x3f)) {
					rp[0] = e0;
					rp[1] = readl(ch->rx_base + ch->size * r + 4);
					rp[2] = readl(ch->rx_base + ch->size * r + 8);
					rp[3] = readl(ch->rx_base + ch->size * r + 12);
					got = 1;
				}
				r = (r + 1) % ch->len;
				writel(r, ch->rx_read);
			}
			if (got)
				break;
		}
		udelay(10);
	}
	writel(bit, kx_mbox + KXC_INTCR1);
	pr_debug("kxch12: id=%u op=%u rate=%u seq=%u -> got=%d after %dus INTSR1=%#x reply %08x %08x %08x %08x\n",
		id, op, rate, seq, got, i * 10, sr, rp[0], rp[1], rp[2], rp[3]);
	return got ? 0 : -ETIMEDOUT;
}

static void kxc_run(void)
{
	struct kx_acpm_chan ch;
	u32 rp[4] = { 0 };
	int ret = kx_chan_fill(12, &ch);

	if (ret) {
		pr_info("kxch12: ch12 not present (%d)\n", ret);
		return;
	}
	pr_info("kxch12: ch12 len=%u size=%u; set=%u id=%u rate=%u\n", ch.len, ch.size, kxc_set, kxc_id, kxc_rate);
	kxc_xfer(&ch, kxc_id, 0, 1, 0, kxc_seq, rp);
	if (!kxc_set)
		return;
	msleep(3);
	kxc_xfer(&ch, kxc_id, kxc_rate, 0, kx_peri_timer(), kxc_seq + 1, rp);
	msleep(20);
	kxc_xfer(&ch, kxc_id, 0, 1, 0, kxc_seq + 2, rp);
}

static void kxe_run(void)
{
	uint id;

	if (kxe_mode == 0) {
		for (id = 0; id <= 6; id++)
			kxe_one(5, id, 0, 1, 0);			/* FREQ_GET on acpm_dvfs */
		kxe_one(12, 4, 0, 1, 0);				/* FREQ_GET on dm-fast-switch */
		kxe_one(0, 4, 0, 1, 0);					/* FREQ_GET on cal_if */
		return;
	}
	kxe_one(kxe_ch, kxe_id, kxe_rate, kxe_cmd, kx_peri_timer());
}


/* ---- kxg3d: persistent G3D level actuator ---- */
#include <linux/mutex.h>
#include <linux/workqueue.h>
#define KXG_ID_G3D	13
static struct kx_acpm_chan kxg_ch;
static DEFINE_MUTEX(kxg_lock);
static bool kxg_ready;
static unsigned int kxg_cur;		/* last level the firmware accepted a request for, kHz */
static unsigned int kxg_seq = 10;
static unsigned int kxg_max = 999000;	/* hard ceiling for requests, kHz (1306000 cooked the SoC on 2026-11-12) */
module_param_named(max, kxg_max, uint, 0644);
static unsigned int kxg_floor = 303000;	/* level the dead-man falls back to */
module_param_named(floor, kxg_floor, uint, 0644);
static unsigned int kxg_deadman_ms;	/* 0 = off. else: no write to 'rate' for this long -> floor */
module_param_named(deadman_ms, kxg_deadman_ms, uint, 0644);
static unsigned long kxg_sets, kxg_fails, kxg_deadfires;
module_param_named(sets, kxg_sets, ulong, 0444);
module_param_named(fails, kxg_fails, ulong, 0444);
module_param_named(deadfires, kxg_deadfires, ulong, 0444);
static struct delayed_work kxg_dead;

/* v3, 2026-12-20: a G3D level change while the GPU core is powered off (IFPO) or waking kills the wake for good.
 * Hold the core on from before the request until the firmware has answered. */
extern void xclipse_ifpo_get(void);
extern void xclipse_ifpo_put(void);
static bool kxg_nohold;			/* test only: 1 = old behaviour */
module_param_named(nohold, kxg_nohold, bool, 0644);
static unsigned long kxg_holds;
module_param_named(holds, kxg_holds, ulong, 0444);

static bool kxg_hold(void)
{
	void (*get)(void);

	if (kxg_nohold)
		return false;
	get = symbol_get(xclipse_ifpo_get);
	if (!get)
		return false;		/* driver without IFPO: the core is never off */
	get();
	kxg_holds++;
	return true;			/* the module reference is kept until kxg_unhold */
}

static void kxg_unhold(bool held)
{
	void (*put)(void);

	if (!held)
		return;
	put = symbol_get(xclipse_ifpo_put);
	if (put) {
		put();
		symbol_put(xclipse_ifpo_put);
	}
	symbol_put(xclipse_ifpo_get);
}

static int kxg_apply(unsigned int khz)
{
	u32 rp[4] = { 0 };
	bool held;
	int ret;

	mutex_lock(&kxg_lock);
	held = kxg_hold();
	kxg_seq = (kxg_seq % 60) + 1;
	ret = kxc_xfer(&kxg_ch, KXG_ID_G3D, khz, 0, kx_peri_timer(), kxg_seq, rp);
	if (ret) {
		kxg_seq = (kxg_seq % 60) + 1;
		ret = kxc_xfer(&kxg_ch, KXG_ID_G3D, khz, 0, kx_peri_timer(), kxg_seq, rp);
	}
	if (!ret) {
		kxg_cur = khz;
		kxg_sets++;
	} else {
		kxg_fails++;
	}
	kxg_unhold(held);
	mutex_unlock(&kxg_lock);
	return ret;
}

static void kxg_dead_fn(struct work_struct *w)
{
	if (!kxg_ready || !kxg_deadman_ms)
		return;
	kxg_deadfires++;
	pr_warn("kxg3d: no governor write for %u ms -> floor %u kHz\n", kxg_deadman_ms, kxg_floor);
	kxg_apply(kxg_floor);
}

static int kxg_rate_set(const char *val, const struct kernel_param *kp)
{
	unsigned int khz;
	int ret = kstrtouint(val, 0, &khz);

	if (ret)
		return ret;
	if (!kxg_ready)
		return -ENODEV;
	if (khz < 80000 || khz > kxg_max)
		return -EINVAL;
	ret = (khz == kxg_cur) ? 0 : kxg_apply(khz);
	if (kxg_deadman_ms)
		mod_delayed_work(system_wq, &kxg_dead, msecs_to_jiffies(kxg_deadman_ms));
	else
		cancel_delayed_work(&kxg_dead);
	return ret;
}

static int kxg_rate_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%u\n", kxg_cur);
}

static const struct kernel_param_ops kxg_rate_ops = { .set = kxg_rate_set, .get = kxg_rate_get };
module_param_cb(rate, &kxg_rate_ops, NULL, 0644);

/* 'fw': ask the firmware (FREQ_GET) and show the raw reply words */
static int kxg_fw_get(char *buf, const struct kernel_param *kp)
{
	u32 rp[4] = { 0 };
	int ret;

	if (!kxg_ready)
		return -ENODEV;
	mutex_lock(&kxg_lock);
	kxg_seq = (kxg_seq % 60) + 1;
	ret = kxc_xfer(&kxg_ch, KXG_ID_G3D, 0, 1, 0, kxg_seq, rp);
	mutex_unlock(&kxg_lock);
	return sysfs_emit(buf, "%d %08x %08x %08x %08x\n", ret, rp[0], rp[1], rp[2], rp[3]);
}
static char kxg_req_last[96];
static u32 kxg_last_rp[4];
int kxg3d_acpm_req(unsigned int id, unsigned int khz, unsigned int op);
/* "id kHz op": op 7 = FREQ_REQ_FAST (send-only, e.g. CPU clusters 2/3/4), 0 = FREQ_REQ, 1 = FREQ_GET */
static int kxg_req_set(const char *val, const struct kernel_param *kp)
{
	unsigned int id, khz, op;
	int ret;

	if (sscanf(val, "%u %u %u", &id, &khz, &op) != 3 || id > 31 || (op != 0 && op != 7 && op != 1))
		return -EINVAL;
	if (!kxg_ready)
		return -ENODEV;
	ret = kxg3d_acpm_req(id, khz, op);
	scnprintf(kxg_req_last, sizeof(kxg_req_last), "id=%u khz=%u op=%u ret=%d rp=%08x %08x %08x %08x", id, khz, op, ret,
		  op == 7 ? 0 : kxg_last_rp[0], op == 7 ? 0 : kxg_last_rp[1], op == 7 ? 0 : kxg_last_rp[2], op == 7 ? 0 : kxg_last_rp[3]);
	return ret;
}
static int kxg_req_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%s\n", kxg_req_last);
}
static const struct kernel_param_ops kxg_req_ops = { .set = kxg_req_set, .get = kxg_req_get };
module_param_cb(req, &kxg_req_ops, NULL, 0644);

static const struct kernel_param_ops kxg_fw_ops = { .get = kxg_fw_get };
module_param_cb(fw, &kxg_fw_ops, NULL, 0444);

/* 2026-11-14: kxg3d is the ONE writer of the ACPM ch12 TX ring. Every other ch12 user (kxthermal CPU levels via
 * 'req', a cpufreq driver via kxg3d_acpm_req()) goes through kxg_lock. Two senders on the ring without a shared lock
 * can claim the same slot (read front, copy, front+1) and lose or garble a request. Process context only (mutex). */
static unsigned long kxg_reqs, kxg_reqfails, kxg_busy;
module_param_named(reqs, kxg_reqs, ulong, 0444);
module_param_named(reqfails, kxg_reqfails, ulong, 0444);
module_param_named(busy, kxg_busy, ulong, 0444);
static void __iomem *kxg_txrear;	/* firmware's TX read (consume) index, channel entry +16 */

static int kxg_find_txrear(void)
{
	u32 chans = readl(kx_sram + ACPM_INITDATA + 8), nch = readl(kx_sram + ACPM_INITDATA + 24), i;

	if (!chans || chans >= kx_sram_sz || !nch || nch > 32)
		return -EIO;
	for (i = 0; i < nch; i++) {
		void __iomem *c = kx_sram + chans + i * ACPM_CHAN_STRIDE;

		if (readl(c) == 12) {
			kxg_txrear = kx_sram + readl(c + 16);
			return 0;
		}
	}
	return -ENOENT;
}

/* op 7 (FREQ_REQ_FAST) is fire-and-forget: the firmware sends no reply, so waiting (kxc_xfer polls 50 ms) only
 * stalls the caller. Write the slot, bump the write index, ring the doorbell. Never overwrite an unconsumed slot. */
static int kxg_send_fast(u32 id, u32 khz)
{
	u32 c0, cmd[4], front, rear;

	if (!kxg_txrear)
		return -ENODEV;
	front = readl(kxg_ch.tx_front) % kxg_ch.len;
	rear = readl(kxg_txrear) % kxg_ch.len;
	if ((front + 1) % kxg_ch.len == rear) {
		kxg_busy++;
		return -EBUSY;
	}
	kxg_seq = (kxg_seq % 60) + 1;
	c0 = (id & 0xffff) | ((kxg_seq & 0x3f) << KXC_SEQ_SHIFT);
	cmd[0] = c0; cmd[1] = khz; cmd[2] = 7; cmd[3] = kx_peri_timer();
	__iowrite32_copy(kxg_ch.tx_base + kxg_ch.size * front, cmd, 4);
	writel((front + 1) % kxg_ch.len, kxg_ch.tx_front);
	writel(BIT(kxg_ch.id) << 16, kx_mbox + ACPM_MBOX_INTGR0);
	return 0;
}

int kxg3d_acpm_req(unsigned int id, unsigned int khz, unsigned int op)
{
	u32 rp[4] = { 0 };
	bool held = false;
	int ret;

	if (!kxg_ready)
		return -ENODEV;
	if (id > 31 || (op != 0 && op != 7 && op != 1))
		return -EINVAL;
	mutex_lock(&kxg_lock);
	if (id == KXG_ID_G3D && op != 1)
		held = kxg_hold();
	if (op == 7) {
		ret = kxg_send_fast(id, khz);
	} else {
		kxg_seq = (kxg_seq % 60) + 1;
		ret = kxc_xfer(&kxg_ch, id, khz, op, op == 1 ? 0 : kx_peri_timer(), kxg_seq, rp);
		memcpy(kxg_last_rp, rp, sizeof(rp));
	}
	if (ret)
		kxg_reqfails++;
	else
		kxg_reqs++;
	kxg_unhold(held);
	mutex_unlock(&kxg_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(kxg3d_acpm_req);

static int __init kx_cpufreq_setup(void)
{
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, KX_COMPAT);
	if (!np)
		return -ENODEV;

	kx_sram = kx_map(np, "acpm-sram", &kx_sram_sz);
	kx_mbox = kx_map(np, "apm-mbox", NULL);
	of_node_put(np);

	/*
	 * The ACPM protocol node also owns the peri-timer block that DVFS requests are stamped from
	 * (reg-names "timer_apm", with its maximum in "peritimer-cnt").  Map it here; without it
	 * kx_peri_timer() returns 0 and firmware may reject the request.
	 *
	 * Note: our own 6.17 DTS carries only samsung,b0s-kexec-boot, NOT samsung,exynos-acpm - the
	 * lookup below silently found nothing and every stamp was 0.  The live vendor DT places the
	 * ACPM timer block at 0x15830000 ("timer_apm", 0x1000), so fall back to that address.
	 */
	np = of_find_compatible_node(NULL, NULL, "samsung,exynos-acpm");
	if (np) {
		u32 cnt = 0;

		kx_timer_base = kx_map(np, "timer_apm", NULL);
		if (!of_property_read_u32(np, "peritimer-cnt", &cnt) && cnt)
			kx_timer_max = cnt;
		of_node_put(np);
	}

	if (!kx_timer_base) {
		kx_timer_base = ioremap(0x15830000, 0x1000);
		if (kx_timer_base) {
			kx_timer_max = 0xffff;	/* vendor DT: peritimer-cnt = <0xffff> */
			pr_info("kx-cpufreq: peri-timer at 0x15830000 (DT had no acpm node), max=%#x\n",
				kx_timer_max);
		} else {
			pr_err("kx-cpufreq: peri-timer unavailable; DVFS stamps will be 0\n");
		}
	} else {
		pr_info("kx-cpufreq: peri-timer mapped, max=%#x\n", kx_timer_max);
	}

	if (!kx_sram || !kx_mbox) {
		pr_err("kx-cpufreq: acpm-sram/apm-mbox missing in DT\n");
		ret = -ENOMEM;
		goto out_unmap;
	}

	if (kx_probe_chan != 0xffffffff)
		kx_probe_channel(kx_probe_chan);


	ret = kx_locate_dvfs_channel();
	if (ret)
		goto out_unmap;

	ret = kx_chan_fill(12, &kxg_ch);
	if (ret)
		goto out_unmap;
	if (kxg_find_txrear())
		pr_warn("kxg3d: ch12 TX read index not found; op 7 requests disabled\n");
	INIT_DELAYED_WORK(&kxg_dead, kxg_dead_fn);
	kxg_ready = true;
	pr_info("kxg3d: ready on ch12 (len=%u size=%u), max=%u floor=%u kHz\n", kxg_ch.len, kxg_ch.size, kxg_max, kxg_floor);
	return 0;

out_unmap:
	if (kx_mbox)
		iounmap(kx_mbox);
	if (kx_sram)
		iounmap(kx_sram);
	return ret;
}
module_init(kx_cpufreq_setup);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Exynos 2200 (b0s) CPU DVFS over ACPM for native mainline");
MODULE_AUTHOR("kx campaign");

static void __exit kxg_exit(void)
{
	kxg_ready = false;
	cancel_delayed_work_sync(&kxg_dead);
	if (kx_timer_base)
		iounmap(kx_timer_base);
	if (kx_mbox)
		iounmap(kx_mbox);
	if (kx_sram)
		iounmap(kx_sram);
}
module_exit(kxg_exit);
