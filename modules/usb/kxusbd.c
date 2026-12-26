// SPDX-License-Identifier: GPL-2.0
/*
 * kxusbd - b0s on mainline 6.17: tells Android what the USB cable does.
 *   /sys/class/udc/10b00000.usb/state  ->  /sys/class/android_usb/android0/{set,port,f_midi/alsa}   (kxusbst.ko)
 * v2: the controller does not notice an unplugged cable (no VBUS signal), its state stays "configured". The USB-C chip
 * does: cc=0 in /dev/kxotgd.now means nothing is plugged in. After that the old state is not believed until it changes
 * once, so a wall charger is not taken for a PC. kxotgd pokes a battery uevent on every change, which wakes us.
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
	double t_add = 0, t_now; int host = 0, cc0 = 0, was0 = 0, stale = 0;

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
		p[1].fd = u;
		poll(p, 2, t_add ? 500 : -1);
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
