/*
 * kxusbd - b0s on mainline 6.17: tells Android what the USB cable does.
 *   /sys/class/udc/10b00000.usb/state  ->  /sys/class/android_usb/android0/{set,port,f_midi/alsa}   (kxusbst.ko)
 * v2: the controller does not notice an unplugged cable (no VBUS signal), its state stays "configured". The USB-C chip
 * does: cc=0 in /dev/kxotgd.now means nothing is plugged in. After that the old state is not believed until it changes
 * once, so a wall charger is not taken for a PC. kxotgd pokes a battery uevent on every change, which wakes us.
 * v3: a PC is plugged in (USB-C chip: BC type 1 or 2) but USB is not configured after 5 s: the gadget is taken off and put
 * on again. v4: up to six times per plug with growing pauses, because two quick tries were not enough once. Off: /data/kx617/modules/usb-options/noreplug
 * Sleeps in poll(): the udc "state" file wakes it (sysfs_notify), a uevent socket reports the controller coming and
 * going (OTG switches it to host) and the charger. Also puts the gadget back on the controller after OTG.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <dirent.h>
#include <sys/socket.h>
#include <linux/netlink.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>

#define A "/sys/class/android_usb/android0/"
#define UDC "10b00000.usb"
#define USTATE "/sys/class/udc/" UDC "/state"
#define G "/config/usb_gadget/g1/"
#define CHG "/sys/class/power_supply/max77705-charger/online"

static double now(void) { struct timespec t; clock_gettime(CLOCK_BOOTTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int rd(const char *p, char *b, int n)
{
	int f = open(p, O_RDONLY | O_CLOEXEC), r;

	b[0] = 0;
	if (f < 0) return -1;
	r = read(f, b, n - 1); close(f);
	if (r < 0) r = 0;
	b[r] = 0; b[strcspn(b, "\n")] = 0;
	return r;
}
static int wr(const char *p, const char *s)
{
	int f = open(p, O_WRONLY | O_CLOEXEC), r;

	if (f < 0) return -1;
	r = write(f, s, strlen(s)); close(f);
	return r < 0 ? -1 : 0;
}
/* what is at the other end: 0 nothing, 1 PC, 2 PC with more current, 3 wall charger, -1 no answer */
static int bc_type(void)
{
	union i2c_smbus_data d; struct i2c_smbus_ioctl_data x = { I2C_SMBUS_READ, 0x08, I2C_SMBUS_BYTE_DATA, &d };
	int f = open("/dev/i2c-24", O_RDWR | O_CLOEXEC), r = -1;

	if (f < 0) return -1;
	if (!ioctl(f, I2C_SLAVE_FORCE, 0x25) && !ioctl(f, I2C_SMBUS, &x)) r = d.byte & 3;
	close(f);
	return r;
}
/* does the gadget have at least one function linked? */
static int linked(void)
{
	DIR *d = opendir(G "configs/b.1"); struct dirent *e; int n = 0;

	if (!d) return 0;
	while ((e = readdir(d))) if (e->d_type == DT_LNK) n++;
	closedir(d);
	return n;
}
static void midi(void)
{
	char l[256], o[32] = "-1 -1"; int c; FILE *f = fopen("/proc/asound/cards", "r");

	if (f) {
		while (fgets(l, sizeof l, f)) if (sscanf(l, " %d [", &c) == 1 && strstr(l, "f_midi")) snprintf(o, sizeof o, "%d 0", c);
		fclose(f);
	}
	wr(A "f_midi/alsa", o);
}

int main(void)
{
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	int s = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT), sz = 1 << 20, u = -1;
	char b[4096], st[64], prev[64] = "", port[16] = "", last[16] = "", v[64];
	double t_add = 0, t_now, t_bad = 0; int tries = 0, bad; int host = 0, cc0 = 0, was0 = 0, stale = 0;

	static const int pause_s[6] = { 5, 5, 10, 20, 40, 60 };

	setvbuf(stdout, NULL, _IOLBF, 0);
	setsockopt(s, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
	if (s < 0 || bind(s, (void *)&a, sizeof a)) { perror("uevent"); return 1; }
	for (;;) {
		struct pollfd p[2] = { { s, POLLIN, 0 }, { -1, POLLPRI | POLLERR, 0 } };
		const char *set, *np; int n, have, online;

		if (u < 0) u = open(USTATE, O_RDONLY | O_CLOEXEC);
		have = 0; st[0] = 0;
		if (u >= 0) {
			lseek(u, 0, SEEK_SET);
			n = read(u, st, sizeof st - 1);
			if (n <= 0) { close(u); u = -1; st[0] = 0; }
			else { st[n] = 0; st[strcspn(st, "\n")] = 0; have = 1; }
		}
		rd(CHG, v, sizeof v); online = v[0] == '1';
		if (!have) set = "DISCONNECTED";
		else if (!strcmp(st, "configured")) set = "CONFIGURED";
		else if (!strcmp(st, "default") || !strcmp(st, "addressed")) set = "CONNECTED";
		else if (!strcmp(st, "suspended")) set = last[0] ? last : "DISCONNECTED";	/* PC asleep: nothing changed */
		else set = "DISCONNECTED";
		rd("/dev/kxotgd.now", v, sizeof v); host = !!strstr(v, "otg=1");
		cc0 = !host && sscanf(v, "%lf", &t_now) == 1 && now() - t_now < 5 && strstr(v, "cc=0");
		if (cc0 && !was0) { stale = 1; printf("%.1f cable out\n", now()); }
		else if (strcmp(st, prev)) stale = 0;
		was0 = cc0;
		if (cc0 || stale) set = "DISCONNECTED";
		if (cc0) online = 0;
		np = host ? "host" : (online || strcmp(set, "DISCONNECTED")) ? "device" : "none";
		if (strcmp(np, port)) { printf("%.1f port %s\n", now(), np); wr(A "port", np); snprintf(port, sizeof port, "%s", np); }
		if (strcmp(st, prev)) { printf("%.1f udc %s\n", now(), have ? st : "gone"); snprintf(prev, sizeof prev, "%s", st); }
		if (strcmp(set, last)) {
			if (!strcmp(set, "CONFIGURED")) midi();
			printf("%.1f %s\n", now(), set);
			if (wr(A "set", set)) perror("set");
			snprintf(last, sizeof last, "%s", set);
		}
		if (t_add && have && now() - t_add > 1.5) {	/* controller came back: gadget still on it? */
			rd(G "UDC", v, sizeof v);
			if (!v[0] && linked()) printf("%.1f gadget put back: %d\n", now(), wr(G "UDC", UDC));
			t_add = 0;
		}
		/* v3: plugged into a PC, but the PC gets no answer */
		if (cc0) tries = 0;
		rd("/dev/kxotgd.now", v, sizeof v);
		bad = have && !host && !t_add && strstr(v, "cc=1") && (stale || (strcmp(st, "configured") && strcmp(st, "suspended")));
		if (!bad) t_bad = 0;
		else if (!t_bad) t_bad = now();
		else if (tries < 6 && now() - t_bad > pause_s[tries]) {
			int t = bc_type();

			t_bad = now();
			rd(G "UDC", v, sizeof v);
			if ((t == 1 || t == 2) && v[0] && linked() && access("/data/kx617/modules/usb-options/noreplug", F_OK)) {
				tries++;
				wr(G "UDC", "\n"); usleep(tries > 2 ? 4000000 : 1500000);
				rd(G "UDC", v, sizeof v);	/* Android may have been faster */
				if (!v[0]) wr(G "UDC", UDC);
				usleep(300000); rd(USTATE, v, sizeof v);
				printf("%.1f PC (type %d) got no answer (udc %s), gadget put on again, try %d: %s\n", now(), t, st, tries, v);
				if (u >= 0) { close(u); u = -1; }
				continue;
			}
		}
		p[1].fd = u;
		poll(p, 2, t_add ? 500 : t_bad && tries < 6 ? 1000 : -1);
		if (p[1].revents) stale = 0;
		if (p[0].revents) {
			int hit = 0;

			while ((n = recv(s, b, sizeof b - 1, 0)) > 0) {
				b[n] = 0;
				if (strstr(b, "/udc/" UDC)) { hit = 1; if (!strncmp(b, "add@", 4)) t_add = now(); if (u >= 0) { close(u); u = -1; } }
			}
			if (hit) usleep(100000);
		}
	}
}
