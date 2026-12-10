/* pacerprobe.c: windowless emitter-pacer probe for libnv3d_mc.so (any build, unmodified).
 *
 * Purpose: decide on the real emitter, without a window, whether the driver's register writes
 * respect what the emitter firmware does with them, and measure the sync packet rate.
 * The firmware (read from its disassembly) applies a correction to its stored X on EVERY
 * register write, whatever the offset, so the last register write before any sync packet must
 * be the full timing block, which carries X. A timing-block write restarts acquisition without
 * touching the period timer, so its distance to the next sync packet is reported, and only a
 * stalled sync stream (no packet within 1.5 median intervals) fails.
 *
 * Method: the executable exports its own libusb_bulk_transfer(). The dynamic linker resolves
 * the driver's calls to it first (global scope precedes the driver's own dependencies), so
 * every USB transfer passes through a recorder and is then forwarded to the real function.
 * The main thread opens the driver, configures it for DISP_HZ with the Alt sequence and asks
 * for a reacquisition every REACQ_PERIOD_MS, each of which makes the pacer rewrite the timing
 * block. No presenter is attached: the pacer runs on its own display timeline estimate.
 *
 *   per OUT transfer : entry instant, return instant (CLOCK_MONOTONIC ns), endpoint, length,
 *                      return code, first 28 bytes.
 *   timing-block write : endpoint 2, length 28, bytes 01 00 18.
 *   sync packet        : endpoint 1, first byte 0xAA; byte 1 is the eye byte.
 *
 * Output (stdout): sync packet count, median interval, rate and its ratio to DISP_HZ; the
 * timing-block writes and, for each write after the first, the time from its return to the
 * entry of the next sync packet (min / median / max, count within and beyond 1.5 median sync
 * intervals); sync packets whose last preceding register write was not the full timing block;
 * eye continuity: the eye byte of the first sync packet after a write against the one the
 * packets before the write predict (alternating or constant, from the last two); failed
 * transfers; what could not be decided. Last line PASS (exit 0) or FAIL: reason (exit 1).
 *
 * Usage: pacerprobe LIB.so SECONDS [DISP_HZ PHASE_US SHUTTER_US REACQ_PERIOD_MS]
 *        defaults 143.99 5600 1000 400.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { MAX_USB = 1 << 18, USB_KEEP = 28 };

typedef struct {
	int64_t t_call_ns;
	int64_t t_ret_ns;
	int rc;
	int len;
	uint8_t ep;
	uint8_t data[USB_KEEP];
} usb_rec;

static usb_rec *g_usb;
static int g_nusb;
static int g_rec_on;

static int64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int LIBUSB_CALL libusb_bulk_transfer(libusb_device_handle *dev, unsigned char endpoint,
                                     unsigned char *data, int length, int *actual_length,
                                     unsigned int timeout)
{
	static int (*real)(libusb_device_handle *, unsigned char, unsigned char *, int, int *, unsigned int);
	if (!real) {
		real = (int (*)(libusb_device_handle *, unsigned char, unsigned char *, int, int *, unsigned int))
		       dlsym(RTLD_NEXT, "libusb_bulk_transfer");
	}
	int is_out = !(endpoint & LIBUSB_ENDPOINT_IN);
	uint8_t keep[USB_KEEP] = {0};
	if (is_out && data && length > 0) memcpy(keep, data, (size_t)(length < USB_KEEP ? length : USB_KEEP));
	int64_t t0 = mono_ns();
	int rc = real(dev, endpoint, data, length, actual_length, timeout);
	int64_t t1 = mono_ns();
	if (is_out && __atomic_load_n(&g_rec_on, __ATOMIC_ACQUIRE)) {
		int i = __atomic_fetch_add(&g_nusb, 1, __ATOMIC_RELAXED);
		if (i < MAX_USB) {
			g_usb[i].t_call_ns = t0;
			g_usb[i].t_ret_ns = t1;
			g_usb[i].rc = rc;
			g_usb[i].len = length;
			g_usb[i].ep = endpoint;
			memcpy(g_usb[i].data, keep, sizeof keep);
		}
	}
	return rc;
}

/* ---- Driver API, bound by name so any build can be loaded ---- */

typedef struct {
	void *(*open)(const char *);
	int (*has_emitter)(void *);
	int (*configure)(void *, double, int, double, double, double);
	void (*reacquire)(void *);
	int (*set_enabled)(void *, int);
	void (*stats)(void *, double *);
	void (*close)(void *);
} drv_api;

static void *must_sym(void *dl, const char *name)
{
	void *p = dlsym(dl, name);
	if (!p) {
		fprintf(stderr, "pacerprobe: driver lacks symbol %s\n", name);
		exit(2);
	}
	return p;
}

static void bind_driver(void *dl, drv_api *a)
{
	a->open        = (void *(*)(const char *))must_sym(dl, "nv3d_open");
	a->has_emitter = (int (*)(void *))must_sym(dl, "nv3d_has_emitter");
	a->configure   = (int (*)(void *, double, int, double, double, double))must_sym(dl, "nv3d_configure");
	a->reacquire   = (void (*)(void *))must_sym(dl, "nv3d_reacquire");
	a->set_enabled = (int (*)(void *, int))must_sym(dl, "nv3d_set_enabled");
	a->stats       = (void (*)(void *, double *))must_sym(dl, "nv3d_stats");
	a->close       = (void (*)(void *))must_sym(dl, "nv3d_close");
}

static void sleep_until(int64_t t_ns)
{
	struct timespec ts = { (time_t)(t_ns / 1000000000LL), (long)(t_ns % 1000000000LL) };
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0) {
	}
}

static int cmp_i64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return (x > y) - (x < y);
}

static int is_timing(const usb_rec *r)
{
	return (r->ep & 0x7F) == 2 && r->len == 28 && r->data[0] == 0x01 && r->data[1] == 0x00 && r->data[2] == 0x18;
}

static int is_sync(const usb_rec *r)
{
	return (r->ep & 0x7F) == 1 && r->len >= 2 && r->data[0] == 0xAA;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: pacerprobe LIB.so SECONDS [DISP_HZ PHASE_US SHUTTER_US REACQ_PERIOD_MS]\n");
		return 2;
	}
	double secs = atof(argv[2]);
	double disp_hz = argc > 3 ? atof(argv[3]) : 143.99;
	double phase_us = argc > 4 ? atof(argv[4]) : 5600.0;
	double shutter_us = argc > 5 ? atof(argv[5]) : 1000.0;
	double reacq_ms = argc > 6 ? atof(argv[6]) : 400.0;
	if (!(secs > 0.0) || !(disp_hz > 0.0) || !(reacq_ms >= 1.0)) {
		fprintf(stderr, "pacerprobe: SECONDS, DISP_HZ must be > 0 and REACQ_PERIOD_MS >= 1\n");
		return 2;
	}

	g_usb = calloc(MAX_USB, sizeof *g_usb);
	if (!g_usb) {
		fprintf(stderr, "pacerprobe: out of memory\n");
		return 2;
	}
	void *dl = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!dl) {
		fprintf(stderr, "pacerprobe: dlopen %s: %s\n", argv[1], dlerror());
		return 2;
	}
	drv_api api;
	bind_driver(dl, &api);

	__atomic_store_n(&g_rec_on, 1, __ATOMIC_RELEASE);
	void *nv = api.open(NULL);
	if (!nv) {
		fprintf(stderr, "pacerprobe: nv3d_open failed\n");
		return 2;
	}
	if (!api.has_emitter(nv)) {
		api.close(nv);
		printf("cannot decide: no emitter\n");
		return 1;
	}
	api.configure(nv, disp_hz, 2, 0.0, phase_us, shutter_us);

	int64_t t_start = mono_ns();
	int64_t t_end = t_start + (int64_t)(secs * 1e9);
	int64_t step = (int64_t)(reacq_ms * 1e6);
	int max_reacq = (int)(secs * 1000.0 / reacq_ms) + 16;
	int64_t *reacq_t = calloc((size_t)(max_reacq > 1 ? max_reacq : 1), sizeof *reacq_t);
	if (!reacq_t) {
		fprintf(stderr, "pacerprobe: out of memory\n");
		return 2;
	}
	int n_reacq = 0;
	for (int64_t t = t_start + step; t < t_end; t += step) {
		sleep_until(t);
		if (n_reacq < max_reacq) reacq_t[n_reacq] = mono_ns();
		api.reacquire(nv);
		n_reacq++;
	}
	sleep_until(t_end);
	double st[20];
	api.stats(nv, st);
	api.set_enabled(nv, 0);
	sleep_until(mono_ns() + 100000000LL);
	api.close(nv);
	__atomic_store_n(&g_rec_on, 0, __ATOMIC_RELEASE);

	int n = g_nusb < MAX_USB ? g_nusb : MAX_USB;
	int lost = g_nusb - n;
	int n_sync = 0, n_tim = 0, n_fail = 0;
	for (int i = 0; i < n; i++) {
		n_sync += is_sync(&g_usb[i]);
		n_tim += is_timing(&g_usb[i]);
		n_fail += g_usb[i].rc != 0;
	}

	printf("pacerprobe: %s, %.2f s, disp %.3f Hz, phase %.0f us, shutter %.0f us, reacquire every %.0f ms (%d calls)\n",
	       argv[1], secs, disp_hz, phase_us, shutter_us, reacq_ms, n_reacq);
	printf("driver stats at end: disp_pll %.3f Hz, emit %.3f Hz, reacquires %.0f\n", st[5], st[6], st[11]);
	printf("OUT transfers recorded: %d (dropped beyond buffer: %d), failed: %d\n", n, lost, n_fail);

	int64_t *iv = calloc((size_t)(n_sync > 1 ? n_sync : 1), sizeof *iv);
	int64_t *gap = calloc((size_t)(n_tim > 0 ? n_tim : 1), sizeof *gap);
	if (!iv || !gap) {
		fprintf(stderr, "pacerprobe: out of memory\n");
		return 2;
	}
	int n_iv = 0;
	int64_t prev_sync = -1;
	for (int i = 0; i < n; i++) {
		if (!is_sync(&g_usb[i])) continue;
		if (prev_sync >= 0) iv[n_iv++] = g_usb[i].t_call_ns - prev_sync;
		prev_sync = g_usb[i].t_call_ns;
	}
	double sync_hz = 0.0;
	if (n_iv > 0) {
		qsort(iv, (size_t)n_iv, sizeof *iv, cmp_i64);
		double med_us = (double)iv[n_iv / 2] / 1e3;
		sync_hz = 1e6 / med_us;
		printf("sync packets: %d, median interval %.1f us, rate %.3f Hz, every %.2fth refresh of %.3f Hz\n",
		       n_sync, med_us, sync_hz, disp_hz / sync_hz, disp_hz);
	} else {
		printf("sync packets: %d (cannot decide the rate: fewer than 2)\n", n_sync);
	}

	/* For every timing-block write after the first:
	 *   - wake latency from matching reacquire() call to write call (must be <= 1.5 ms)
	 *   - packet A latency from write return to next sync packet (must be <= 1 period + 1.0 ms)
	 *   - packet B spacing A->B (must be 1 period +/- 0.5 ms)
	 *   - grid return spacing B->C (must be >= 2 periods - 0.5 ms when decimated) */
	int n_gap = 0, in_win = 0, out_win = 0, no_next = 0, eye_chg = 0, eye_undecided = 0, seen_tim = 0;
	int n_wake = 0, wake_fail = 0, pkta_fail = 0, pktb_fail = 0, ret_fail = 0;
	int64_t *wake_ns = calloc((size_t)(n_tim > 0 ? n_tim : 1), sizeof *wake_ns);
	int64_t *ab_ns = calloc((size_t)(n_tim > 0 ? n_tim : 1), sizeof *ab_ns);
	int64_t *bc_ns = calloc((size_t)(n_tim > 0 ? n_tim : 1), sizeof *bc_ns);
	int n_ab = 0, n_bc = 0;
	if (!wake_ns || !ab_ns || !bc_ns) {
		fprintf(stderr, "pacerprobe: out of memory\n");
		return 2;
	}
	int last_eye = -1, prev_eye = -1;
	int last_wr = 0, x_stale = 0;
	int64_t disp_p_ns = (int64_t)(1e9 / disp_hz);
	int64_t win_ns = n_iv > 0 ? iv[n_iv / 2] + iv[n_iv / 2] / 2 : 0;
	int64_t pkta_lim_ns = disp_p_ns + 1000000LL;
	int64_t tol_ns = 500000LL;
	int decimated = (n_iv > 0 && (double)iv[n_iv / 2] > 1.5 * (double)disp_p_ns);
	int reacq_idx = 0;
	for (int i = 0; i < n; i++) {
		if (is_sync(&g_usb[i])) {
			prev_eye = last_eye;
			last_eye = g_usb[i].data[1];
			x_stale += last_wr == 2;
			continue;
		}
		if ((g_usb[i].ep & 0x0Fu) == 2u && g_usb[i].len > 0 && (g_usb[i].data[0] & 1u))
			last_wr = is_timing(&g_usb[i]) ? 1 : 2;
		if (!is_timing(&g_usb[i])) continue;
		if (seen_tim++ == 0) continue;
		while (reacq_idx + 1 < n_reacq && reacq_t[reacq_idx + 1] <= g_usb[i].t_call_ns) reacq_idx++;
		if (reacq_idx < n_reacq && reacq_t[reacq_idx] <= g_usb[i].t_call_ns) {
			int64_t w = g_usb[i].t_call_ns - reacq_t[reacq_idx];
			wake_ns[n_wake++] = w;
			if (w > 1500000LL) wake_fail++;
			reacq_idx++;
		}
		int j = i + 1;
		while (j < n && !is_sync(&g_usb[j])) j++;
		if (j >= n) {
			no_next++;
			continue;
		}
		int64_t g = g_usb[j].t_call_ns - g_usb[i].t_ret_ns;
		gap[n_gap++] = g;
		if (win_ns > 0 && g <= win_ns) in_win++; else out_win++;
		if (g > pkta_lim_ns) pkta_fail++;
		if (last_eye < 0 || prev_eye < 0) {
			eye_undecided++;
		} else {
			int expect = (prev_eye != last_eye) ? prev_eye : last_eye;
			eye_chg += g_usb[j].data[1] != expect;
		}
		/* Find packet B and packet C (first steady grid packet after the 2-packet burst) */
		int k = j + 1;
		while (k < n && !is_sync(&g_usb[k])) k++;
		if (k < n) {
			int64_t ab = g_usb[k].t_call_ns - g_usb[j].t_call_ns;
			ab_ns[n_ab++] = ab;
			if (ab < disp_p_ns - tol_ns || ab > disp_p_ns + tol_ns) pktb_fail++;
			int m = k + 1;
			while (m < n && !is_sync(&g_usb[m])) m++;
			if (m < n) {
				int64_t bc = g_usb[m].t_call_ns - g_usb[k].t_call_ns;
				bc_ns[n_bc++] = bc;
				if (decimated && bc < 2 * disp_p_ns - tol_ns) ret_fail++;
			}
		}
	}
	printf("timing-block writes: %d (non-initial %d)\n", n_tim, n_tim > 0 ? n_tim - 1 : 0);
	if (n_wake > 0) {
		qsort(wake_ns, (size_t)n_wake, sizeof *wake_ns, cmp_i64);
		printf("reacquire() to write: min %.1f us, median %.1f us, max %.1f us (limit 1500.0 us, over: %d)\n",
		       (double)wake_ns[0] / 1e3, (double)wake_ns[n_wake / 2] / 1e3, (double)wake_ns[n_wake - 1] / 1e3, wake_fail);
	}
	if (n_gap > 0) {
		qsort(gap, (size_t)n_gap, sizeof *gap, cmp_i64);
		printf("write to pkt A: min %.1f us, median %.1f us, max %.1f us (limit %.1f us, over: %d; within 1.5 sync: %d, beyond: %d)\n",
		       (double)gap[0] / 1e3, (double)gap[n_gap / 2] / 1e3, (double)gap[n_gap - 1] / 1e3,
		       (double)pkta_lim_ns / 1e3, pkta_fail, in_win, out_win);
	}
	if (n_ab > 0) {
		qsort(ab_ns, (size_t)n_ab, sizeof *ab_ns, cmp_i64);
		printf("pkt A to pkt B: min %.1f us, median %.1f us, max %.1f us (target %.1f +/- 500 us, out: %d)\n",
		       (double)ab_ns[0] / 1e3, (double)ab_ns[n_ab / 2] / 1e3, (double)ab_ns[n_ab - 1] / 1e3,
		       (double)disp_p_ns / 1e3, pktb_fail);
	}
	if (n_bc > 0) {
		qsort(bc_ns, (size_t)n_bc, sizeof *bc_ns, cmp_i64);
		printf("pkt B to grid C: min %.1f us, median %.1f us, max %.1f us (min >= %.1f us, under: %d)\n",
		       (double)bc_ns[0] / 1e3, (double)bc_ns[n_bc / 2] / 1e3, (double)bc_ns[n_bc - 1] / 1e3,
		       (double)(2 * disp_p_ns - tol_ns) / 1e3, ret_fail);
	}
	printf("sync packets sent while the last register write was not the full timing block: %d\n", x_stale);
	printf("eye byte of first sync after a write vs the preceding pattern: %d changes, %d undecided\n",
	       eye_chg, eye_undecided);
	if (no_next) printf("cannot decide: %d non-initial writes have no later sync packet in the record\n", no_next);
	if (lost) printf("cannot decide: %d transfers past the record buffer were not kept\n", lost);
	printf("not decided here: the optical result (lens timing against the panel) and anything the presenter does; no window runs\n");

	int nonint = n_tim > 0 ? n_tim - 1 : 0;
	if (nonint < 3) {
		printf("FAIL: only %d non-initial timing-block writes (need >= 3)\n", nonint);
		return 1;
	}
	if (out_win || no_next) {
		printf("FAIL: %d of %d non-initial writes with no sync packet within 1.5 sync intervals, %d without a following sync\n",
		       out_win, nonint, no_next);
		return 1;
	}
	if (wake_fail) {
		printf("FAIL: %d of %d reacquires woke the pacer after > 1.5 ms\n", wake_fail, n_wake);
		return 1;
	}
	if (pkta_fail) {
		printf("FAIL: %d of %d burst packet A arrivals exceeded 1 period + 1.0 ms\n", pkta_fail, n_gap);
		return 1;
	}
	if (pktb_fail) {
		printf("FAIL: %d of %d burst packet B spacings missed 1 period (+/- 0.5 ms)\n", pktb_fail, n_ab);
		return 1;
	}
	if (ret_fail) {
		printf("FAIL: %d of %d grid returns fell under 2 periods after packet B (FX2LP period-adapt risk)\n", ret_fail, n_bc);
		return 1;
	}
	if (x_stale) {
		printf("FAIL: %d sync packets sent after a register write that was not the full timing block (stored X corrected twice)\n",
		       x_stale);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
