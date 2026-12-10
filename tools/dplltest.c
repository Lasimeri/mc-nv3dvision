/* dplltest.c: deterministic test of the display PLL in libnv3d_mc.so (nv3d_display_hint).
 *
 * Purpose: prove, without a window, a compositor or an emitter, that the PLL keeps the
 * emitter timeline (k_ref, t_ref_us, period) tied to the display instants of the frames,
 * through every way a display timeline can move:
 *
 *   rigid        a crystal-steady panel whose real rate differs from the nominal mode rate
 *   jitter       the same with 40 us of timestamp noise
 *   missed       one missed vblank: every later frame lands one whole period later
 *   stretch      a late flip under variable refresh: every later frame lands 3000 us later,
 *                then a small 300 us one (below the 400 us step threshold) tracked without a step
 *   discarded    a commit the compositor never showed: its successor takes its place
 *   modechange   the panel switches from 119.944 Hz to 143.990 Hz without notice
 *   paced        CPU-paced 96 Hz commits scattered by +/-1.2 ms: no false steps, then one
 *                real 5000 us move
 *   gameload     143.99 Hz mode, true period 6944.60 us, +/-40 us noise, late flips every 150 to
 *                350 frames plus small lateness on 2% of frames: the period written to the
 *                emitter stays within 0.35 us of the truth
 *
 * The invariant checked after each event: predict(k) = t_ref + (k - k_ref) * period matches
 * the true display instant of the frame committed for slot k. Because slots count commits and
 * eyes alternate per commit, that equality is "the emitter opens the eye that is on the panel".
 *
 * The driver is loaded with dlopen and driven through its exported test hooks, so the code
 * under test is the shipped object, not a copy.
 *
 * Usage: dplltest LIB.so        (exit 0 = every check passed)
 */
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	void *(*open)(const char *);
	void (*close)(void *);
	void (*hint)(void *, double, int64_t, double, double);
	void (*state)(void *, double *);
	int (*steps)(void *, double *, int);
	int (*configure)(void *, double, int, double, double, double);
} api;

static api A;
static int g_fail;
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;

static double rnd01(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (double)(g_rng >> 11) * (1.0 / 9007199254740992.0);
}

static double gauss(void)
{
	double s = 0.0;
	for (int i = 0; i < 12; i++) s += rnd01();
	return s - 6.0;
}

static void check(const char *scenario, const char *what, int ok, double got, double limit)
{
	printf("  %-10s %-58s %s (got %.3f, limit %.3f)\n", scenario, what, ok ? "PASS" : "FAIL", got, limit);
	if (!ok) g_fail++;
}

/* Feed one presented frame; return the PLL's prediction error for that frame BEFORE the update. */
static double feed(void *nv, double paced_hz, int64_t k, double t_disp)
{
	double st[8];
	A.state(nv, st);
	double pred_err = (st[7] > 0.5) ? t_disp - (st[1] + ((double)k - st[0]) * st[2]) : 0.0;
	A.hint(nv, paced_hz, k, t_disp, t_disp - 24000.0);
	return pred_err;
}

static double predict(void *nv, int64_t k)
{
	double st[8];
	A.state(nv, st);
	return st[1] + ((double)k - st[0]) * st[2];
}

/* Read the event log newest first into ev[16][4]; returns the event count. */
static int events(void *nv, double ev[16][4])
{
	return A.steps(nv, &ev[0][0], 16);
}

static double steps(void *nv)
{
	double st[8];
	A.state(nv, st);
	return st[3];
}

static const double T0 = 4.4e11;        /* a realistic CLOCK_MONOTONIC magnitude in us */
static const double P_REAL = 1e6 / 119.944;

static void scenario_rigid(double noise_us, const char *name)
{
	void *nv = A.open(NULL);
	double worst_tail = 0.0;
	for (int64_t k = 0; k < 3000; k++) {
		double t = T0 + (double)k * P_REAL + noise_us * gauss();
		double e = fabs(feed(nv, 0.0, k, t));
		if (k >= 2000 && e > worst_tail) worst_tail = e;
	}
	double st[8];
	A.state(nv, st);
	check(name, "no timeline step on a steady panel", steps(nv) == 0.0, steps(nv), 0.0);
	check(name, "prediction error over the last 1000 frames (us)", worst_tail < 4.0 + 6.0 * noise_us, worst_tail, 4.0 + 6.0 * noise_us);
	check(name, "PLL period equals the real period (us)", fabs(st[2] - P_REAL) < 0.05 + 0.02 * noise_us, fabs(st[2] - P_REAL), 0.05 + 0.02 * noise_us);
	check(name, "long-baseline period for the Z trim (us)", fabs(st[4] - P_REAL) < 0.02 + 0.01 * noise_us && st[5] > 240.0, fabs(st[4] - P_REAL), 0.02 + 0.01 * noise_us);
	double ev[16][4];
	int n = events(nv, ev);
	check(name, "event log: exactly one event, a first lock", n == 1 && ev[0][3] == 1.0, (double)n, 1.0);
	A.close(nv);
}

/* Every frame from `at` on lands `shift_us` later. Returns frames until the PLL predicts within 60 us. */
static void scenario_shift(double shift_us, int want_steps, const char *name, const char *label)
{
	void *nv = A.open(NULL);
	int64_t at = 1000;
	int recovered_after = -1;
	double st[8];
	for (int64_t k = 0; k < 2200; k++) {
		double t = T0 + (double)k * P_REAL + (k >= at ? shift_us : 0.0);
		double e = fabs(feed(nv, 0.0, k, t));
		if (k == at - 1) A.state(nv, st);
		if (k >= at && recovered_after < 0 && e < 60.0) recovered_after = (int)(k - at);
	}
	double final_err = fabs(predict(nv, 2500) - (T0 + 2500.0 * P_REAL + shift_us));
	char what[96];
	snprintf(what, sizeof what, "%s: confirmed steps", label);
	check(name, what, steps(nv) == (double)want_steps, steps(nv), (double)want_steps);
	snprintf(what, sizeof what, "%s: frames until the prediction is within 60 us", label);
	int limit = want_steps ? 1 : 140;
	check(name, what, recovered_after >= 0 && recovered_after <= limit, (double)recovered_after, (double)limit);
	snprintf(what, sizeof what, "%s: slot 2500 predicted at its true instant (us)", label);
	check(name, what, final_err < 8.0, final_err, 8.0);
	double ev[16][4];
	int n = events(nv, ev);
	if (want_steps) {
		double dev = n > 0 ? fabs(ev[0][2] - shift_us) : 1e9;
		snprintf(what, sizeof what, "%s: newest event a confirmed step of the shift (us)", label);
		check(name, what, n > 0 && ev[0][3] == 4.0 && dev < 60.0, dev, 60.0);
	} else {
		snprintf(what, sizeof what, "%s: event log holds only the first lock", label);
		check(name, what, n == 1 && ev[0][3] == 1.0, (double)n, 1.0);
	}
	A.close(nv);
}

static void scenario_discarded(void)
{
	void *nv = A.open(NULL);
	/* Commit 1000 is never shown: commit 1001 appears one period after commit 999, and every
	 * later commit one period earlier than its count says. */
	for (int64_t k = 0; k < 2200; k++) {
		if (k == 1000) continue;
		double t = T0 + (double)(k > 1000 ? k - 1 : k) * P_REAL;
		feed(nv, 0.0, k, t);
	}
	double final_err = fabs(predict(nv, 2500) - (T0 + 2499.0 * P_REAL));
	check("discarded", "one confirmed step", steps(nv) == 1.0, steps(nv), 1.0);
	check("discarded", "slot 2500 predicted where its frame really lands (us)", final_err < 8.0, final_err, 8.0);
	double ev[16][4];
	int n = events(nv, ev);
	double dev = n > 0 ? fabs(ev[0][2] + P_REAL) : 1e9;
	check("discarded", "newest event a confirmed step of minus one period (us)", n > 0 && ev[0][3] == 4.0 && dev < 60.0, dev, 60.0);
	A.close(nv);
}

static void scenario_modechange(void)
{
	void *nv = A.open(NULL);
	double p2 = 1e6 / 143.990;
	double t = T0;
	int adopted_after = -1;
	static double period_before[3000];
	for (int64_t k = 0; k < 3000; k++) {
		t += (k < 1000) ? P_REAL : p2;
		double sb[8];
		A.state(nv, sb);
		period_before[k] = sb[2];
		feed(nv, 0.0, k, t);
		if (k >= 1000 && adopted_after < 0) {
			double st[8];
			A.state(nv, st);
			if (fabs(st[2] - p2) < 0.01 * p2) adopted_after = (int)(k - 1000);
		}
	}
	double st[8];
	A.state(nv, st);
	double final_err = fabs(predict(nv, 3100) - (t + 101.0 * p2));
	check("modechange", "frames until the new period is adopted", adopted_after >= 35 && adopted_after <= 40, (double)adopted_after, 40.0);
	check("modechange", "PLL period equals the new period (us)", fabs(st[2] - p2) < 0.05, fabs(st[2] - p2), 0.05);
	check("modechange", "slot 3100 predicted at its true instant (us)", final_err < 8.0, final_err, 8.0);
	double ev[16][4];
	int n = events(nv, ev);
	double best = 1e9;
	for (int i = 0; i < n; i++) {
		int64_t s = (int64_t)ev[i][1];
		if (ev[i][3] == 3.0 && s >= 0 && s < 3000) {
			double dev = fabs(ev[i][2] - (p2 - period_before[s]));
			if (dev < best) best = dev;
		}
	}
	check("modechange", "rate event: new minus pre-adoption PLL period (us)", best < 1.0, best, 1.0);
	A.close(nv);
}

static void scenario_paced(void)
{
	void *nv = A.open(NULL);
	double p = 1e6 / 96.0;
	for (int64_t k = 0; k < 2000; k++) {
		double t = T0 + (double)k * p + 2400.0 * (rnd01() - 0.5);
		feed(nv, 96.0, k, t);
	}
	double before = steps(nv);
	check("paced", "no false step under +/-1.2 ms display scatter", before == 0.0, before, 0.0);
	for (int64_t k = 2000; k < 2400; k++) {
		double t = T0 + (double)k * p + 5000.0 + 2400.0 * (rnd01() - 0.5);
		feed(nv, 96.0, k, t);
	}
	double final_err = fabs(predict(nv, 2500) - (T0 + 2500.0 * p + 5000.0));
	check("paced", "a real 5000 us move is followed (us)", final_err < 450.0, final_err, 450.0);
	A.close(nv);
}

static int cmp_dbl(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

/* Game load at the native rate under variable refresh: one frame per compositor cycle, a late
 * flip every 150 to 350 frames (200 to 5000 us) and on 2% of frames an extra 50 to 150 us, each
 * shifting every later frame. The period the emitter's Z is written from must stay the panel's
 * true period through all of it. */
static void scenario_gameload(void)
{
	void *nv = A.open(NULL);
	A.configure(nv, 143.99, 2, 0.0, 5600.0, 1000.0);
	const double p = 6944.60;
	enum { N = 30000, SETTLE = 3000 };
	static double perr[N];
	int np = 0, injected = 0;
	int64_t next_late = 150 + (int64_t)(201.0 * rnd01());
	int64_t last_shift = -1000;
	double shift = 0.0, worst_crys = 0.0, worst_pll = 0.0;
	for (int64_t k = 0; k < N; k++) {
		int late = 0;
		if (k == next_late) {
			double d = 200.0 + 4800.0 * rnd01();
			shift += d;
			if (d >= 550.0) injected++;
			next_late = k + 150 + (int64_t)(201.0 * rnd01());
			late = 1;
		}
		if (rnd01() < 0.02) {
			shift += 50.0 + 100.0 * rnd01();
			late = 1;
		}
		if (late) last_shift = k;
		double e = fabs(feed(nv, 0.0, k, T0 + (double)k * p + shift + 40.0 * gauss()));
		double st[8];
		A.state(nv, st);
		if (k >= SETTLE) {
			if (fabs(st[4] - p) > worst_crys) worst_crys = fabs(st[4] - p);
			if (fabs(st[2] - p) > worst_pll) worst_pll = fabs(st[2] - p);
		}
		if (k - last_shift > 40) perr[np++] = e;
	}
	qsort(perr, (size_t)np, sizeof perr[0], cmp_dbl);
	double p95 = np > 0 ? perr[(size_t)(0.95 * (double)(np - 1))] : 1e9;
	double n_steps = steps(nv);
	check("gameload", "published (crystal) period after frame 3000, worst (us)", worst_crys < 0.35, worst_crys, 0.35);
	check("gameload", "PLL period after frame 3000, worst (us)", worst_pll < 0.35, worst_pll, 0.35);
	char what[96];
	snprintf(what, sizeof what, "confirmed steps vs %d injected shifts >= 550 us", injected);
	check("gameload", what, fabs(n_steps - (double)injected) <= 0.10 * (double)injected, n_steps, (double)injected);
	snprintf(what, sizeof what, "prediction error p95, %d frames clear of shifts (us)", np);
	check("gameload", what, p95 < 120.0, p95, 120.0);
	A.close(nv);
}

/* False-rate rejection: reproduces the v4.7.1 loading-stall failure where ~15 to 25 slow or
 * slightly stretched intervals (~7160..7260 us on a 6944.60 us mode) previously hijacked the
 * rate follower. With 36 consistent intervals within 200 us required, ZERO rate adoptions
 * must fire and the published period must stay pinned to 6944.60 us. */
static void scenario_falserate(void)
{
	void *nv = A.open(NULL);
	A.configure(nv, 143.99, 2, 0.0, 5600.0, 1000.0);
	const double p = 6944.60;
	double t_base = T0;
	for (int64_t k = 0; k < 2000; k++) {
		double dt = p;
		if (k >= 1000 && k < 1024) {
			/* 24 consecutive stretched loading intervals (+255 us, < 36 threshold) */
			dt = 7200.0;
		} else if (k >= 1200 && k < 1260) {
			/* 60 erratic intervals bouncing +/-350 us around 7250 us (> 200 us band) */
			dt = 7250.0 + ((k & 1) ? 350.0 : -350.0);
		}
		t_base += dt;
		feed(nv, 0.0, k, t_base + 40.0 * gauss());
	}
	double ev[16][4];
	int n = events(nv, ev);
	int rate_adopts = 0;
	for (int i = 0; i < n; i++) {
		if (ev[i][3] == 3.0) rate_adopts++;
	}
	double st[8];
	A.state(nv, st);
	check("falserate", "zero false rate adoptions during loading bursts", rate_adopts == 0, (double)rate_adopts, 0.0);
	check("falserate", "PLL period remains pinned to true 6944.60 us (us)", fabs(st[2] - p) < 0.35, fabs(st[2] - p), 0.35);
	A.close(nv);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s LIB.so\n", argv[0]);
		return 2;
	}
	setenv("NV3D_NO_USB", "1", 1);
	void *dl = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!dl) {
		fprintf(stderr, "dplltest: dlopen %s: %s\n", argv[1], dlerror());
		return 2;
	}
	A.open = (void *(*)(const char *))dlsym(dl, "nv3d_open");
	A.close = (void (*)(void *))dlsym(dl, "nv3d_close");
	A.hint = (void (*)(void *, double, int64_t, double, double))dlsym(dl, "nv3d_test_display_hint");
	A.state = (void (*)(void *, double *))dlsym(dl, "nv3d_test_pll_state");
	if (!A.open || !A.close || !A.hint || !A.state) {
		fprintf(stderr, "dplltest: %s lacks the test hooks (nv3d_test_display_hint, nv3d_test_pll_state)\n", argv[1]);
		return 2;
	}
	A.steps = (int (*)(void *, double *, int))dlsym(dl, "nv3d_display_steps");
	A.configure = (int (*)(void *, double, int, double, double, double))dlsym(dl, "nv3d_configure");
	if (!A.steps || !A.configure) {
		fprintf(stderr, "dplltest: %s lacks nv3d_display_steps or nv3d_configure\n", argv[1]);
		return 2;
	}
	printf("== dplltest %s (real period %.4f us against a nominal 120 Hz)\n", argv[1], P_REAL);
	scenario_rigid(0.0, "rigid");
	scenario_rigid(40.0, "jitter");
	scenario_shift(P_REAL, 1, "missed", "missed vblank");
	scenario_shift(3000.0, 1, "stretch", "3000 us late flip");
	scenario_shift(300.0, 0, "stretch", "300 us late flip");
	scenario_discarded();
	scenario_modechange();
	scenario_falserate();
	scenario_paced();
	scenario_gameload();
	printf("== %s: %d failed check%s\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
	return g_fail ? 1 : 0;
}
