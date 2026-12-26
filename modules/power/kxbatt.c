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
#include <linux/power_supply.h>
#include <linux/workqueue.h>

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
	int stuck_n;		/* v3.1: consecutive polls with the charger off despite valid input */
};
static struct kxbatt *g_kb;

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

	if (!ilim_ma && !cc_ma)
		return;
	chg_rd(kb, CHG_CNFG_06, &p);
	if ((p & 0x0c) != 0x0c)
		chg_upd(kb, CHG_CNFG_06, 0x0c, 0x0c);
	if (ilim_ma) {
		int c = clamp(ilim_ma, 100, 3000) / 25;

		chg_upd(kb, CHG_CNFG_09, 0x7f, c);
	}
	if (cc_ma) {
		int c = clamp(cc_ma, 100, 3150) / 50;

		chg_upd(kb, CHG_CNFG_02, 0x3f, c);
	}
	chg_rd(kb, CHG_CNFG_09, &a);
	chg_rd(kb, CHG_CNFG_02, &b);
	if (((a << 8) | b) != kb->last_lim) {
		kb->last_lim = (a << 8) | b;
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
	apply_limits(kb);	/* cheap; re-asserts after a cable re-plug resets the charger */
	apply_slate(kb);
	chg_kick_if_stuck(kb);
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

	if (!r && g_kb)
		apply_limits(g_kb);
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

	if (!r && g_kb)
		apply_slate(g_kb);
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
	r = fg16(kb, FG_REPSOC, &raw);
	if (r)
		return dev_err_probe(&client->dev, r, "fuel gauge does not answer\n");
	cfg.drv_data = kb;
	cfg.fwnode = dev_fwnode(&client->dev);
	kb->psy = devm_power_supply_register(&client->dev, &kxbatt_desc, &cfg);
	if (IS_ERR(kb->psy))
		return dev_err_probe(&client->dev, PTR_ERR(kb->psy), "register failed\n");
	i2c_set_clientdata(client, kb);
	g_kb = kb;
	apply_limits(kb);
	INIT_DELAYED_WORK(&kb->work, kxbatt_work);
	schedule_delayed_work(&kb->work, HZ);
	dev_info(&client->dev, "battery: %u%% (RepSOC 0x%04x)\n", (raw + 128) / 256, raw);
	return 0;
}

static void kxbatt_remove(struct i2c_client *client)
{
	struct kxbatt *kb = i2c_get_clientdata(client);

	g_kb = NULL;
	cancel_delayed_work_sync(&kb->work);
	if (kb->slate_on) {	/* never leave the charger off when the module goes away */
		slate = 0;
		apply_slate(kb);
	}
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
	.id_table = kxbatt_id,
};
module_i2c_driver(kxbatt_driver);
MODULE_DESCRIPTION("b0s MAX77705 battery (fuel gauge + charge status/limits) for Android on 6.17");
MODULE_LICENSE("GPL");
