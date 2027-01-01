/* SPDX-License-Identifier: GPL-2.0 */
/*
 * kxdc core: direct charging with the PCA9468 (half the voltage, twice the current) of the Galaxy S22 Ultra on native 6.17.
 * Order and register use follow Samsung's pca9468_charger.c and max77705_pd.c. No kernel calls here: the same file runs in the
 * simulator (sim.c). The includer gives: dc_rd/dc_wr (chip 0x57), uc_rd/uc_wr (USB-C chip 0x25), mc_rd (charger 0x69),
 * bat_get(), dms(), say(), halt().
 * Rule: every way out of run() ends with the chip in standby and the charger back at 5 V.
 */
#define R_ID	0x00
#define R_INTS	0x03
#define R_STSA	0x04	/* 7 IIN loop 6 CHG loop 5 VFLT loop 4 cap short 3 VOUT low 2 VBAT over 1 VIN over 0 VIN under */
#define R_STSB	0x05	/* 7 battery missing 6 OCP fast 5 OCP avg 4 active 3 shutdown 2 standby 1 charge timer 0 watchdog */
#define R_ICHG	0x20
#define R_IIN	0x21
#define R_START	0x22	/* 6 enable pin active low 5 standby 4 reverse current detection */
#define R_ADCC	0x23
#define R_ADCF	0x24
#define R_TEMP	0x25
#define R_VFLT	0x27
#define R_SAFE	0x28	/* 7 watchdog on 6:5 time (3 = 8 s) 1:0 VIN over voltage (1 = 30 %) */
#define R_TEST	0x30
#define R_GAIN	0x31
#define R_IMP	0x3d

struct bst { int soc, mv, ma, temp; };	/* %, mV, mA, 0.1 C */
struct dc_cfg { int iin, secs, vstop, tstop, trise, socmax, ppsonly; };
struct dc_sta { int vin, vbat, iin, die, v, maxi, maxv, t; const char *why; };
static struct { int pos, mn, mx, ma; } ap;
static int dc_gain;
static unsigned int ap_sig, trip_sig;	/* offer list of the charger now / of the one that reset */
static int trip_ma, trip_r;

static int dc_upd(int reg, int mask, int val)
{
	int v = dc_rd(reg);

	return v < 0 ? v : dc_wr(reg, (v & ~mask) | (val & mask));
}

/* USB-C firmware command; the answer's first byte after the opcode, or < 0 */
static int uc_cmd(int op, const unsigned char *tx, int n)
{
	int i;

	if (uc_wr(0x21, op))
		return -5;
	for (i = 0; i < n; i++)
		if (uc_wr(0x22 + i, tx[i]))
			return -5;
	if (uc_wr(0x41, 0))
		return -5;
	dms(200);
	for (i = 0; i < 5; i++) {
		if (uc_rd(0x51) == op)
			return uc_rd(0x52);
		dms(60);
	}
	return -110;
}

static int pps_find(int ma)
{
	int b = uc_cmd(0x30, (void *)0, 0), i, k, v;

	ap.pos = 0; ap_sig = 0;
	if (b < 0)
		return b;
	for (i = 0; i < (b & 7); i++) {
		unsigned int p = 0;
		int mx, a;

		for (k = 0; k < 4; k++) {
			v = uc_rd(0x53 + 4 * i + k);
			if (v < 0)
				return v;
			p |= (unsigned int)v << (8 * k);
		}
		ap_sig = ap_sig * 31 + p;
		say("offer %d: %s %u mV %u mA\n", i + 1, p >> 30 == 3 ? "3.3 V up to" : "fixed", p >> 30 == 3 ? ((p >> 17) & 0xff) * 100 : ((p >> 10) & 0x3ff) * 50, p >> 30 == 3 ? (p & 0x7f) * 50 : (p & 0x3ff) * 10);
		if (p >> 28 != 0xc)	/* programmable supply */
			continue;
		mx = ((p >> 17) & 0xff) * 100;
		a = (p & 0x7f) * 50;
		if (mx >= 9000 && a >= ma && (!ap.pos || a > ap.ma)) {
			ap.pos = i + 1; ap.mn = ((p >> 8) & 0xff) * 100; ap.mx = mx; ap.ma = a;
		}
	}
	return ap.pos ? 0 : -19;
}

static int pps_ask(int mv, int ma)
{
	unsigned char t[4];

	if (mv > ap.mx || mv < ap.mn || ma > ap.ma)
		return -34;
	t[0] = ap.pos; t[1] = (mv / 20) & 0xff; t[2] = (mv / 20) >> 8; t[3] = (ma / 50) & 0x7f;
	return uc_cmd(0x3a, t, 4);	/* 0 = sent */
}

static int adc2(int reg, int *a, int *b) { *a = dc_rd(reg); *b = dc_rd(reg + 1); return *a < 0 || *b < 0 ? -5 : 0; }

static int dc_meters(struct dc_sta *s)
{
	int a, b, r;

	if (adc2(0x0a, &a, &b)) return -5;
	s->vin = ((b & 0x3f) << 4 | a >> 4) * 16;
	if (adc2(0x0d, &a, &b)) return -5;
	s->vbat = ((b & 3) << 8 | a) * 5;
	if (adc2(0x08, &a, &b)) return -5;
	r = ((b & 3) << 8 | a) * 489 / 100;
	r += (r - 900) * dc_gain / 100;
	s->iin = r > 0 ? r : 0;
	if (adc2(0x0e, &a, &b)) return -5;
	s->die = (935 - ((b & 15) << 6 | a >> 2)) * 435 / 1000;
	return 0;
}

static int dc_standby(void)
{
	int i, v;

	for (i = 0; i < 6; i++) {
		dc_upd(R_START, 0x70, 0x70);
		dms(10);
		v = dc_rd(R_STSB);
		if (v >= 0 && !(v & 0x10))
			return 0;
		dms(50);
	}
	return -5;
}

static void dc_reset(void)	/* Samsung does this after every stop (only chip revision B4) */
{
	if ((dc_rd(R_GAIN) & 15) != 9)
		return;
	dc_wr(R_TEST, 0x5b); dc_wr(0x4f, 0x11); dc_wr(0x4b, 0x40);
	dms(6);
	dc_upd(R_SAFE, 0x03, 0x01);
	dc_upd(R_START, 0x70, 0x70);
	dc_upd(R_IIN, 0x80, 0);
	dc_wr(R_ADCF, 0xee);
}

static int dc_setup(const struct dc_cfg *c)
{
	int r = 0, g = dc_rd(R_GAIN);

	if (g < 0)
		return g;
	dc_gain = (g >> 4) > 7 ? (g >> 4) - 16 : g >> 4;
	r |= dc_upd(R_START, 0xff, 0x73);			/* standby, reverse current detection, 5 mOhm, 980 kHz */
	r |= dc_wr(R_SAFE, 0x80 | 0x60 | 0x01);			/* watchdog 8 s, VIN over voltage 30 % */
	r |= dc_upd(R_TEMP, 0xc0, 0xc0);
	r |= dc_wr(0x29, 0); r |= dc_upd(0x2a, 0x03, 0);	/* no thermistor on this chip */
	r |= dc_wr(R_ADCF, 0xee);
	r |= dc_wr(R_TEST, 0x5b); r |= dc_wr(0x3f, 0x10); r |= dc_wr(R_TEST, 0);
	r |= dc_wr(R_IIN, (c->iin + 50) / 100 + 1);		/* one step above, no increment */
	r |= dc_upd(R_ICHG, 0x7f, (2 * c->iin + 500) / 100);
	r |= dc_wr(R_VFLT, (c->vstop + 20 - 3725) / 5);
	r |= dc_upd(R_ADCC, 0xc0, 0xc0);			/* meters on, also in standby */
	return r ? -5 : 0;
}

static int dc_enable(void)
{
	int r = 0, i, v;

	r |= dc_wr(R_TEST, 0x5b); r |= dc_upd(R_IMP, 0x08, 0);
	r |= dc_wr(0x41, 0x08); r |= dc_wr(0x43, 0x01); r |= dc_wr(0x4b, 0x00);	/* Samsung: input current meter fix */
	if (r || dc_upd(R_START, 0x20, 0))
		return -5;
	dms(150);
	r |= dc_upd(R_IMP, 0x08, 0x08); r |= dc_upd(0x41, 0x08, 0); r |= dc_wr(R_TEST, 0);
	r |= dc_upd(R_TEMP, 0x08, 0x08);
	if (r)
		return -5;
	for (i = 0; i < 6; i++) {
		v = dc_rd(R_STSB);
		if (v < 0 || v & 0xeb)
			return -5;
		if (v & 0x10)
			return 0;
		dms(50);
	}
	return -110;
}

static const char *dc_fault(const struct dc_cfg *c, const struct dc_sta *s, const struct bst *b, int t0)
{
	int a = dc_rd(R_STSA), d = dc_rd(R_STSB), m = mc_rd(0xb3);

	if (a < 0 || d < 0) return "chip does not answer";
	if (m < 0 || ((m >> 5) & 3) != 3) return "cable out";
	if (a & 0x10) return "capacitor short";
	if (a & 0x08) return "output voltage low";
	if (a & 0x04) return "battery over voltage (chip)";
	if (a & 0x02) return "input over voltage";
	if (d & 0x60) return "over current (chip)";
	if (d & 0x80) return "battery missing (chip)";
	if (d & 0x03) return "chip timer";
	if (!(d & 0x10)) return a & 0x01 ? "input voltage low" : "chip stopped by itself";
	if (s->iin > c->iin + 400) return "input current too high";
	if (s->vbat >= c->vstop + 30 || b->mv >= c->vstop + 30) return "battery voltage too high";
	if (s->die > 95) return "chip hot";
	if (b->temp >= c->tstop) return "battery warm";
	if (b->temp - t0 >= c->trise) return "battery warms too fast";
	return (void *)0;
}

static struct { int n, vin, iin, vbat, v, r, a, d; } bx[12];

static void dc_box(int n, const struct dc_sta *s, int v, int r)
{
	int k = n % 12;

	bx[k].n = n; bx[k].vin = s->vin; bx[k].iin = s->iin; bx[k].vbat = s->vbat; bx[k].v = v; bx[k].r = r;
	bx[k].a = dc_rd(R_STSA); bx[k].d = dc_rd(R_STSB);
}

static void dc_boxout(int n)	/* first what the chip and the USB-C chip say now, then the past */
{
	struct dc_sta x = { 0 };
	int k, i, st[5], u[13];

	for (i = 0; i < 5; i++) st[i] = dc_rd(1 + i);
	dc_meters(&x);
	dc_standby();	/* first off, then write */
	for (i = 0; i < 13; i++) u[i] = uc_rd(2 + i);
	say("stop: chip 01-05 %02x %02x %02x %02x %02x, charger b2 %02x b3 %02x, in now %d mV\n", st[0], st[1], st[2], st[3], st[4], mc_rd(0xb2), mc_rd(0xb3), x.vin);
	say("stop: usb-c 02-0e %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12]);
	for (i = 1; i < 5; i++) { dms(40); dc_meters(&x); say("stop +%d: in %d mV\n", i, x.vin); }
	for (k = n > 11 ? n - 11 : 0; k <= n; k++) {
		i = k % 12;
		if (bx[i].n == k)
			say("box %d: in %d mV %d mA, battery %d mV, asked %d answer %d, sts %02x %02x\n", k, bx[i].vin, bx[i].iin, bx[i].vbat, bx[i].v, bx[i].r, bx[i].a, bx[i].d);
	}
}

static void dc_run(const struct dc_cfg *c0, struct dc_sta *s)
{
	struct dc_cfg lim = *c0;
	const struct dc_cfg *c = &lim;
	static const unsigned char on[4] = { 1, 250, 0, 20 }, off[1] = { 0 }, fix[1] = { 1 };	/* PPS on: 5 V 1 A first */
	struct bst b = { 0 };
	int v, t0, vmax, i, r, n, cur, lr = 0, tap = 0, voff = 0, res = 0, most, ibest = 0, vbest = 0, sat = 0,  ppson = 0, touched = 0;
	const char *f = (void *)0;

	s->why = "?"; s->maxi = s->maxv = s->t = 0;
	if (c->iin < 1000 || c->iin > 2250 || c->vstop > 4300 || c->secs > 1800) { s->why = "settings out of range"; return; }
	if (dc_rd(R_ID) != 0x18) { s->why = "no chip"; return; }
	if (bat_get(&b)) { s->why = "no battery data"; return; }
	if (b.soc > c->socmax || b.soc < 10) { s->why = "battery level outside the range"; return; }
	if (b.temp < 150 || b.temp > c->tstop - 30) { s->why = "battery temperature outside the range"; return; }
	if (b.mv < 3500 || b.mv > c->vstop - 50) { s->why = "battery voltage outside the range"; return; }
	r = mc_rd(0xb3);
	if (r < 0 || ((r >> 5) & 3) != 3) { s->why = "no cable"; return; }
	r = mc_rd(0xb7);
	if (r < 0 || r & 0x0f) { s->why = "normal charger is not paused"; return; }
	r = uc_rd(0x0d);
	if (r < 0 || !(r & 0x10)) { s->why = "no PD contract"; return; }
	cur = c->iin / 50 * 50;
	if (pps_find(cur)) { s->why = "charger has no PPS up to 9 V or more"; return; }
	say("PPS offer %d: %d-%d mV %d mA\n", ap.pos, ap.mn, ap.mx, ap.ma);
	t0 = b.temp;
	touched = 1;
	if (dc_standby() || dc_setup(c)) { s->why = "chip setup failed"; goto out; }
	r = uc_cmd(0x3c, on, 4);
	ppson = 1;
	if (r < 0 || !(r & 1)) { s->why = "PPS not switched on"; goto out; }
	dms(300);
	v = (2 * b.mv + 300 + 19) / 20 * 20;
	if (v > ap.mx) { s->why = "charger voltage too low for this battery"; goto out; }
	r = pps_ask(v, cur);
	if (r) { s->why = "voltage request refused"; goto out; }
	for (i = 0; i < 12; i++) {	/* the charger needs up to ~300 ms */
		dms(150);
		if (dc_meters(s)) { s->why = "meters fail"; goto out; }
		if (s->vin > v * 95 / 100 && s->vin < v * 105 / 100 && i > 2)
			break;
	}
	s->v = v;
	say("asked %d mV, measured %d mV, battery %d mV (gauge %d)\n", v, s->vin, s->vbat, b.mv);
	if (i == 12) { s->why = "input voltage is not what was asked"; goto out; }
	if (s->vbat < b.mv - 150 || s->vbat > b.mv + 150) { s->why = "the two battery voltages differ"; goto out; }
	voff = s->vin - v;	/* what the charger gives above the request, without load */
	if (c->ppsonly) { s->why = "voltage test done"; goto out; }

	if (dc_enable()) { s->why = "chip does not start"; say("status %02x %02x %02x\n", dc_rd(R_INTS), dc_rd(R_STSA), dc_rd(R_STSB)); goto out; }
	for (n = 0; n < c->secs * 2; n++) {
		int ask = 0;

		dms(n < 6 ? 100 : 500);
		if (halt()) { s->why = "stopped by hand"; goto out; }
		if (dc_meters(s)) { s->why = "meters fail"; goto out; }
		bat_get(&b);
		if (s->iin > s->maxi) s->maxi = s->iin;
		if (s->vbat > s->maxv) s->maxv = s->vbat;
		s->t = n / 2;
		if (n && n % 240 == 0)	/* warming is judged per 2 minutes */
			t0 = b.temp;
		dc_box(n, s, v, lr);
		f = dc_fault(c, s, &b, t0);
		if (f) {
			s->why = f;
			dc_boxout(n);
			if (((mc_rd(0xb3) >> 5) & 3) != 3 || mc_rd(0xb3) < 0) {
				s->why = "cable out";
			} else if (n && s->vin < 6000 && !(dc_rd(R_STSB) & 0x60)) {	/* cable still in, but only 5 V left */
				trip_ma = bx[(n - 1) % 12].iin; trip_sig = ap_sig; trip_r = res;
				s->why = "connection reset, back at 5 V";
				say("reset (usb-c message %02x: 16 charger, 19 phone) after %d mA at %d mV asked\n", uc_rd(0x0c), trip_ma, bx[(n - 1) % 12].v);
			}
			goto out;
		}
		if (dc_wr(R_SAFE, 0xe1)) { s->why = "chip does not answer"; goto out; }
		if (n % 4 == 0)
			say("%3d s: in %d mV %d mA (asked %d), battery %d mV %d mA %d.%d C, chip %d C\n", n / 2, s->vin, s->iin, v, s->vbat, b.ma, b.temp / 10, b.temp % 10, s->die);
		if (n < 6)
			continue;
		if (!tap && !sat && n % 2 == 1) {
			if (s->iin > ibest + 20 || !vbest) { ibest = s->iin; vbest = v; }
			else if (v >= vbest + 120 && s->iin > 900) {
				sat = 1; v = vbest; ask = 1;
				lim.iin = s->iin < c0->iin ? s->iin : c0->iin;
				say("charger gives no more than %d mA, back to %d mV\n", s->iin, v);
			}
		}
		if (!tap && !sat && s->iin > 700 && n % 2 == 1) {	/* v has been steady for one reading */
			r = (v + voff - s->vin) * 1000 / s->iin;	/* mOhm between charger and chip */
			if (r > 50 && r < 3000) res = res ? (res * 3 + r) / 4 : r;
			most = res ? 880 * 1000 / res : 9999;
			if (trip_ma && trip_sig == ap_sig && res > trip_r * 3 / 4 && res < trip_r * 5 / 4 && most > trip_ma * 92 / 100)
				most = trip_ma * 92 / 100;
			if (most < 800) most = 800;
			most = most < c0->iin ? most : c0->iin;
			if (n > 12 && (most < lim.iin - 30 || (most > lim.iin + 30)))  {
				say("cable %d mOhm: at most %d mA\n", res, most);
				lim.iin = most;
			}
		}
		/* keep the current by moving the voltage in small steps, room above twice the battery grows with the cable loss (0.6 ohm measured) */
		i = 500 + s->iin * 6 / 10;
		if (i > 1700) i = 1700;
		vmax = 2 * s->vbat + i;
		if (vmax > 10000) vmax = 10000;
		if (vmax > ap.mx) vmax = ap.mx;
		if (n % 2 == 0 && (s->vbat >= c->vstop - 5 || b.mv >= c->vstop - 5)) {	/* full enough for this current: less */
			if (!tap) say("taper starts at %d s, %d mV\n", n / 2, s->vbat);
			tap = 1;
			lim.iin = (s->iin < lim.iin ? s->iin : lim.iin) - 50;
			if (lim.iin < 1000) { s->why = "full for fast charging"; goto out; }
			v -= 40; ask = 1;
		} else if (n % 2 == 0) {
			if (!tap && !sat && s->iin < c->iin - 100 && v + 40 <= vmax) { v += 40; ask = 1; }
			else if (s->iin > c->iin + 100 || v > vmax) { v -= 40; ask = 1; }
		}
		if (ask || n % 8 == 0) {	/* the charger drops out without a request every 10 s */
			r = pps_ask(v, cur);
			if (r) { dms(300); r = pps_ask(v, cur); }
			lr = r;
			if (r) { s->why = "charger lost"; dc_boxout(n); goto out; }
			s->v = v;
		}
	}
	s->why = "time over";
out:
	if (touched) {
		r = dc_standby();
		if (r)
			say("CHIP DOES NOT STOP, taking the voltage away\n");
	}
	if (ppson) {
		pps_ask(5000 < ap.mn ? ap.mn : 5000, 1000);
		dms(200);
		uc_cmd(0x3c, off, 1);
		dms(100);
		uc_cmd(0x32, fix, 1);	/* offer 1 = 5 V */
	}
	if (touched) {
		dc_standby();
		dc_reset();
		dc_upd(R_ADCC, 0xc0, 0);
		dc_upd(R_SAFE, 0x80, 0);
	}
	say("end after %d s: %s. Most: %d mA in, %d mV battery\n", s->t, s->why, s->maxi, s->maxv);
}
