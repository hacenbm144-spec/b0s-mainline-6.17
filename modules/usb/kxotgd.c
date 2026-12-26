// SPDX-License-Identifier: GPL-2.0
// kxotgd - USB OTG conductor for b0s (S22 Ultra) on native 6.17 (2026-12-20)
// The MAX77705's own USB-C firmware detects what is plugged in (0x25 reg 0x0a, CCStat: 0 none, 1 we are powered, 2 we are
// the source = an OTG adapter). On 2: dwc3 -> host, then CHGIN boost on (charger 0x69: OTG limit 900 mA, mode 0xA, values from
// Samsung's max77705_charger.c). On anything else: boost off, old charger mode back, dwc3 -> device.
// Never drives 5 V while the charger input already has power (PC or charger cable). Switches off on a held over-current flag.
// Needs kxotgdr.ko (dual role). Status: /dev/kxotgd.now  Log: stdout. SIGTERM restores everything.
#include <dirent.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#define USBC 0x25
#define CHG 0x69
#define CC_STATUS0 0x0a
#define DET00 0xb3	// CHGIN_DTLS [6:5]: 3 = input power present
#define DET02 0xb5	// BYP_DTLS [3:0]: bit0 = OTG current limit
#define CNFG00 0xb7	// MODE [3:0]: 5 buck+charge, 0xA boost+OTG
#define CNFG02 0xb9	// OTG_ILIM [7:6]: 1 = 900 mA
#define CNFG06 0xbd	// CHGPROT [3:2]: 3 = unlocked
#define MODEF "/sys/kernel/debug/usb/10b00000.usb/mode"

static int fd, otg, saved = 5, blocked;
static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static double up(void) { struct timespec t; clock_gettime(CLOCK_BOOTTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void say(const char *f, ...)
{
	va_list a; printf("%.2f ", up()); va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); fflush(stdout);
}
static int xfer(int addr, char rw, int reg, int *v)
{
	union i2c_smbus_data d = { .byte = *v };
	struct i2c_smbus_ioctl_data q = { .read_write = rw, .command = reg, .size = I2C_SMBUS_BYTE_DATA, .data = &d };
	for (int i = 0; i < 3; i++) {
		if (!ioctl(fd, I2C_SLAVE_FORCE, addr) && !ioctl(fd, I2C_SMBUS, &q)) { *v = d.byte; return 0; }
		usleep(3000);
	}
	return -1;
}
static int rd(int addr, int reg) { int v = 0; return xfer(addr, I2C_SMBUS_READ, reg, &v) ? -1 : v; }
static int upd(int reg, int mask, int val)	// charger only
{
	int v = rd(CHG, reg), n;
	if (v < 0) return -1;
	n = (v & ~mask) | (val & mask);
	return n == v ? 0 : xfer(CHG, I2C_SMBUS_WRITE, reg, &n);
}
// MAX77705 USB-C firmware command: opcode + data at 0x21.., 0 at 0x41 starts it, answer at 0x51 (opcode) and 0x52..
static int opcode(int op, int nw, int d0, int *ans)
{
	int v = op, z = 0, a = -1;
	if (xfer(USBC, I2C_SMBUS_WRITE, 0x21, &v)) return -1;
	if (nw && xfer(USBC, I2C_SMBUS_WRITE, 0x22, &d0)) return -1;
	if (xfer(USBC, I2C_SMBUS_WRITE, 0x41, &z)) return -1;
	for (int i = 0; i < 40; i++) {
		usleep(20000);
		if ((a = rd(USBC, 0x51)) == op) { if (ans) *ans = rd(USBC, 0x52); return 0; }
	}
	return -1;
}
// The chip powers 5 V itself ("auto VBUS") unless told not to, and then waits for a supply that is not wired that way:
// an adapter stayed at "pin found, not connected" (CC_STATUS0 0x80). Samsung's driver sends this at every start.
static void chip_init(void)
{
	int a = -1, c = -1, r = opcode(0x54, 1, 0x00, &a), q = opcode(0x0b, 0, 0, &c);
	say("auto VBUS off: %s (answer %02x), CCCTRL1 %02x%s", r ? "FAILED" : "ok", a, c, q ? " (no answer)" : "");
}
// Android learns about the cable only from a power_supply uevent; kxbatt sends one every 20 s
static void poke(void)
{
	int f = open("/sys/class/power_supply/battery/uevent", O_WRONLY);
	if (f >= 0) { if (write(f, "change", 6) < 0) {} close(f); }
}
static int role(const char *r)
{
	char b[32] = ""; int f = open(MODEF, O_WRONLY), n;
	if (f < 0) return -1;
	n = write(f, r, strlen(r)); close(f);
	for (int i = 0; i < 20 && n > 0; i++) {
		usleep(150000);
		f = open(MODEF, O_RDONLY); if (f < 0) return -1;
		n = read(f, b, 31); close(f); if (n > 0) b[n] = 0;
		if (!strncmp(b, r, strlen(r))) return 0;
		n = 1;
	}
	return -1;
}
#define FIX "/sys/module/kxotgfix/parameters/"
static void put(const char *f, const char *v)
{
	int h = open(f, O_WRONLY);
	if (h < 0) return;
	if (write(h, v, strlen(v)) < 0) say("%s: write failed", f);
	close(h);
}
static int get(const char *f, char *b, int n)
{
	int h = open(f, O_RDONLY), r;
	if (h < 0) return -1;
	r = read(h, b, n - 1); close(h);
	if (r < 0) return -1;
	b[r] = 0; b[strcspn(b, "\n")] = 0;
	return r;
}
// USB disks behind the OTG port: announce new ones, withdraw the ones that went away
static struct { char name[16]; int maj, min, seen, age, said, tries; char ven[40]; } dk[8];
static int has_volume(int maj)
{
	char k[24]; int hit = 0; struct dirent *e; DIR *d = opendir("/dev/block/vold");
	if (!d) return 1;
	snprintf(k, sizeof(k), "public:%d,", maj);
	while ((e = readdir(d))) if (!strncmp(e->d_name, k, strlen(k))) hit = 1;
	closedir(d);
	return hit;
}
static void disks(int all_gone)
{
	char f[160], l[300], b[64], v[40], c[96];
	for (int i = 0; i < 8; i++) dk[i].seen = 0;
	DIR *d = all_gone ? NULL : opendir("/sys/block");
	for (struct dirent *e; d && (e = readdir(d));) {
		int i, fr = -1, ma, mi; long n;
		if (strncmp(e->d_name, "sd", 2) || strlen(e->d_name) > 8) continue;
		snprintf(f, sizeof(f), "/sys/block/%s", e->d_name);
		n = readlink(f, l, sizeof(l) - 1); if (n <= 0) continue;
		l[n] = 0; if (!strstr(l, "10b00000.usb/")) continue;
		for (i = 0; i < 8; i++) { if (!strcmp(dk[i].name, e->d_name)) break; if (!dk[i].name[0] && fr < 0) fr = i; }
		if (i < 8) { dk[i].seen = 1; continue; }
		snprintf(f, sizeof(f), "/sys/block/%s/size", e->d_name);
		if (fr < 0 || get(f, b, sizeof(b)) <= 0 || !strcmp(b, "0")) continue;	// card reader without a card
		snprintf(f, sizeof(f), "/sys/block/%s/dev", e->d_name);
		if (get(f, b, sizeof(b)) <= 0 || sscanf(b, "%d:%d", &ma, &mi) != 2) continue;
		snprintf(f, sizeof(f), "/sys/block/%s/device/vendor", e->d_name);
		if (get(f, v, 32) <= 0) strcpy(v, "USB");
		memset(&dk[fr], 0, sizeof(dk[fr])); snprintf(dk[fr].name, 16, "%s", e->d_name); dk[fr].maj = ma; dk[fr].min = mi; dk[fr].seen = 1;
		snprintf(dk[fr].ven, sizeof(dk[fr].ven), "%s", v);
	}
	if (d) closedir(d);
	for (int i = 0; i < 8; i++) if (dk[i].name[0] && dk[i].seen) {	// one pass = 0.5 s
		dk[i].age++;
		if (dk[i].said && dk[i].tries < 3 && dk[i].age >= 14) {
			dk[i].age = 0;
			if (has_volume(dk[i].maj)) { say("disk %s: Android has the volume", dk[i].name); dk[i].tries = 3; continue; }
			say("disk %s: no volume, announcing again", dk[i].name);
			snprintf(c, sizeof(c), "remove %d %d", dk[i].maj, dk[i].min); put(FIX "disk", c); dk[i].said = 0; dk[i].tries++;
		}
		if (!dk[i].said && dk[i].age >= 3 && dk[i].tries < 3) {
			snprintf(c, sizeof(c), "%d:%d", dk[i].maj, dk[i].min); put("/sys/module/kxotgrw/parameters/allow", c);
			snprintf(c, sizeof(c), "add %d %d %s", dk[i].maj, dk[i].min, dk[i].ven); put(FIX "disk", c); say("disk %s: %s", dk[i].name, c);
			dk[i].said = 1; dk[i].age = 0;
		}
	}
	for (int i = 0; i < 8; i++) if (dk[i].name[0] && !dk[i].seen) {
		snprintf(c, sizeof(c), "remove %d %d", dk[i].maj, dk[i].min); if (dk[i].said) put(FIX "disk", c); say("disk %s: %s", dk[i].name, c);
		dk[i].name[0] = 0;
	}
}
static void otg_off(const char *why)
{
	int r = upd(CNFG00, 0x0f, 0);
	usleep(50000);
	r |= upd(CNFG00, 0x0f, saved);
	say("5 V off (%s), charger mode -> 0x%x%s", why, saved, r ? " I2C ERROR" : "");
	say("role device: %s", role("device") ? "FAILED" : "ok");
	disks(1);
	put(FIX "otg", "0");
	otg = 0;
}
static void otg_on(void)
{
	int d = rd(CHG, DET00), m = rd(CHG, CNFG00);
	if (d < 0 || m < 0) { say("charger does not answer"); return; }
	if (((d >> 5) & 3) == 3) { say("adapter seen but the input has power: 5 V stays off"); blocked = 1; return; }
	if (role("host")) { say("role host: FAILED"); role("device"); blocked = 1; return; }
	saved = ((m & 0xf) == 4 || (m & 0xf) == 5) ? (m & 0xf) : 5;
	put(FIX "otg", "1");
	upd(CNFG06, 0x0c, 0x0c);
	if (upd(CNFG02, 0xc0, 0x40) || upd(CNFG00, 0x0f, 0x0a)) { otg = 1; otg_off("I2C error"); blocked = 1; return; }
	otg = 1;
	usleep(100000);
	int sw = -1;
	for (int i = 0; i < 3 && sw != 0x09; i++) { opcode(0x06, 1, 0x09, NULL); opcode(0x05, 0, 0, &sw); }
	say("data lines: switch %02x%s", sw, sw == 0x09 ? "" : " NOT CONNECTED");
	say("OTG on: host, 5 V / 900 mA. was mode 0x%x, now CNFG00 %02x CNFG02 %02x DET00 %02x DET02 %02x", m & 0xf,
	    rd(CHG, CNFG00), rd(CHG, CNFG02), rd(CHG, DET00), rd(CHG, DET02));
}
int main(void)
{
	int last = -1, oc = 0, pk = 0, pin = -1, wait = 0, gone = 0;
	fd = open("/dev/i2c-24", O_RDWR);
	if (fd < 0) { perror("i2c-24"); return 1; }
	signal(SIGTERM, on_sig); signal(SIGINT, on_sig);
	prctl(PR_SET_TIMERSLACK, 100000000UL);
	if (rd(USBC, 1) <= 0) { say("USB-C chip does not answer"); return 1; }
	say("kxotgd: USB-C firmware %02x.%02x", rd(USBC, 1), rd(USBC, 9));
	chip_init();
	while (!stop) {
		int s = rd(USBC, CC_STATUS0), cc;
		if (s >= 0 && (s & 7) != (last & 7)) {		// settle: the state must hold for 150 ms
			poke();
			usleep(150000);
			int s2 = rd(USBC, CC_STATUS0);
			if (s2 < 0 || (s2 & 7) != (s & 7)) continue;
		}
		if (s < 0) { sleep(1); continue; }
		cc = s & 7;
		if (last < 0 || cc != (last & 7)) { say("connection state %d (CC_STATUS0 %02x)", cc, s); blocked = 0; pk = 4; }
		if ((s >> 6) != pin) { pin = s >> 6; say("pin %d (CC_STATUS0 %02x CC1 %02x SYS %02x BC %02x)", pin, s, rd(USBC, 0x0b), rd(USBC, 0x07), rd(USBC, 0x08)); }
		if (pk > 0) { pk--; poke(); }
		last = s;
		if (!otg && cc == 0 && (pin == 1 || pin == 2) && !(rd(USBC, 0x08) & 0x80)) wait++; else wait = 0;
		if (pin == 0 && cc == 0) blocked = 0;
		if (!otg && !blocked && (cc == 2 || wait >= 3)) {
			if (cc != 2) say("adapter waits for 5 V (pin %d, CC_STATUS0 %02x)", pin, s);
			otg_on(); oc = wait = gone = 0;
		} else if (otg) {
			gone = (cc == 2 || (cc == 0 && pin > 0 && pin < 3)) ? 0 : gone + 1;
			if (gone >= 2) { otg_off(cc == 1 ? "port says it is being powered" : "unplugged"); if (cc == 1) blocked = 1; gone = 0; }
		}
		if (otg) {
			disks(0);
			int b = rd(CHG, DET02), m = rd(CHG, CNFG00);
			if (m >= 0 && (m & 0xf) != 0xa) { say("charger mode changed to 0x%x by someone else, set back", m & 0xf); upd(CNFG00, 0x0f, 0x0a); }
			oc = (b >= 0 && (b & 1)) ? oc + 1 : 0;
			if (oc == 1) say("over-current flag (DET02 %02x)", b);
			if (oc >= 4) { otg_off("over-current"); blocked = 1; }
		}
		FILE *f = fopen("/dev/kxotgd.now", "w");
		if (f) { fprintf(f, "%.0f cc=%d otg=%d blocked=%d\n", up(), cc, otg, blocked); fclose(f); }
		usleep(500000);
	}
	if (otg) otg_off("stopped");
	say("bye");
	return 0;
}
