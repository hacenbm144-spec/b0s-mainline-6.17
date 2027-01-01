// SPDX-License-Identifier: GPL-2.0
// kxgyrod v1: keep the gyro zero right while the phone warms up in the hand.
// The sensor hub finds its own zero only when the phone lies still. Between two of those the zero moves with the
// chip temperature (this phone: up/down -1.45 counts per degree, measured 31 Dec 2026). We read the hub's own log
// lines for the zero it uses, and while the gyro is in use move it by the temperature difference.
// Costs nothing while the gyro is off: sleeps in poll() on /dev/kmsg.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <math.h>
#include <errno.h>
#define G "/sys/class/sensors/gyro_sensor/temperature"
#define Z "/sys/module/kxgyro/parameters/zero"
#define K 0.000610865			/* rad/s per count, 35 mdps */
static const double slope[3] = { -1.45, 0.0, -0.10 };	/* counts per degree */
static const char *keep = "/data/kx617/modules/gyro-temp/zero.last";
static int load(double *b, int *t)
{
	FILE *f = fopen(keep, "re"); int ok = f && fscanf(f, "%lf %lf %lf %d", b, b + 1, b + 2, t) == 4;

	if (f) fclose(f);
	if (!ok || fabs(b[0]) > 300 || fabs(b[1]) > 300 || fabs(b[2]) > 300 || *t < 5 || *t > 75) { b[0] = -13.25; b[1] = -6; b[2] = -1.5; *t = 38; return 0; }	/* measured 1 Jan 2027 */
	return 1;
}
static void save(const double *b, int t)
{
	char n[200]; FILE *f; int ok;

	snprintf(n, sizeof n, "%s.new", keep); f = fopen(n, "we");
	if (!f) return;
	ok = fprintf(f, "%.2f %.2f %.2f %d\n", b[0], b[1], b[2], t) > 0 && !fflush(f) && !fsync(fileno(f));
	if (!fclose(f) && ok) rename(n, keep);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_BOOTTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int temp(void)
{
	char b[32]; int f = open(G, O_RDONLY | O_CLOEXEC), n;

	if (f < 0) return -999;
	n = read(f, b, sizeof b - 1); close(f);
	if (n <= 0) return -999;
	b[n] = 0; n = atoi(b);
	return n < -10 || n > 90 || !n ? -999 : n;
}
static int cmp(const void *a, const void *b) { double x = *(double *)a - *(double *)b; return x < 0 ? -1 : x > 0; }
int main(int c, char **v)
{
	int f = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC), add = c > 1 ? atoi(v[1]) : 0;	/* test: pretend warmer */
	char b[2048], *p; double s[3][5], base[3] = { 0 }, cur[3] = { 0 }, t_gyro = 0, t_temp = 0, t_cal = 0; int n = 0, want = 0, have = 0, t0 = 0, tc = 0, sent = 0, i, r;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (f < 0) { perror("kmsg"); return 1; }
	lseek(f, 0, SEEK_END);
	i = load(base, &t0); have = 1;
	printf("%.0f start with %s zero %.1f %.1f %.1f at %d C\n", now(), i ? "the last" : "the built-in", base[0], base[1], base[2], t0);
	for (;;) {
		struct pollfd pf = { f, POLLIN, 0 };

		poll(&pf, 1, -1);
		r = read(f, b, sizeof b - 1);
		if (r < 0) { if (errno == EPIPE || errno == EINTR || errno == EAGAIN) continue; perror("read"); return 1; }
		b[r] = 0;
		if (!strstr(b, "MSG From MCU")) { usleep(20000); continue; }
		if ((p = strstr(b, "Gyro_cal_done"))) {		/* the hub has just set its own zero */
			p = strstr(p, "temperature=");
			tc = p ? atoi(p + 12) : temp();
			if (tc > -10) { want = 1; n = 0; t_cal = now(); }
		}
		p = strstr(b, "Sensor_Gyro-");
		if (p) {
			int a[3]; float q[3];

			if (sscanf(p + 12, "%d,%d,%d,%f,%f,%f", a, a + 1, a + 2, q, q + 1, q + 2) != 6) continue;
			t_gyro = now();
			if (want) {
				s[0][n] = a[0] - q[1] / K; s[1][n] = a[1] + q[0] / K; s[2][n] = a[2] - q[2] / K;
				if (++n == 5) {
					double o = base[0];

					for (i = 0; i < 3; i++) { qsort(s[i], 5, sizeof(double), cmp); base[i] = cur[i] = s[i][2]; }
					if (fabs(base[0]) > 300 || fabs(base[1]) > 300 || fabs(base[2]) > 300) { have = 0; printf("%.0f zero out of range, ignored\n", now()); }
					else {
						if (!have || t0 != tc || fabs(o - base[0]) > 3) printf("%.0f own zero of the hub %.1f %.1f %.1f at %d C (we had sent %d)\n", now(), base[0], base[1], base[2], tc, sent);
						if (!have || t0 != tc || fabs(o - base[0]) > 1) save(base, tc);
						have = 1; t0 = tc; sent = 0;
					}
					want = 0;
				}
			}
			if (have && !want && now() - t_temp > 8 && now() - t_cal > 6) {
				int t = temp(); double x[3];

				t_temp = now();
				if (t < -10) continue;
				t += add;
				if (abs(t - t0) > 30) continue;
				for (i = 0; i < 3; i++) x[i] = base[i] + slope[i] * (t - t0);
				if (fabs(x[0] - cur[0]) >= 1) {
					int z = open(Z, O_WRONLY | O_CLOEXEC); char o[64]; int l = snprintf(o, sizeof o, "%d %d %d", (int)lround(x[0] * 1000), (int)lround(x[1] * 1000), (int)lround(x[2] * 1000));

					if (z < 0 || write(z, o, l) != l) printf("%.0f sending failed: %s\n", now(), strerror(errno));
					else { memcpy(cur, x, sizeof cur); sent++; printf("%.0f %d C, %d since the own zero: new zero %.1f %.1f %.1f\n", now(), t, t - t0, x[0], x[1], x[2]); }
					if (z >= 0) close(z);
				}
			}
		}
	}
}
