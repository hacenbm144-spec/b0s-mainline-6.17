// SPDX-License-Identifier: GPL-2.0
/*
 * kxbatt - battery for Android on b0s (S22 Ultra) native mainline 6.17.
 *
 * Registers power_supply "battery" (the name Samsung's health HAL looks for) on the MAX77705
 * fuel-gauge client (0x36, i2c-24). Gauge = MAX1720x-family model gauge, registers/scales as in
 * the in-tree max77705_fuelgauge.c (read live, Rsense 2 mOhm). Charge status comes from the
 * MAX77705 charger block at 0x69 on the same adapter, read with raw SMBus transfers (0x69 is
 * already bound to kxchgstat), so no second client is needed.
 *
 * Charging control (only when asked): ilim_ma -> CHG_CNFG_09 CHGIN_ILIM (25 mA/LSB),
 * cc_ma -> CHG_CNFG_02 CHG_CC (50 mA/LSB). Both are writable module params at runtime.
 * S-Boot leaves ILIM 475 mA / CC 450 mA (USB SDP defaults) because 6.17 has no charger-type
 * detection, which is less than the phone draws, so the battery drains while "charging".
 */
/* v2 (2026-11-14): empty-battery guard. On 2026-11-14 the phone drained on a PC port to VCELL 2.77 V while
 * RepSOC still said 6 %, browned out and boot-looped 32 times. Now: capacity follows VCELL near empty
 * (0 % at crit_mv), and VCELL < crit_mv for 3 polls (60 s) while still discharging -> orderly_poweroff().
 * Android alone would not shut down: BatteryService only powers off at 0 % when NOT plugged in.
 * The "charger limits" line is printed only when the limits change. */
#include <linux/i2c.h>
#include <linux/reboot.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/thermal.h>

#define FG_STATUS	0x00
#define FG_REPCAP	0x05	/* 5 uVh / Rsense */
#define FG_REPSOC	0x06	/* 1/256 % */
#define FG_TEMP		0x08	/* 1/256 degC */
#define FG_VCELL	0x09	/* 78.125 uV */
#define FG_CURRENT	0x0a	/* 1.5625 uV / Rsense, signed */
#define FG_AVGCURRENT	0x0b
#define FG_TTE		0x11	/* 5.625 s */
#define FG_CYCLES	0x17	/* 1 % of full cycle (16% LSB on some parts) */
#define FG_DESIGNCAP	0x18
#define FG_TTF		0x20
#define FG_FULLCAPREP	0x35
#define FG_VFOCV	0xfb

#define CHG_ADDR	0x69
#define CHG_DETAILS_00	0xb3	/* CHGIN_DTLS [6:5]: 3 = valid input */
#define CHG_DETAILS_01	0xb4	/* CHG_DTLS [3:0], BAT_DTLS [6:4] */
#define CHG_CNFG_00	0xb7	/* MODE [3:0]: 0 = buck + charger off (system on battery), 5 = buck + charger on */
#define CHG_CNFG_02	0xb9	/* CHG_CC [5:0], 50 mA */
#define CHG_CNFG_04	0xbb	/* CHG_CV_PRM (float voltage); Samsung rewrites it when re-arming the charger */
#define CHG_CNFG_06	0xbd	/* CHGPROT [3:2] = 11 unlocks CNFG */
#define CHG_CNFG_09	0xc0	/* CHGIN_ILIM [6:0], 25 mA */

#define RSENSE_UOHM	2000

static int ilim_ma;
static int cc_ma;
static int low_mv = 3450;	/* below this, capacity is scaled down from VCELL */
static int crit_mv = 3250;	/* 0 %; 3 polls below this while discharging -> power off */
static int guard = 1;		/* 0 = never power off (report only) */
module_param(low_mv, int, 0644);
module_param(crit_mv, int, 0644);
module_param(guard, int, 0644);

struct kxbatt {
	struct i2c_client *client;
	struct power_supply *psy;
	struct delayed_work work;
	int last_soc, last_status;
	int vmv, crit_n, last_lim;
	bool off_sent;
	bool slate_on;		/* v3: slate mode active, saved_mode holds the charger mode to restore */
	u8 saved_mode;
	int temp, chg_temp, t_prev, t_jump;	/* v4: 0.1 C, TEMP_NONE = unknown */
	int zone, block_n;
	bool blocked;
	int stuck_n;		/* v3.1: consecutive polls with the charger off despite valid input */
};
static struct kxbatt *g_kb;

/* v4 (2026-12-25): battery temperature. The fuel gauge's TEMP register is only a mailbox (the host has to write it), so 6.17
 * showed a constant 35.0 C and Android's temperature protection could not work. The thermistors hang on the GP-ADC of the main
 * PMIC; its firmware answers one 2-word request on ACPM channel 11 (vendor s2mps25_adc.c; DT s2mps25-gpadc, channel 0x0b).
 * Nobody else uses that channel on 6.17. Tables, thresholds and currents: DT /samsung_mobile_device/battery. */
#define TEMP_NONE	(-9999)
#define ADC_BAT		14
#define ADC_CHG		4
static int tfake = TEMP_NONE;	/* test only: pretend this battery temperature (0.1 C) */
static int tprot = 1;		/* 0 = report only, never touch charging */
module_param(tfake, int, 0644);
module_param(tprot, int, 0644);

static struct { void __iomem *sram, *mbox, *txf, *txb, *rxr, *rxw, *rxb; u32 len; bool ok; } ga;
static struct device_node *bat_np;

static void ga_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "samsung,b0s-kexec-boot");
	struct resource a, b;
	int i = np ? of_property_match_string(np, "reg-names", "acpm-sram") : -1;
	int j = np ? of_property_match_string(np, "reg-names", "apm-mbox") : -1;
	u32 chans, nch, k;

	bat_np = of_find_node_by_path("/samsung_mobile_device/battery");
	if (i < 0 || j < 0 || of_address_to_resource(np, i, &a) || of_address_to_resource(np, j, &b))
		goto out;
	ga.sram = ioremap(a.start, resource_size(&a));
	ga.mbox = ioremap(b.start, resource_size(&b));
	if (!ga.sram || !ga.mbox)
		goto out;
	chans = readl(ga.sram + 0xf800 + 8);
	nch = readl(ga.sram + 0xf800 + 24);
	if (!chans || chans >= resource_size(&a) || !nch || nch > 32)
		goto out;
	for (k = 0; k < nch; k++) {
		void __iomem *c = ga.sram + chans + k * 72;

		if (readl(c) != 11)
			continue;
		ga.txf = ga.sram + readl(c + 20);
		ga.txb = ga.sram + readl(c + 24);
		ga.rxr = ga.sram + readl(c + 40);
		ga.rxw = ga.sram + readl(c + 44);
		ga.rxb = ga.sram + readl(c + 48);
		ga.len = readl(c + 52);
		ga.ok = ga.len && ga.len <= 64 && readl(c + 56) == 8;
	}
out:
	of_node_put(np);
	pr_info("kxbatt: thermistor channel %s\n", ga.ok ? "ready" : "NOT found, temperature stays unknown");
}

static void ga_exit(void)
{
	ga.ok = false;
	if (ga.sram)
		iounmap(ga.sram);
	if (ga.mbox)
		iounmap(ga.mbox);
	ga.sram = ga.mbox = NULL;
	of_node_put(bat_np);
}

static DEFINE_MUTEX(ga_lock);	/* the ring holds one request: battery poll and board sensors take turns */

static int ga_read_raw(u32 chan)
{
	static u8 seq;
	u32 cmd[2], f, rd, w0, w1;
	int n;

	if (!ga.ok)
		return -ENODEV;
	seq = seq >= 0x3f ? 1 : seq + 1;
	cmd[0] = (u32)seq << 16;
	cmd[1] = chan;
	f = readl(ga.txf);
	if (f >= ga.len)
		return -EIO;
	__iowrite32_copy(ga.txb + 8 * f, cmd, 2);
	writel((f + 1) % ga.len, ga.txf);
	writel(BIT(11) << 16, ga.mbox + 0x08);
	for (n = 0; n < 200; n++) {
		usleep_range(200, 400);
		while ((rd = readl(ga.rxr)) != readl(ga.rxw)) {
			if (rd >= ga.len)
				return -EIO;
			w0 = readl(ga.rxb + 8 * rd);
			w1 = readl(ga.rxb + 8 * rd + 4) & 0xffff;
			writel((rd + 1) % ga.len, ga.rxr);
			if (((w0 >> 16) & 0x3f) == seq)
				return w1 >= 0xfffd ? -EIO : (int)w1;
		}
	}
	ga.ok = false;	/* no answer: never ask again */
	pr_err("kxbatt: thermistor channel does not answer, switched off\n");
	return -ETIMEDOUT;
}

static int ga_read(u32 chan)
{
	int r;

	mutex_lock(&ga_lock);
	r = ga_read_raw(chan);
	mutex_unlock(&ga_lock);
	return r;
}

/* v5.2: board temperatures (DT /sec_thermistor@N: channel, adc_array, temp_array in 0.1 C). Read only on request */
static struct bd { u8 ch; const char *name; struct thermal_zone_device *tz; u32 n, x[32], y[32]; } bd[] = {
	{ 0, "board-ap" }, { 2, "board-wifi" }, { 6, "board-nr" }, { 7, "board-lte" }, { 11, "board-flash" } };

static int bd_temp(struct thermal_zone_device *tz, int *t)
{
	struct bd *b = thermal_zone_device_priv(tz);
	int a = ga_read(b->ch), i;

	if (a < 0)
		return a;
	for (i = 0; i + 1 < b->n; i++)
		if (b->x[i + 1] > b->x[i] && a >= (int)b->x[i] && a <= (int)b->x[i + 1]) {
			*t = 100 * ((int)b->y[i] + ((int)b->y[i + 1] - (int)b->y[i]) * (a - (int)b->x[i]) / (int)(b->x[i + 1] - b->x[i]));
			return 0;
		}
	return -ERANGE;
}
static const struct thermal_zone_device_ops bd_ops = { .get_temp = bd_temp };

static void bd_init(void)
{
	int i, n;

	for (i = 0; ga.ok && i < ARRAY_SIZE(bd); i++) {
		char p[32];
		struct device_node *np;

		snprintf(p, sizeof(p), "/sec_thermistor@%d", bd[i].ch);
		np = of_find_node_by_path(p);
		n = np ? of_property_count_u32_elems(np, "adc_array") : 0;
		if (n > 1 && n <= 32 && !of_property_read_u32_array(np, "adc_array", bd[i].x, n) && !of_property_read_u32_array(np, "temp_array", bd[i].y, n)) {
			bd[i].n = n;
			bd[i].tz = thermal_tripless_zone_device_register(bd[i].name, &bd[i], &bd_ops, NULL);
			if (IS_ERR(bd[i].tz))
				bd[i].tz = NULL;
			else if (thermal_zone_device_enable(bd[i].tz))
				pr_info("kxbatt: zone %s not enabled\n", bd[i].name);
		}
		of_node_put(np);
	}
}

static void bd_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(bd); i++)
		if (bd[i].tz) {
			thermal_zone_device_unregister(bd[i].tz);
			bd[i].tz = NULL;
		}
}

/* raw value -> 0.1 C with the DT table; outside the table = broken sensor = unknown */
static int ga_temp(const char *t, u32 chan)
{
	char a[40], d[40];
	u32 x0 = 0, x1 = 0, y0 = 0, y1 = 0;
	int adc = ga_read(chan), i, n;

	if (adc < 0 || !bat_np)
		return TEMP_NONE;
	snprintf(a, sizeof(a), "battery,%s_adc", t);
	snprintf(d, sizeof(d), "battery,%s_data", t);
	n = of_property_count_u32_elems(bat_np, a);
	for (i = 0; i + 1 < n; i++) {
		if (of_property_read_u32_index(bat_np, a, i, &x0) || of_property_read_u32_index(bat_np, a, i + 1, &x1) ||
		    of_property_read_u32_index(bat_np, d, i, &y0) || of_property_read_u32_index(bat_np, d, i + 1, &y1))
			break;
		if (x1 > x0 && adc >= (int)x0 && adc <= (int)x1)
			return (int)y0 + ((int)y1 - (int)y0) * (adc - (int)x0) / (int)(x1 - x0);
	}
	return TEMP_NONE;
}

static int bat_dt(const char *p, int def)
{
	u32 v;

	return bat_np && !of_property_read_u32(bat_np, p, &v) ? (int)v : def;
}

static void temp_poll(struct kxbatt *kb)
{
	int t = ga_temp("temp_table", ADC_BAT);

	kb->chg_temp = ga_temp("chg_temp_table", ADC_CHG);
	if (tfake != TEMP_NONE) {
		kb->temp = tfake;
		return;
	}
	/* more than 8 C in 20 s is a glitch unless it stays for 3 polls (Android powers off above 68 C) */
	if (t != TEMP_NONE && kb->t_prev != TEMP_NONE && abs(t - kb->t_prev) > 80 && ++kb->t_jump < 3) {
		pr_info("kxbatt: temperature jump %d -> %d ignored\n", kb->t_prev, t);
		return;
	}
	kb->t_jump = 0;
	kb->t_prev = t;
	kb->temp = t;
}

/* Samsung's wired limits. Returns the charge current allowed now (mA), 0 = no charging */
static int temp_limit(struct kxbatt *kb)
{
	int t = kb->temp;

	if (t == TEMP_NONE || !tprot)
		return 3150;
	if (kb->blocked) {	/* a way back needs 3 C / 2 C distance */
		if (t > bat_dt("battery,wire_warm_overheat_thresh", 500) - 30 || t < bat_dt("battery,wire_cold_cool3_thresh", 0) + 20)
			return 0;
	}
	if (t >= bat_dt("battery,wire_warm_overheat_thresh", 500) || t <= bat_dt("battery,wire_cold_cool3_thresh", 0))
		return 0;
	if (t >= bat_dt("battery,wire_normal_warm_thresh", 420))
		return kb->vmv > (kb->blocked ? bat_dt("battery,swelling_high_rechg_voltage", 4050) : 4150) ? 0 : bat_dt("battery,wire_warm_current", 1740);
	if (t <= bat_dt("battery,wire_cool3_cool2_thresh", 50))
		return bat_dt("battery,wire_cool3_current", 480);
	if (t <= bat_dt("battery,wire_cool2_cool1_thresh", 150))
		return bat_dt("battery,wire_cool2_current", 1160);
	return 3150;
}

/* v5 (2026-12-29): state of the self-tuning charger, see tune_fn() */
#define CHG_INT_OK	0xb2	/* bit 7 = 0: input voltage sagging (AICL) */
#define CHG_CNFG_12	0xc3	/* VCHGIN_REG [4:3] */
#define USBC_ADDR	0x25
enum { S_NONE, S_PC, S_CDP, S_WALL, S_PD };
static const char * const src_name[] = { "none", "PC", "CDP", "wall", "PD" };
#define LIM_START	900
static int tune = 1;		/* 0 = fixed ilim_ma / cc_ma as in v4 */
static int hv = 1;		/* 0 = never ask for 9 V */
static int hv_soc = 88;		/* above this a higher voltage is not worth its heat */
module_param(tune, int, 0644);
module_param(hv, int, 0644);
module_param(hv_soc, int, 0644);
static bool user_off;		/* battery/charging_enabled = 0 (LineageOS charging control) */
static bool fast_off;		/* sec/switch/afc_disable = 1 (LineageOS fast charge switch) */
static DEFINE_MUTEX(cm);
static struct {
	bool valid, hvon, climbed, hot;
	int src, lim, cap, tries, ma9, pdo9, gone;
	int nbad, ns, na, prev_avg, prev_lim, avg, dtls;
	s64 sum;
	unsigned long plug_j, lock_j, gone_j;
	int gone_lim, settle, lock_s;
	u32 steps_dn, steps_up;
} tn;
static int tune_cc(struct kxbatt *kb)
{
	int c = tn.src >= S_CDP ? 3150 : cc_ma;

	return tn.hot ? min(c, 1740) : c;
}

static int fg16(struct kxbatt *kb, u8 reg, u16 *v)
{
	int r = i2c_smbus_read_word_data(kb->client, reg);

	if (r < 0)
		return r;
	*v = r;
	return 0;
}

static int chg_xfer(struct kxbatt *kb, char rw, u8 reg, u8 *val)
{
	union i2c_smbus_data d = { .byte = *val };
	int r = i2c_smbus_xfer(kb->client->adapter, CHG_ADDR, 0, rw, reg,
			       I2C_SMBUS_BYTE_DATA, &d);

	if (!r && rw == I2C_SMBUS_READ)
		*val = d.byte;
	return r;
}

static int chg_rd(struct kxbatt *kb, u8 reg, u8 *v) { return chg_xfer(kb, I2C_SMBUS_READ, reg, v); }

static int chg_upd(struct kxbatt *kb, u8 reg, u8 mask, u8 val)
{
	u8 v;
	int r = chg_rd(kb, reg, &v);

	if (r)
		return r;
	v = (v & ~mask) | (val & mask);
	return chg_xfer(kb, I2C_SMBUS_WRITE, reg, &v);
}

static void apply_limits(struct kxbatt *kb)
{
	u8 p = 0, a = 0, b = 0;

	int il = tune && tn.valid ? tn.lim : ilim_ma, cc = tune && tn.valid ? tune_cc(kb) : cc_ma;

	if (!il && !cc)
		return;
	if (tune && !tn.valid)
		il = LIM_START;
	chg_rd(kb, CHG_CNFG_06, &p);
	if ((p & 0x0c) != 0x0c)
		chg_upd(kb, CHG_CNFG_06, 0x0c, 0x0c);
	if (il) {
		int c = clamp(il, 100, 3000) / 25;

		chg_upd(kb, CHG_CNFG_09, 0x7f, c);
	}
	if (cc) {
		int c = clamp(min(cc, max(kb->zone, 100)), 100, 3150) / 50;

		chg_upd(kb, CHG_CNFG_02, 0x3f, c);
	}
	chg_rd(kb, CHG_CNFG_09, &a);
	chg_rd(kb, CHG_CNFG_02, &b);
	if (((a << 8) | b) != kb->last_lim) {
		kb->last_lim = (a << 8) | b;
		if (!tune || !tn.valid)
			dev_info(&kb->client->dev, "charger limits: CHGIN_ILIM %u mA, CHG_CC %u mA\n",
			 (a & 0x7f) * 25, (b & 0x3f) * 50);
	}
}

/* v3 (2026-11-26) slate mode, like Samsung's batt_slate_mode / One UI "Pause USB power delivery": the charger's
 * buck and charger are switched off, so the phone runs from the battery while USB (data, adb) stays connected.
 * For whole-phone battery-current measurements without unplugging. Re-asserted every 20 s (a re-plug can reset the
 * charger); the empty-battery guard still powers off at crit_mv. slate=0 restores the saved mode. */
static int slate;
static void apply_slate(struct kxbatt *kb)
{
	u8 p = 0, m = 0;

	if (!slate && !kb->slate_on)
		return;
	chg_rd(kb, CHG_CNFG_06, &p);
	if ((p & 0x0c) != 0x0c)
		chg_upd(kb, CHG_CNFG_06, 0x0c, 0x0c);
	if (chg_rd(kb, CHG_CNFG_00, &m))
		return;
	if (slate) {
		if (!kb->slate_on) {
			kb->saved_mode = m & 0x0f;
			kb->slate_on = true;
			dev_info(&kb->client->dev, "slate on: charger mode 0x%x -> 0 (running from battery)\n", m & 0x0f);
		}
		if (m & 0x0f)
			chg_upd(kb, CHG_CNFG_00, 0x0f, 0x00);
	} else {
		u8 r = kb->saved_mode ? kb->saved_mode : 0x05;

		if (r == 0x05) {	/* v3.1: same path as the charger "kick": buck first, float, then charge */
			u8 fv = 0;

			chg_upd(kb, CHG_CNFG_00, 0x0f, 0x04);
			if (!chg_rd(kb, CHG_CNFG_04, &fv))
				chg_xfer(kb, I2C_SMBUS_WRITE, CHG_CNFG_04, &fv);
		}
		chg_upd(kb, CHG_CNFG_00, 0x0f, r);
		kb->slate_on = false;
		dev_info(&kb->client->dev, "slate off: charger mode -> 0x%x\n", r);
	}
}

/* v3.1 (2026-11-26): Samsung max77705_charger.c "abnormal" recovery. Input valid (CHGIN_DTLS 3), mode buck+charge
 * (0x5), but CHG_DTLS 0x8 (charger off) for two polls in a row -> mode buck-only, rewrite the float voltage, mode
 * buck+charge. Seen after slate mode: the charger stayed off for ~6 min. Never while slate is on. */
static void apply_temp(struct kxbatt *kb)
{
	int lim = temp_limit(kb);
	u8 m = 0, p = 0;

	if (lim != kb->zone) {
		dev_info(&kb->client->dev, "battery %d, charger %d (0.1 C): charge limit %d mA\n", kb->temp, kb->chg_temp, lim);
		kb->zone = lim;
	}
	/* two polls in a row before charging is stopped; buck stays on, so the phone still runs from the cable */
	kb->block_n = lim ? 0 : kb->block_n + 1;
	if (slate || kb->slate_on || (!kb->blocked && kb->block_n < 2) || (kb->blocked && !lim))
		return;
	if (chg_rd(kb, CHG_CNFG_00, &m))
		return;
	chg_rd(kb, CHG_CNFG_06, &p);
	if ((p & 0x0c) != 0x0c)
		chg_upd(kb, CHG_CNFG_06, 0x0c, 0x0c);
	if (!kb->blocked && !lim && (m & 0x0f) == 0x05) {
		chg_upd(kb, CHG_CNFG_00, 0x0f, 0x04);
		kb->blocked = true;
		dev_warn(&kb->client->dev, "charging stopped: battery %d (0.1 C)\n", kb->temp);
	} else if (kb->blocked && lim) {
		if ((m & 0x0f) == 0x04)	/* not while OTG or anything else owns the mode */
			chg_upd(kb, CHG_CNFG_00, 0x0f, 0x05);
		kb->blocked = false;
		dev_info(&kb->client->dev, "charging again: battery %d (0.1 C)\n", kb->temp);
	}
}

static void chg_kick_if_stuck(struct kxbatt *kb)
{
	u8 d0 = 0, d1 = 0, m = 0, fv = 0;

	if (slate || kb->slate_on || chg_rd(kb, CHG_DETAILS_00, &d0) || chg_rd(kb, CHG_DETAILS_01, &d1) ||
	    chg_rd(kb, CHG_CNFG_00, &m)) {
		kb->stuck_n = 0;
		return;
	}
	if (((d0 >> 5) & 3) != 3 || (d1 & 0x0f) != 0x08 || (m & 0x0f) != 0x05) {
		kb->stuck_n = 0;
		return;
	}
	if (++kb->stuck_n < 2)
		return;
	kb->stuck_n = 0;
	chg_upd(kb, CHG_CNFG_06, 0x0c, 0x0c);
	chg_upd(kb, CHG_CNFG_00, 0x0f, 0x04);
	if (!chg_rd(kb, CHG_CNFG_04, &fv))
		chg_xfer(kb, I2C_SMBUS_WRITE, CHG_CNFG_04, &fv);
	chg_upd(kb, CHG_CNFG_00, 0x0f, 0x05);
	dev_info(&kb->client->dev, "charger was off with valid input (DTLS 0x%02x) - re-armed (float 0x%02x)\n", d1, fv);
}

static void tune_kick(void);
static int status_now(struct kxbatt *kb, int *ctype)
{
	u8 d0 = 0, d1 = 0, m = 0;
	int dtls;

	*ctype = POWER_SUPPLY_CHARGE_TYPE_NONE;
	if (chg_rd(kb, CHG_DETAILS_00, &d0) || chg_rd(kb, CHG_DETAILS_01, &d1))
		return POWER_SUPPLY_STATUS_UNKNOWN;
	/* v3.2 (2026-12-20): OTG (kxotgd): the 5 V on the input is our own boost (mode 0xA), not a charger */
	if (!chg_rd(kb, CHG_CNFG_00, &m) && (m & 0x0a) == 0x0a)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (((d0 >> 5) & 3) != 3)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (tune && !READ_ONCE(tn.valid))
		tune_kick();		/* just plugged in */
	dtls = d1 & 0xf;
	switch (dtls) {
	case 0x0:		/* precharge / dead battery */
		*ctype = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
		return POWER_SUPPLY_STATUS_CHARGING;
	case 0x1: case 0x2:	/* fast charge CC / CV */
		*ctype = POWER_SUPPLY_CHARGE_TYPE_FAST;
		return POWER_SUPPLY_STATUS_CHARGING;
	case 0x3:		/* top-off */
		*ctype = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
		return POWER_SUPPLY_STATUS_CHARGING;
	case 0x4:		/* done */
		return POWER_SUPPLY_STATUS_FULL;
	default:
		if (slate) {
			u16 c;

			if (!fg16(kb, FG_CURRENT, &c) && (s16)c > 0) {
				*ctype = POWER_SUPPLY_CHARGE_TYPE_FAST;
				return POWER_SUPPLY_STATUS_CHARGING;
			}
		}
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
}

static int cap_uah(u16 raw) { return (int)div_u64((u64)raw * 5000000ULL, RSENSE_UOHM); }
static int cur_ua(u16 raw) { return (int)div_s64((s64)(s16)raw * 1562500, RSENSE_UOHM); }

static int kxbatt_get(struct power_supply *psy, enum power_supply_property psp,
		      union power_supply_propval *val)
{
	struct kxbatt *kb = power_supply_get_drvdata(psy);
	int ct, ret = 0;
	u16 raw;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = status_now(kb, &ct);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		status_now(kb, &ct);
		val->intval = ct;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		if (kb->temp != TEMP_NONE && kb->temp >= bat_dt("battery,wire_warm_overheat_thresh", 500))
			val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (kb->temp != TEMP_NONE && kb->temp <= bat_dt("battery,wire_cold_cool3_thresh", 0))
			val->intval = POWER_SUPPLY_HEALTH_COLD;
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = fg16(kb, FG_REPSOC, &raw);
		val->intval = clamp((raw + 128) / 256, 0, 100);
		if (kb->vmv && kb->vmv < low_mv && low_mv > crit_mv) {
			int vc = kb->vmv <= crit_mv ? 0 : (kb->vmv - crit_mv) * 5 / (low_mv - crit_mv);
			if (vc < val->intval)
				val->intval = vc;
		}
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = fg16(kb, FG_VCELL, &raw);
		val->intval = div_u64((u64)raw * 78125ULL, 1000);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		ret = fg16(kb, FG_VFOCV, &raw);
		val->intval = div_u64((u64)raw * 78125ULL, 1000);
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = fg16(kb, FG_CURRENT, &raw);
		val->intval = cur_ua(raw);
		break;
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		ret = fg16(kb, FG_AVGCURRENT, &raw);
		val->intval = cur_ua(raw);
		break;
	case POWER_SUPPLY_PROP_TEMP:
		if (kb->temp != TEMP_NONE) {
			val->intval = kb->temp;
			return 0;
		}
		ret = fg16(kb, FG_TEMP, &raw);
		val->intval = ((s16)raw * 10) / 256;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		ret = fg16(kb, FG_REPCAP, &raw);
		val->intval = cap_uah(raw);
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		ret = fg16(kb, FG_FULLCAPREP, &raw);
		val->intval = cap_uah(raw);
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		ret = fg16(kb, FG_DESIGNCAP, &raw);
		val->intval = cap_uah(raw);
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		ret = fg16(kb, FG_CYCLES, &raw);
		val->intval = raw / 100;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG:
		ret = fg16(kb, FG_TTE, &raw);
		val->intval = (raw * 5625) / 1000;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_FULL_AVG:
		ret = fg16(kb, FG_TTF, &raw);
		val->intval = (raw * 5625) / 1000;
		break;
	default:
		return -EINVAL;
	}
	return ret;
}

static enum power_supply_property kxbatt_props[] = {
	POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_CHARGE_TYPE, POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_TECHNOLOGY, POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW, POWER_SUPPLY_PROP_VOLTAGE_OCV, POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG, POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_NOW, POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN, POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG, POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
};

static const struct power_supply_desc kxbatt_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = kxbatt_props,
	.num_properties = ARRAY_SIZE(kxbatt_props),
	.get_property = kxbatt_get,
};

/* ---------------- v5 ---------------- */
static int uc_xfer(struct kxbatt *kb, char rw, u8 reg, u8 *v)
{
	union i2c_smbus_data d = { .byte = *v };
	int r = i2c_smbus_xfer(kb->client->adapter, USBC_ADDR, 0, rw, reg, I2C_SMBUS_BYTE_DATA, &d);

	if (!r && rw == I2C_SMBUS_READ)
		*v = d.byte;
	return r;
}
static int uc_rd(struct kxbatt *kb, u8 reg)
{
	u8 v = 0;

	return uc_xfer(kb, I2C_SMBUS_READ, reg, &v) ? -EIO : v;
}

/* USB-C firmware command: opcode at 0x21, data from 0x22, 0 at 0x41 starts it, answer from 0x51 (opcode repeated) */
static int uc_op(struct kxbatt *kb, u8 op, int data)
{
	u8 v = op, z = 0, d = data;

	if (uc_xfer(kb, I2C_SMBUS_WRITE, 0x21, &v) || (data >= 0 && uc_xfer(kb, I2C_SMBUS_WRITE, 0x22, &d)) ||
	    uc_xfer(kb, I2C_SMBUS_WRITE, 0x41, &z))
		return -EIO;
	msleep(300);
	return uc_rd(kb, 0x51) == op ? 0 : -EIO;
}

/* offers of the charger (0x30 changes nothing). Returns the number in use, fills the 9 V one */
static int pd_offers(struct kxbatt *kb)
{
	int i, n, b;
	u32 p;

	if (uc_op(kb, 0x30, -1))
		return -EIO;
	b = uc_rd(kb, 0x52);
	if (b < 0)
		return -EIO;
	n = b & 7;
	tn.pdo9 = 0;
	for (i = 0; i < n; i++) {
		int k, v;

		for (p = 0, k = 0; k < 4; k++) {
			v = uc_rd(kb, 0x53 + 4 * i + k);
			if (v < 0)
				return -EIO;
			p |= (u32)v << (8 * k);
		}
		if (!(p >> 30) && ((p >> 10) & 0x3ff) * 50 == 9000 && (p & 0x3ff) * 10 >= 1500) {
			tn.pdo9 = i + 1;
			tn.ma9 = (p & 0x3ff) * 10;
		}
	}
	return (b >> 3) & 7;
}

/* Android: AC or USB, and the power the source can give */
static struct power_supply *cpsy;
static const struct power_supply_desc *cdesc_old;
static struct power_supply_desc cdesc;
static ssize_t current_max_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "%d\n", !tn.valid ? 0 : tn.hvon ? min(1650, tn.ma9) * 1000 : tn.src >= S_WALL ? 1800000 : max(tn.lim, 500) * 1000);
}
static ssize_t voltage_max_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "%d\n", !tn.valid ? 0 : tn.hvon ? 9000000 : 5000000);
}
static DEVICE_ATTR_RO(current_max);
static DEVICE_ATTR_RO(voltage_max);
static void tell(void)
{
	if (cpsy) {
		/* always a writable copy: ours, or the one kxotgfix made of ours */
		((struct power_supply_desc *)READ_ONCE(cpsy->desc))->type =
			tn.valid && tn.src >= S_WALL ? POWER_SUPPLY_TYPE_MAINS : POWER_SUPPLY_TYPE_USB;
		power_supply_changed(cpsy);
	}
	if (g_kb)
		power_supply_changed(g_kb->psy);
}

/* charging off by the user (charge limit): mode 4 = the phone runs from the cable, the battery rests */
static bool user_was;
static void apply_user(struct kxbatt *kb)
{
	u8 m = 0;

	if (slate || kb->slate_on || kb->blocked || (!user_off && !user_was) || chg_rd(kb, CHG_CNFG_00, &m))
		return;
	m &= 0x0f;
	chg_upd(kb, CHG_CNFG_06, 0x0c, 0x0c);
	if (user_off && m == 0x05)
		chg_upd(kb, CHG_CNFG_00, 0x0f, 0x04);
	else if (!user_off && m == 0x04)
		chg_upd(kb, CHG_CNFG_00, 0x0f, 0x05);
	if (user_was != user_off)
		dev_info(&kb->client->dev, "charging %s by Android\n", user_off ? "paused" : "allowed");
	user_was = user_off;
}

static void window_new(void)
{
	tn.ns = tn.nbad = tn.na = 0;
	tn.sum = 0;
}

static void lim_set(struct kxbatt *kb, int ma)
{
	tn.lim = ma;
	apply_limits(kb);
	window_new();
}

static void hv_leave(struct kxbatt *kb, const char *why)
{
	int r;

	lim_set(kb, 500);
	r = uc_op(kb, 0x32, 1);
	msleep(500);
	chg_upd(kb, CHG_CNFG_12, 0x18, 0x00);
	tn.hvon = false;
	tn.cap = 3000;
	tn.climbed = false;
	lim_set(kb, LIM_START);
	dev_info(&kb->client->dev, "back to 5 V (%s)%s\n", why, r ? ", no answer" : "");
	tell();
}

static void hv_enter(struct kxbatt *kb)
{
	int c;

	tn.tries++;
	c = pd_offers(kb);
	if (c < 0 || !tn.pdo9) {
		dev_info(&kb->client->dev, "PD source without a usable 9 V offer (%d)\n", c);
		tn.tries = 99;
		return;
	}
	lim_set(kb, 500);			/* small load while the voltage moves */
	chg_upd(kb, CHG_CNFG_12, 0x18, 0x08);	/* Samsung: VCHGIN_REG 4.6 V on 9 V input */
	uc_op(kb, 0x32, tn.pdo9);
	msleep(700);
	c = pd_offers(kb);
	if (c != tn.pdo9) {
		hv_leave(kb, "9 V not granted");
		return;
	}
	tn.hvon = true;
	tn.cap = 3000;
	tn.climbed = false;
	lim_set(kb, 800);
	dev_info(&kb->client->dev, "9 V granted (offer %d, %d mA)\n", tn.pdo9, tn.ma9);
	tell();
}

static void tune_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(tune_w, tune_fn);	/* ready before the power supply exists */
static void tune_kick(void) { schedule_delayed_work(&tune_w, HZ / 4); }

/*
 * Once a second while a cable is in. Samsung only steps down when the input sags. Here the limit climbs in 100 mA steps and a
 * step is kept only if the input stays quiet AND the battery really gets more; a step that fails is taken back and not
 * tried again for 5 minutes.
 */
static void tune_fn(struct work_struct *w)
{
	struct kxbatt *kb = g_kb;
	u8 d0 = 0, d1 = 0, m = 0, ok = 0;
	int i, top, b, p, src, next = HZ;
	bool valid;
	u16 cr = 0, sr = 0;

	if (!kb)
		return;
	mutex_lock(&cm);
	if (!tune) {			/* switched off by hand: fixed values again */
		if (tn.hvon)
			hv_leave(kb, "tune off");
		memset(&tn, 0, sizeof(tn));
		apply_limits(kb);
		mutex_unlock(&cm);
		return;
	}
	if (chg_rd(kb, CHG_DETAILS_00, &d0) || chg_rd(kb, CHG_CNFG_00, &m))
		goto out;
	valid = ((d0 >> 5) & 3) == 3 && (m & 0x0a) != 0x0a;
	if (!valid) {
		if (tn.valid && ++tn.gone < 3) {
			next = HZ / 2;
			goto out;
		}
		if (tn.valid) {
			int gl = tn.src == S_PC ? tn.lim : 0;

			chg_upd(kb, CHG_CNFG_12, 0x18, 0x00);
			if (user_off && (m & 0x0f) == 0x04)
				chg_upd(kb, CHG_CNFG_00, 0x0f, 0x05);
			memset(&tn, 0, sizeof(tn));
			tn.gone_j = jiffies;
			tn.gone_lim = gl;
			apply_limits(kb);
			tell();
		}
		mutex_unlock(&cm);
		return;			/* no polling without a cable */
	}
	tn.gone = 0;
	if (!tn.valid) {
		bool drop = tn.gone_lim > LIM_START && time_before(jiffies, tn.gone_j + 10 * HZ);

		memset(&tn, 0, sizeof(tn));
		tn.valid = true;
		tn.plug_j = tn.lock_j = jiffies;
		tn.cap = drop ? LIM_START : 3000;	/* a PC port that switched off under load */
		tn.lock_j = drop ? jiffies + 1800 * HZ : jiffies;
		lim_set(kb, LIM_START);
		next = 2 * HZ;
		goto out;
	}
	b = uc_rd(kb, 0x08);
	p = uc_rd(kb, 0x0d);
	src = p >= 0 && (p & 0x10) ? S_PD : b >= 0 && (b & 3) == 3 ? S_WALL : b >= 0 && (b & 3) == 2 ? S_CDP : S_PC;
	if (src > tn.src) {		/* detection takes some seconds and only gets better */
		tn.src = src;
		dev_info(&kb->client->dev, "source: %s (BC %02x PD %02x)\n", src_name[src], b & 0xff, p & 0xff);
		tell();
	}
	tn.hot = kb->chg_temp != TEMP_NONE && kb->chg_temp >= (tn.hot ? 470 : 500);
	if (tn.settle > 0) {		/* the sag signal needs a moment to clear after a drop */
		tn.settle--;
		window_new();
		goto out;
	}
	for (i = 0; i < 3; i++) {
		if (chg_rd(kb, CHG_INT_OK, &ok) || chg_rd(kb, CHG_DETAILS_01, &d1))
			goto out;
		tn.dtls = d1 & 0x0f;
		tn.ns++;
		if (!(ok & 0x80) || tn.dtls == 0x08)
			tn.nbad++;
		if (i < 2)
			msleep(60);
	}
	if ((m & 0x0f) != 0x05) {	/* paused by temperature, Android or a test */
		if (tn.hvon)
			hv_leave(kb, "charging paused");
		window_new();
		next = 5 * HZ;
		goto out;
	}
	if (!fg16(kb, FG_CURRENT, &cr)) {
		tn.sum += cur_ua(cr) / 1000;
		tn.na++;
	}
	fg16(kb, FG_REPSOC, &sr);
	if (tn.hvon) {
		const char *why = !hv || fast_off ? "switched off" : kb->temp == TEMP_NONE ? "temperature unknown" :
			kb->temp >= 420 ? "battery warm" : kb->temp <= 130 ? "battery cold" : tn.hot ? "charger hot" :
			sr / 256 >= 95 || tn.dtls == 4 ? "nearly full" : NULL;

		if (why) {
			hv_leave(kb, why);
			goto out;
		}
	} else if (tn.src == S_PD && hv && !fast_off && tn.tries < 2 && tn.dtls == 1 && !tn.hot && sr / 256 < hv_soc &&
		   kb->temp != TEMP_NONE && kb->temp >= 150 && kb->temp < 400 && time_after(jiffies, tn.plug_j + 15 * HZ)) {
		hv_enter(kb);
		goto out;
	}
	if (tn.ns < 12)
		goto out;
	/* one window of 4 s is full */
	tn.avg = tn.na ? (int)div_s64(tn.sum, tn.na) : 0;
	top = tn.hvon ? min(1650, tn.ma9) : tn.src == S_PD ? 2400 : tn.src == S_WALL ? 2000 : 1500;
	if (time_after(jiffies, tn.lock_j))
		tn.cap = 3000;
	if (tn.nbad >= 2) {
		int low = tn.hvon ? 500 : 400;

		tn.climbed = false;
		if (tn.lim > low) {
			tn.cap = max(tn.lim - 100, low);
			tn.lock_s = clamp(tn.lock_s * 2, 300, 3600);	/* try more again after 5, 10, 20 .. 60 min */
			tn.lock_j = jiffies + (unsigned long)tn.lock_s * HZ;
			tn.steps_dn++;
			dev_info(&kb->client->dev, "input sags at %d mA (%d of %d), going back up to %d mA\n", tn.lim, tn.nbad, tn.ns, tn.cap);
			lim_set(kb, low);
			tn.settle = 4;
		} else {
			window_new();
			next = 5 * HZ;
		}
	} else if (tn.climbed && tn.avg < tn.prev_avg - 80) {
		dev_info(&kb->client->dev, "%d mA brings less (%d against %d mA into the battery), back\n", tn.lim, tn.avg, tn.prev_avg);
		tn.cap = tn.prev_lim;
		tn.lock_j = jiffies + 300 * HZ;
		tn.climbed = false;
		lim_set(kb, tn.prev_lim);
	} else if (tn.dtls == 1 && tn.lim < min(top, tn.cap)) {
		tn.prev_avg = tn.avg;
		tn.prev_lim = tn.lim;
		tn.climbed = true;
		tn.steps_up++;
		lim_set(kb, min(tn.lim + 100, min(top, tn.cap)));
	} else {
		tn.climbed = false;
		window_new();
		next = 5 * HZ;		/* settled */
	}
out:
	mutex_unlock(&cm);
	schedule_delayed_work(&tune_w, next);
}

static int tstat_get(char *b, const struct kernel_param *kp)
{
	return sysfs_emit(b, "source=%s volt=%d limit=%d cap=%d battery=%d mA state=%d down=%u up=%u nine=%d/%d tries=%d hot=%d user_off=%d fast_off=%d\n",
			  src_name[tn.src], tn.valid ? tn.hvon ? 9 : 5 : 0, tn.lim, tn.cap, tn.avg, tn.dtls, tn.steps_dn, tn.steps_up,
			  tn.pdo9, tn.ma9, tn.tries, tn.hot, user_off, fast_off);
}
static const struct kernel_param_ops tstat_ops = { .get = tstat_get };
module_param_cb(tstat, &tstat_ops, NULL, 0444);

static ssize_t charging_enabled_show(struct device *d, struct device_attribute *a, char *b) { return sysfs_emit(b, "%d\n", !user_off); }
static ssize_t charging_enabled_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	bool v;
	int r = kstrtobool(b, &v);

	if (r)
		return r;
	mutex_lock(&cm);
	user_off = !v;
	if (g_kb)
		apply_user(g_kb);
	mutex_unlock(&cm);
	tell();
	return n;
}
static DEVICE_ATTR_RW(charging_enabled);
static ssize_t afc_disable_show(struct device *d, struct device_attribute *a, char *b) { return sysfs_emit(b, "%d\n", fast_off); }
static ssize_t afc_disable_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	int r = kstrtobool(b, &fast_off);

	if (!r && !fast_off)
		tn.tries = 0;
	return r ? r : n;
}
static DEVICE_ATTR_RW(afc_disable);
static struct class *sec_cls;
static struct device *sec_sw;

static void v5_init(struct kxbatt *kb)
{
	if (device_create_file(&kb->psy->dev, &dev_attr_charging_enabled))
		pr_warn("kxbatt: no charging_enabled\n");
	sec_cls = class_create("sec");
	if (IS_ERR(sec_cls)) {
		sec_cls = NULL;
	} else {
		sec_sw = device_create(sec_cls, NULL, MKDEV(0, 0), NULL, "switch");
		if (IS_ERR(sec_sw) || device_create_file(sec_sw, &dev_attr_afc_disable))
			pr_warn("kxbatt: no afc_disable\n");
	}
	cpsy = power_supply_get_by_name("max77705-charger");
	if (cpsy) {
		cdesc_old = cpsy->desc;
		cdesc = *cdesc_old;
		smp_wmb();
		WRITE_ONCE(cpsy->desc, &cdesc);
		if (device_create_file(&cpsy->dev, &dev_attr_current_max) || device_create_file(&cpsy->dev, &dev_attr_voltage_max))
			pr_warn("kxbatt: no current_max/voltage_max\n");
	}
}

static void v5_exit(struct kxbatt *kb)
{
	tune = 0;
	cancel_delayed_work_sync(&tune_w);
	mutex_lock(&cm);
	if (tn.hvon)
		hv_leave(kb, "driver stops");
	if (user_off) {
		user_off = false;
		apply_user(kb);
	}
	mutex_unlock(&cm);
	if (cpsy) {
		device_remove_file(&cpsy->dev, &dev_attr_current_max);
		device_remove_file(&cpsy->dev, &dev_attr_voltage_max);
		if (cpsy->desc == &cdesc)
			WRITE_ONCE(cpsy->desc, cdesc_old);
		power_supply_put(cpsy);
		cpsy = NULL;
	}
	if (sec_cls) {
		if (!IS_ERR_OR_NULL(sec_sw)) {
			device_remove_file(sec_sw, &dev_attr_afc_disable);
			device_unregister(sec_sw);
		}
		class_destroy(sec_cls);
	}
	device_remove_file(&kb->psy->dev, &dev_attr_charging_enabled);
}

/* healthd/BatteryService only re-read on a uevent: poke one every 20 s, and at once on change */
static void kxbatt_work(struct work_struct *w)
{
	struct kxbatt *kb = container_of(to_delayed_work(w), struct kxbatt, work);
	int ct, st = status_now(kb, &ct);
	u16 raw = 0;
	int soc;

	fg16(kb, FG_REPSOC, &raw);
	soc = (raw + 128) / 256;
	{
		u16 vr = 0, cr = 0;
		int ua;

		if (!fg16(kb, FG_VCELL, &vr))
			kb->vmv = (int)div_u64((u64)vr * 78125ULL, 1000000);
		fg16(kb, FG_AVGCURRENT, &cr);
		ua = cur_ua(cr);
		if (kb->vmv && kb->vmv < crit_mv && ua < 0)
			kb->crit_n++;
		else
			kb->crit_n = 0;
		if (kb->crit_n)
			dev_warn(&kb->client->dev, "battery empty: VCELL %d mV avg %d mA (%d/3)\n",
				 kb->vmv, ua / 1000, kb->crit_n);
		if (guard && kb->crit_n >= 3 && !kb->off_sent) {
			kb->off_sent = true;
			dev_emerg(&kb->client->dev, "battery empty (VCELL %d mV, still discharging) - powering off\n", kb->vmv);
			orderly_poweroff(true);
		}
	}
	mutex_lock(&cm);
	apply_limits(kb);	/* cheap; re-asserts after a cable re-plug resets the charger */
	temp_poll(kb);
	apply_temp(kb);
	apply_user(kb);
	apply_slate(kb);
	chg_kick_if_stuck(kb);
	mutex_unlock(&cm);
	if (soc != kb->last_soc || st != kb->last_status)
		dev_info(&kb->client->dev, "soc %d%% status %d\n", soc, st);
	kb->last_soc = soc;
	kb->last_status = st;
	power_supply_changed(kb->psy);
	schedule_delayed_work(&kb->work, 20 * HZ);
}

static int set_ma(const char *v, const struct kernel_param *kp)
{
	int r = param_set_int(v, kp);

	if (!r && g_kb) {
		mutex_lock(&cm);
		apply_limits(g_kb);
		mutex_unlock(&cm);
	}
	return r;
}
static const struct kernel_param_ops ma_ops = { .set = set_ma, .get = param_get_int };
module_param_cb(ilim_ma, &ma_ops, &ilim_ma, 0644);
MODULE_PARM_DESC(ilim_ma, "charger input current limit in mA (0 = leave as is)");
module_param_cb(cc_ma, &ma_ops, &cc_ma, 0644);
MODULE_PARM_DESC(cc_ma, "battery fast-charge current in mA (0 = leave as is)");

static int set_slate(const char *v, const struct kernel_param *kp)
{
	int r = param_set_int(v, kp);

	if (!r && g_kb) {
		mutex_lock(&cm);
		apply_slate(g_kb);
		mutex_unlock(&cm);
	}
	return r;
}
static const struct kernel_param_ops slate_ops = { .set = set_slate, .get = param_get_int };
module_param_cb(slate, &slate_ops, &slate, 0644);
MODULE_PARM_DESC(slate, "1 = charger off, run from battery with USB connected (measurements); 0 = normal");

static int kxbatt_probe(struct i2c_client *client)
{
	struct power_supply_config cfg = {};
	struct kxbatt *kb;
	u16 raw;
	int r;

	kb = devm_kzalloc(&client->dev, sizeof(*kb), GFP_KERNEL);
	if (!kb)
		return -ENOMEM;
	kb->client = client;
	kb->temp = kb->chg_temp = kb->t_prev = TEMP_NONE;
	kb->zone = 3150;
	r = fg16(kb, FG_REPSOC, &raw);
	if (r)
		return dev_err_probe(&client->dev, r, "fuel gauge does not answer\n");
	cfg.drv_data = kb;
	cfg.fwnode = dev_fwnode(&client->dev);
	kb->psy = devm_power_supply_register(&client->dev, &kxbatt_desc, &cfg);
	if (IS_ERR(kb->psy))
		return dev_err_probe(&client->dev, PTR_ERR(kb->psy), "register failed\n");
	i2c_set_clientdata(client, kb);
	ga_init();
	temp_poll(kb);
	v5_init(kb);
	g_kb = kb;
	apply_limits(kb);
	INIT_DELAYED_WORK(&kb->work, kxbatt_work);
	schedule_delayed_work(&kb->work, HZ);
	bd_init();
	dev_info(&client->dev, "battery: %u%% (RepSOC 0x%04x)\n", (raw + 128) / 256, raw);
	return 0;
}

static void kxbatt_remove(struct i2c_client *client)
{
	struct kxbatt *kb = i2c_get_clientdata(client);

	bd_exit();
	cancel_delayed_work_sync(&kb->work);
	v5_exit(kb);
	g_kb = NULL;
	if (kb->blocked)	/* never leave the charger off */
		chg_upd(kb, CHG_CNFG_00, 0x0f, 0x05);
	if (kb->slate_on) {	/* never leave the charger off when the module goes away */
		slate = 0;
		apply_slate(kb);
	}
	ga_exit();
}

/* never hand 9 V to the bootloader */
static void kxbatt_shutdown(struct i2c_client *client)
{
	struct kxbatt *kb = i2c_get_clientdata(client);

	tune = 0;
	cancel_delayed_work_sync(&tune_w);
	mutex_lock(&cm);
	if (tn.hvon)
		hv_leave(kb, "restart");
	if (user_off) {
		user_off = false;
		apply_user(kb);
	}
	mutex_unlock(&cm);
}

static const struct of_device_id kxbatt_of[] = {
	{ .compatible = "maxim,max77705-fuelgauge" },
	{ .compatible = "maxim,max77705-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, kxbatt_of);

static const struct i2c_device_id kxbatt_id[] = { { "max77705-fuelgauge" }, { } };
MODULE_DEVICE_TABLE(i2c, kxbatt_id);

static struct i2c_driver kxbatt_driver = {
	.driver = { .name = "kxbatt", .of_match_table = kxbatt_of },
	.probe = kxbatt_probe,
	.remove = kxbatt_remove,
	.shutdown = kxbatt_shutdown,
	.id_table = kxbatt_id,
};
module_i2c_driver(kxbatt_driver);
MODULE_DESCRIPTION("b0s MAX77705 battery (fuel gauge + charge status/limits) for Android on 6.17");
MODULE_LICENSE("GPL");
