// SPDX-License-Identifier: GPL-2.0
// simulator for kxdc_core.h: PPS charger (voltage, current limit, drops out after 12 s without a request), cable, PCA9468, battery. Faults by number
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
static unsigned char R[256], U[256]; static double T, vset, iset, ocv, vb, vin, iin, temp, heat; static double RC = 0.15, iin0; static int lst; static int pps, last_req, fault, quiet, active, i2c_dead, cable = 1, lastwd, mode0, overv, wd_fired, req_bad; static double iinmax, vbmax;
static double tnow(void) { return T; }
static void step(double s)
{
	double rb = 0.045, rc = RC, sys = 0.5; T += s;
	if (fault == 7 && T > 8) cable = 0;
	if (pps && tnow() - last_req > 12) { pps = 0; vset = 5000; }
	if (active && (R[0x28] & 0x80) && T - lastwd > 8) { active = 0; wd_fired = 1; R[5] = 0x04 | 1; }
	double vt = cable ? vset : 0; iin0 = iin; iin = 0;
	if (fault == 13 && iin0 > 1750) { pps = 0; vset = 5000; fault = 0; }
	if (active) {	/* vin/2 - 2*iin*r = vbat, charger current limit */
		double ve = ocv; iin = (vt - 2 * ve) / (1000 * (rc + 4 * rb + 0.1)) * 1000; double lim = iset * 1.03; if (fault == 14 && lim > 1810) lim = 1810; double cfg = (R[0x21] & 63) * 100.0; if (fault != 5) { if (iin > lim) iin = lim; if (iin > cfg) iin = cfg; } if (iin < 0) iin = 0; if (fault == 5 && T > 10) iin += 800;
		if (fault == 8 && T > 10) { active = 0; R[5] = 0x40 | 4; }
		if (vt < 2 * ve) { R[4] |= 1; active = 0; R[5] = 4; }
	}
	vb = ocv + (2 * iin - sys * 1000) * rb; vin = vt - iin * rc; if (active && vin > 2 * vb + 400) vin = 2 * vb + 400;
	double vf = 3725 + 5 * R[0x27]; if (active && vb > vf + 60) { R[4] |= 4; }
	ocv += 2 * iin * s * (fault == 6 ? 0.02 : 0.0003); temp += active ? s * (fault == 9 ? 2.0 : 0.008) : 0; heat = 40 + iin / 50;
	if (iin > iinmax) iinmax = iin; if (vb > vbmax) vbmax = vb;
	int a = vin / 16; R[0x0a] = (a & 15) << 4; R[0x0b] = a >> 4; a = vb / 5; R[0x0d] = a & 255; R[0x0e] = a >> 8 | ((935 - (int)(heat / 0.435)) & 63) << 2; R[0x0f] = (935 - (int)(heat / 0.435)) >> 6; a = iin / 4.89; R[8] = a & 255; R[9] = a >> 8;
	if (active) R[5] = 0x10;
}
static void dms(int m) { while (m > 0) { step(m > 10 ? 0.01 : m / 1000.0); m -= 10; } }
static int dc_rd(int r) { if (i2c_dead) return -5; if (fault == 4 && T > 9) i2c_dead = 1; lastwd = T; return R[r]; }
static int dc_wr(int r, int v) { if (i2c_dead) return -5; lastwd = T; R[r] = v; if (r == 0x22) { int on = !(v & 0x20); if (on && !active && fault != 3) { if (vset < 2 * vb) { R[4] |= 1; } else active = 1; } if (!on) { active = 0; } R[5] = active ? 0x10 : R[5] & 0x40 ? 0x44 : 0x04; } if (r == 0x4b && v == 0x40) { R[0x20] = 0; R[0x22] = 0x73; } return 0; }
static int uc_rd(int r) { return U[r]; }
static int uc_wr(int r, int v)
{
	U[r] = v; if (r != 0x41) return 0;
	U[0x51] = U[0x21]; U[0x52] = 0;
	switch (U[0x21]) {
	case 0x30: {
#define FX(v,i) ((v)/50 << 10 | (i)/10)
#define PP(lo,hi,i) (0xc0000000u | (hi)/100 << 17 | (lo)/100 << 8 | (i)/50)
		static const unsigned l[6][7] = {
			{ FX(5000,3000), FX(9000,3000), FX(12000,2500), PP(3300,5900,3000), PP(3300,11000,3000) },
			{ FX(5000,3000), FX(9000,2770), PP(3300,5900,3000), PP(3300,11000,2250) },
			{ FX(5000,3000), FX(9000,3000), FX(15000,3000), FX(20000,2250), PP(3300,11000,4050), PP(3300,16000,2800), PP(3300,21000,2100) },
			{ FX(5000,3000), FX(9000,3000), FX(15000,3000), FX(20000,2250), PP(3300,21000,2250) },
			{ FX(5000,3000), FX(9000,3000), FX(15000,3000), FX(20000,2250), PP(3300,21000,3000), PP(3300,11000,3000) },
			{ FX(5000,3000), FX(9000,3000), FX(15000,3000), FX(20000,2250) } };
		static const int cnt[6] = { 5, 4, 7, 5, 6, 4 }; int n = fault == 1 ? 3 : cnt[lst];
		U[0x52] = n | 1 << 3; for (int i = 0; i < n; i++) for (int k = 0; k < 4; k++) U[0x53 + 4 * i + k] = l[lst][i] >> 8 * k; break; }
	case 0x3c: if (U[0x22]) { pps = 1; vset = 5000; iset = 1000; last_req = T; U[0x52] = 1; } else { pps = 0; } break;
	case 0x3a: { int v = (U[0x23] | U[0x24] << 8) * 20, a = U[0x25] * 50; if (!pps) { U[0x52] = 4; break; } if (fault == 10 && T > 10) { U[0x52] = 7; break; } if (v < 3300 || v > 11000 || a > 3000) { U[0x52] = 2; req_bad = 1; break; } last_req = T; if (v > overv) overv = v; if (fault != 2) { vset = v; iset = a; } break; }
	case 0x32: vset = 5000; iset = 3000; pps = 0; break;
	}
	return 0;
}
static int mc_rd(int r) { return r == 0xb3 ? (cable ? 0xe0 : 0) : r == 0xb7 ? mode0 : 0; }
struct bst; static int bat_get(struct bst *b);
static void say(const char *f, ...) { if (quiet) return; va_list a; va_start(a, f); printf("   [%5.1f] ", T); vprintf(f, a); va_end(a); }
static int halt(void) { return fault == 11 && T > 12; }
#include "kxdc_core.h"
static int soc0 = 57; static int bat_get(struct bst *b) { b->soc = soc0; b->mv = vb; b->ma = 2 * iin - 500; b->temp = temp * 10; return 0; }
static void init(int f) { memset(R, 0, 256); memset(U, 0, 256); R[0] = 0x18; R[0x22] = 0x73; R[5] = 4; R[0x31] = 0x29; U[0x0d] = 0x57; T = 0; vset = 5000; iset = 3000; ocv = 3880; temp = 28; pps = active = i2c_dead = 0; cable = 1; fault = f; mode0 = 0; soc0 = 57; iinmax = vbmax = 0; overv = wd_fired = req_bad = 0; lastwd = last_req = 0; step(0.01); }
static int bad, n;
static void t(int f, const char *name, const char *want, struct dc_cfg c)
{
	struct dc_sta s = { 0 }; double ms = 0; init(f); if (f == 20) mode0 = 5; if (f == 21) soc0 = 90; if (f == 22) temp = 41; if (f == 23) { ocv = 4190; step(0.01); } if (f == 24) { ocv = 4140; step(0.01); } if (f == 25) cable = 0;
	quiet = f != 0; dc_run(&c, &s); int a0 = active; for (int i = 0; i < 1500; i++) step(0.01); (void)ms;
	int ok = (!strcmp(s.why, want) || (f == 5 && !strcmp(s.why, "time over") && iinmax < c.iin + 401)) && !active && (!a0 || i2c_dead) && (!cable || vset == 5000) && iinmax < c.iin + 401 + (f == 5 ? 3000 : 0) && vbmax < c.vstop + 60 && !req_bad && overv <= 11000; n++; if (!ok) bad++;
	printf("%s %-42s -> %s | %d s, most %.0f mA in, %.0f mV battery, %d mV asked, end %s %.0f V%s\n", ok ? "PASS" : "FAIL", name, s.why, s.t, iinmax, vbmax, overv, active ? "ACTIVE" : "standby", vset / 1000, wd_fired ? ", chip's own watchdog stopped it" : "");
}
int main(void)
{
	struct dc_cfg c = { 1000, 60, 4200, 380, 30, 70, 0 }, p = c, h = c; p.ppsonly = 1; h.iin = 2250; h.secs = 600;
	t(0, "normal, 1 A, 60 s", "time over", c); t(0, "voltage only", "voltage test done", p); t(12, "2.25 A until the limit", "full for fast charging", h);
	t(1, "charger without PPS", "charger has no PPS up to 9 V or more", c); t(2, "charger ignores the request", "input voltage is not what was asked", c); t(3, "chip does not start", "chip does not start", c);
	t(4, "chip stops answering", "meters fail", c); t(5, "current runs away", "input current too high", c); t(6, "battery fills", "full for fast charging", c); t(7, "cable out", "cable out", c);
	t(8, "over current bit", "over current (chip)", c); t(9, "battery heats", "battery warms too fast", c); t(10, "charger refuses later", "charger lost", c); t(11, "stop by hand", "stopped by hand", c);
	t(20, "normal charger still on", "normal charger is not paused", c); t(21, "battery 90 %", "battery level outside the range", c); t(22, "battery 41 C", "battery temperature outside the range", c); t(23, "battery 4.19 V", "battery voltage outside the range", c); t(25, "no cable", "no cable", c);
	{ static const char *nm[6] = { "", "25 W", "45 W, 11 V and 21 V ranges", "45 W, only a 21 V range", "45 W, 21 V range listed first", "45 W without PPS" };
	for (lst = 1; lst < 6; lst++) { printf("-- %s\n", nm[lst]); if (lst == 5) { t(30, "1 A", "charger has no PPS up to 9 V or more", c); continue; }
		t(30, "voltage only", "voltage test done", p); printf("   offer %d, up to %d mV, %d mA\n", ap.pos, ap.mx, ap.ma); t(30, "1 A, 60 s", "time over", c); t(5, "current runs away", "input current too high", c); t(7, "cable out", "cable out", c); t(24, "battery nearly full, 4.14 V", "full for fast charging", c); t(12, "2.25 A", lst ? "full for fast charging" : "", h); } }
	lst = 1; for (RC = 0.3; RC < 0.95; RC += 0.3) { struct dc_cfg m = c; int k; printf("-- cable %.1f ohm\n", RC); for (k = 1000; k <= 2000; k += 500) { m.iin = k; t(30, "60 s", "time over", m); printf("   wanted %d\n", k); t(7, "cable out", "cable out", m); t(5, "current runs away", "input current too high", m); t(8, "over current bit", "over current (chip)", m); } }
	{ struct dc_cfg m = c; m.iin = 2000; RC = 0.28; lst = 0; printf("-- charger resets at 1.75 A\n"); t(13, "first run finds the limit", "connection reset, back at 5 V", m); printf("   remembered %d\n", trip_ma); t(13, "second run stays below", "time over", m); lst = 2; t(30, "another charger: full current", "time over", m);  lst = 0; RC = 0.15; t(30, "same charger, better cable: full", "time over", m);
		RC = 0.6; t(30, "bad cable 0.6 ohm: limited", "time over", m); RC = 0.9; t(30, "very bad cable 0.9 ohm", "time over", m); }
	{ struct dc_cfg m = c; m.iin = 2000; m.secs = 1800; RC = 0.28; lst = 0; trip_ma = 0; printf("-- long run with taper\n"); t(6, "fast filling battery", "full for fast charging", m); t(12, "2 A to the end", "full for fast charging", m); m.iin = 2250; t(12, "2.25 A to the end", "full for fast charging", m); m.iin = 2000; m.vstop = 4300; m.secs = 1800; t(12, "limit 4.30 V", "full for fast charging", m); }
	{ struct dc_cfg m = c; m.iin = 2250; RC = 0.28; lst = 0; trip_ma = 0; printf("-- charger that gives 1.8 A only\n"); t(14, "stays at its limit", "time over", m); printf("   last request %d mV\n", (int)vset); t(7, "cable pulled", "cable out", m); printf("   remembered %d\n", trip_ma); }
	printf("%d of %d passed\n", n - bad, n); return bad;
}
