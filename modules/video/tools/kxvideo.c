// SPDX-License-Identifier: GPL-2.0
/*
 * kxvideo: while the video chip plays a film for an app and no finger is on the screen, that app draws at the film's rate.
 *  - chip busy?   interrupts of the MFC block per second (/proc/interrupts)
 *  - which app?   dumpsys media.resource_manager: owner of the c2.exynos.*.decoder, asked only when a film starts and after a touch
 *  - limit        SurfaceFlinger's per-app limit (SurfaceComposerClient::setGameModeFrameRateOverride); the panel stays at 120
 *  - touch        any event of the touchscreen lifts the limit at once; it comes back after hold_ms without a touch
 * Touch events are only used as "there was one": positions are neither looked at nor stored.
 * Off: file DIR/off (checked every 2 s). State: /dev/kxvideo.now. SIGUSR1 acts like a touch (for tests).
 */
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DIR_ "/data/kx617/modules/video-mode/"
static int (*limit)(unsigned, float);
static volatile sig_atomic_t quit, fake;
static int uid, rate, hold_ms = 1500;
static unsigned n_on, n_off;
static double worst;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void on_sig(int s) { if (s == SIGUSR1) fake = 1; else quit = 1; }

static long chip(void)
{
	static int fd = -1;
	static char b[262144];
	long s = 0;
	ssize_t n;

	if (fd < 0 && (fd = open("/proc/interrupts", O_RDONLY | O_CLOEXEC)) < 0) return -1;
	lseek(fd, 0, SEEK_SET);
	size_t l = 0;
	while (l < sizeof(b) - 1 && (n = read(fd, b + l, sizeof(b) - 1 - l)) > 0) l += n;
	b[l] = 0;
	for (char *p = b, *e; p && *p; p = e ? e + 1 : NULL) {
		e = strchr(p, '\n');
		if (e) *e = 0;
		if (!strstr(p, "186d0000") && !strstr(p, "MFC") && !strstr(p, ".mfc")) continue;
		char *q = strchr(p, ':');
		for (int i = 0; q && i < 8; i++) s += strtol(q + 1, &q, 10), q--;
	}
	return s;
}

static int in_front(int pid);

/* owner of the chip decoder; two owners = nobody (leave everything alone) */
static int owner(int *av1)
{
	FILE *f = popen("/system/bin/dumpsys -t 2 media.resource_manager 2>/dev/null", "r");
	char l[512];
	int pid = 0, u = 0, x;

	*av1 = 0;
	if (!f) return 0;
	while (fgets(l, sizeof(l), f)) {
		if (strstr(l, "Events logs")) break;
		if (sscanf(l, " Pid: %d", &x) == 1) pid = x;
		if (strstr(l, "Name: c2.exynos.") && strstr(l, ".decoder")) {
			if (!in_front(pid)) continue;
			char p[40];
			struct stat st;
			snprintf(p, sizeof(p), "/proc/%d", pid);
			if (stat(p, &st) || st.st_uid < 10000 || (u && u != (int)st.st_uid)) { u = -1; break; }
			u = st.st_uid;
			if (strstr(l, ".av1.")) *av1 = 1;
			if (strstr(l, ".vp9.")) *av1 = 2;
		}
	}
	pclose(f);
	return u > 0 ? u : 0;
}

/* only the app in front: Android keeps its processes in the cpuset "top-app" */
static int in_front(int pid)
{
	char p[48], b[64] = "";
	snprintf(p, sizeof(p), "/proc/%d/cpuset", pid);
	int f = open(p, O_RDONLY | O_CLOEXEC);
	if (f < 0) return 0;
	if (read(f, b, sizeof(b) - 1) < 0) b[0] = 0;
	close(f);
	return strstr(b, "top-app") != NULL;
}

/* apps that must never be limited: one uid per line */
static int skipped(int u)
{
	FILE *f = fopen(DIR_ "skip", "r");
	int x, r = 0;
	if (!f) return 0;
	while (fscanf(f, "%d", &x) == 1) r |= x == u;
	fclose(f);
	return r;
}

static void set(int u, int r)
{
	double a = now();
	if (r == rate && u == uid) return;
	if (rate && uid != u) limit(uid, 0);
	limit(u, r);
	a = now() - a;
	if (!r) { n_off++; if (a > worst) worst = a; } else n_on++;
	uid = u; rate = r;
}

static int touch_open(void)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int r = -1;
	while (d && r < 0 && (e = readdir(d))) {
		char p[64], nm[64] = "";
		unsigned long bits[2] = { 0 };
		if (strncmp(e->d_name, "event", 5)) continue;
		snprintf(p, sizeof(p), "/dev/input/%s", e->d_name);
		int f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (f < 0) continue;
		ioctl(f, EVIOCGNAME(sizeof(nm)), nm);
		ioctl(f, EVIOCGBIT(EV_ABS, sizeof(bits)), bits);
		if (bits[ABS_MT_SLOT / 64] >> (ABS_MT_SLOT % 64) & 1 && !strstr(nm, "pen")) r = f; else close(f);
	}
	if (d) closedir(d);
	return r;
}

int main(int c, char **v)
{
	void *l = dlopen("/system/lib64/libgui.so", RTLD_NOW);
	int fd = -1, av1 = 0, u = 0, h[3] = { 0 }, n = 0, off = 0, tick = 0;
	double quiet = 0, next, last = now();
	long a;

	limit = l ? (int (*)(unsigned, float))dlsym(l, "_ZN7android21SurfaceComposerClient28setGameModeFrameRateOverrideEjf") : NULL;
	if (!limit) { printf("no per-app limit in this Android\n"); return 1; }
	if (c > 1) hold_ms = atoi(v[1]);
	struct sigaction sa = { .sa_handler = on_sig };
	sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL); sigaction(SIGUSR1, &sa, NULL);
	a = chip(); next = last + 1000;
	while (!quit) {
		double t = now();
		struct pollfd p = { .fd = fd, .events = POLLIN };
		int r = poll(&p, fd >= 0 ? 1 : 0, t < next ? (int)(next - t) + 1 : 0);

		if (fake || (r > 0 && p.revents)) {
			if (rate) set(uid, 0);			/* first of all: full speed for the finger */
			fake = 0;
			if (r > 0 && p.revents & (POLLERR | POLLHUP | POLLNVAL)) { close(fd); fd = -1; }
			else if (r > 0) { struct input_event ev[64]; while (read(fd, ev, sizeof(ev)) > 0) ; }
			quiet = now() + hold_ms;
			u = 0;					/* the film may have changed: ask again */
			usleep(20000);				/* a swipe sends 120 packets a second, no need to look at each */
		}
		t = now();
		if (t < next) continue;
		long b = chip();
		int per = (int)((b - a) * 1000 / (t - last) + 0.5);

		a = b; last = t; tick++;
		if (tick % 2 == 0) off = !access(DIR_ "off", F_OK);
		h[n++ % 3] = per;
		int m = h[0] < h[1] ? h[0] : h[1], s = h[0] + h[1] + h[2];
		if (h[2] < m) m = h[2];
		if (off || m < 10) {				/* no film */
			if (rate) set(uid, 0);
			u = 0;
			if (fd >= 0 && m < 1) { close(fd); fd = -1; }	/* touches do not wake us while nothing plays */
		} else if (t > quiet) {
			if (fd < 0) { fd = touch_open(); quiet = t + hold_ms; }
			else {
				if (!u || tick % 5 == 0) { u = owner(&av1);	/* every 5 s: the player may change without a touch */ if (u && skipped(u)) u = 0; }
				int f = s / 3, top = h[0] > h[1] ? h[0] : h[1];
				if (h[2] > top) top = h[2];
				/* AV1: up to two reports for each picture, not regular. VP9: some more than pictures (hidden ones). Others: one. 24 and 25 pictures fit 60 better than 30. */
				int want = !u ? 0 : av1 == 1 ? (top <= 70 ? 30 : 60) : av1 == 2 ? (top <= 48 ? 30 : top <= 90 ? 60 : 0) : f >= 27 && f <= 33 ? 30 : f <= 66 ? 60 : 0;
				if (u && (want != rate || u != uid)) set(u, want);
				else if (u && rate && tick % 10 == 0) limit(uid, rate);	/* the screen program may have been restarted */
			}
		}
		FILE *o = fopen("/dev/kxvideo.now", "we");
		if (o) { fprintf(o, "chip=%d/s app=%d codec=%d limit=%d on=%u lifted=%u worst_lift_ms=%.2f off=%d\n", per, u, av1, rate, n_on, n_off, worst, off); fclose(o); }
		next = now() + (m < 1 && !rate ? 2000 : 1000);
	}
	if (rate) limit(uid, 0);
	return 0;
}
