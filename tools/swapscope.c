/* swapscope.c: analyzer for swapprobe traces (PREFIX.frames.tsv, PREFIX.usb.tsv, PREFIX.meta.txt).
 *
 * Five independent verdicts, each printed with what it could not decide:
 *
 *   A. COMMIT (measured, client clock): the instants the presenter entered eglSwapBuffers
 *      against an ideal clock of period p = 1e6 / hz.
 *        slide  = sum of (interval - round(interval / p) * p): how far the frame timeline
 *                 moved against any fixed-period clock.
 *        parity = frames whose time slot eye disagrees with the parity of the elapsed time
 *                 in periods, anchored at the first settled frame.
 *
 *   B. USB (measured): 0xAA sync packets, timing-block writes (each one resets the firmware
 *      to unclamped acquisition), packet timeline slide, transfer latency.
 *
 *   C. SHUTTER vs COMMIT (MODEL, not measured): the FX2 firmware as documented by the
 *      nv3d-vision-restoration disassembly notes (EMITTER.md): Timer 2 free-runs at Z and
 *      toggles the eye at every boundary; a 0xAA packet moves the boundary toward
 *      (arrival + bound) without limit during the first 64 packets after a timing write and
 *      by at most 64 ticks of 12 MHz (5.333 us) afterwards; the commanded eye is applied
 *      during those 64 packets and otherwise only after 20 consecutive mismatches. No
 *      period adaptation is modelled (packets arrive every second period).
 *
 *   D. DISPLAY (measured by the compositor, wp_presentation): the instant each commit
 *      reached the panel. Decides whether the panel follows the client period (variable
 *      refresh) or its fixed mode period, how long each eye's frames stayed on screen
 *      (the imbalance a bare eye sees as one column set brighter than the other), and,
 *      with the model of C, whether the shutter window of each displayed frame sits at a
 *      constant offset from the moment that frame was shown.
 *
 *   E. EVENTS (measured): every frame from the third on (the interval into frame 2 spans
 *      presenter start-up) whose display interval exceeds
 *      1.5 x the median or whose swap duration or commit interval exceeds 1.5 x p (a hitch),
 *      each timing-block write classed reactive (a hitch within the 150 ms before it) or
 *      unprompted, and 0xAA gaps above 1.5 x their median interval.
 *
 * Usage: swapscope PREFIX [SETTLE_S]      (SETTLE_S default 1.5: startup and VRR probe)
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	double t_call;
	double t_ret;
	double pres;
	double refresh_us;
	unsigned flags;
	int status;
	int seq;
	int img;
} frame;

typedef struct {
	double t_call;
	double t_ret;
	int ep;
	int len;
	int rc;
	int nbytes;
	uint8_t b[32];
} usbrec;

typedef struct {
	double t;
	int eye;
} openev;

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

static double pct(double *sorted, int n, double q)
{
	if (n <= 0) return 0.0;
	double pos = q * (double)(n - 1);
	int i = (int)pos;
	if (i >= n - 1) return sorted[n - 1];
	return sorted[i] + (pos - (double)i) * (sorted[i + 1] - sorted[i]);
}

static double wrap_half(double v, double mod)
{
	double r = fmod(v, mod);
	if (r > 0.5 * mod) r -= mod;
	if (r <= -0.5 * mod) r += mod;
	return r;
}

static double band_corr_us(double emit_hz)
{
	double p = 1e6 / emit_hz;
	return p > 9523.75 ? 91.0 : (p > 8695.6 ? 66.0 : 53.5);
}

static double timer_us(const uint8_t *p, double mhz)
{
	uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
	return (1.0 - (double)(int32_t)v) / mhz;
}

static double meta_num(const char *prefix, const char *key, double dflt, int *found)
{
	char path[1024], line[1024];
	snprintf(path, sizeof path, "%s.meta.txt", prefix);
	FILE *f = fopen(path, "r");
	size_t kl = strlen(key);
	double v = dflt;
	if (found) *found = 0;
	if (!f) return v;
	while (fgets(line, sizeof line, f)) {
		if (strncmp(line, key, kl) == 0 && line[kl] == '=') {
			v = atof(line + kl + 1);
			if (found) *found = 1;
			break;
		}
	}
	fclose(f);
	return v;
}

static int count_lines(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	int n = 0, c;
	while ((c = fgetc(f)) != EOF) n += (c == '\n');
	fclose(f);
	return n;
}

/* Slide of a timeline against an ideal clock of period p: net, extremes, late count. */
typedef struct {
	double net, lo, hi;
	int late300, offgrid, gaps;
} slide_acc;

static void slide_step(slide_acc *s, double d, double p)
{
	double slots = floor(d / p + 0.5);
	if (slots < 1.0) slots = 1.0;
	double w = d - slots * p;
	s->net += w;
	if (s->net < s->lo) s->lo = s->net;
	if (s->net > s->hi) s->hi = s->net;
	if (slots >= 2.0) s->gaps++;
	if (fabs(w) > 300.0) s->offgrid++;
	if (w > 300.0) s->late300++;
}

static int is_timing_write(const usbrec *u)
{
	return u->rc == 0 && u->ep == 2 && u->len == 28 && u->b[0] == 0x01 && u->b[1] == 0x00 && u->b[2] == 0x18;
}

static void fmt_ms(char *buf, size_t sz, int ok, double us)
{
	if (ok) snprintf(buf, sz, "%.3f", us * 1e-3);
	else snprintf(buf, sz, "none");
}

typedef struct {
	int hitches, reactive, unprompted;
} event_counts;

/* E. Hitches over every frame from the third on (the interval into frame 2 spans presenter start-up),
 * timing-block writes and 0xAA gaps against them. */
static event_counts section_events(const frame *fr, int nf, const usbrec *us, int nu, double p, double t_settle)
{
	event_counts ec = {0, 0, 0};
	printf("-- E. EVENTS (measured; frames 3 on: the interval into frame 2 spans presenter start-up; '*' = before settle; times in s since the first frame's eglSwapBuffers call)\n");

	double *buf = calloc((size_t)(nf > nu ? nf : nu) + 1, sizeof *buf);
	double *dint = calloc((size_t)nf, sizeof *dint);
	int *tw = calloc((size_t)nu + 1, sizeof *tw);
	int *hit = calloc((size_t)nf, sizeof *hit);
	int nd = 0, prev_p = -1, ntw = 0, nh = 0;
	for (int i = 0; i < nf; i++) {
		dint[i] = -1.0;
		if (fr[i].status != 1) continue;
		if (prev_p >= 0 && fr[i].pres > fr[prev_p].pres) buf[nd++] = dint[i] = fr[i].pres - fr[prev_p].pres;
		prev_p = i;
	}
	qsort(buf, (size_t)nd, sizeof *buf, cmp_double);
	double dmed = pct(buf, nd, 0.50);
	if (nd == 0) printf("display interval: cannot decide (no two presented frames); hitches judged on commit and swap only\n");
	else printf("display interval median %.1f us (%d intervals) | hitch: display > %.1f us, swap or commit interval > %.1f us\n",
	            dmed, nd, 1.5 * dmed, 1.5 * p);
	for (int i = 0; i < nu; i++)
		if (is_timing_write(&us[i])) tw[ntw++] = i;

	for (int i = 2; i < nf; i++) {
		double ci = fr[i].t_call - fr[i - 1].t_call, sd = fr[i].t_ret - fr[i].t_call;
		if (ci > 1.5 * p || sd > 1.5 * p || (nd > 0 && dint[i] > 1.5 * dmed)) hit[nh++] = i;
	}
	printf("%-1s %9s %6s %9s %9s %9s %9s %10s %10s\n", "", "t_s", "frame", "commit_ms", "swap_ms", "disp_ms",
	       "lat_ms", "tim_before", "tim_after");
	int k = 0;
	for (int h = 0; h < nh && h < 40; h++) {
		int i = hit[h];
		double t = fr[i].t_call;
		while (k < ntw && us[tw[k]].t_call <= t) k++;
		char cd[24], cl[24], cb[24], ca[24];
		fmt_ms(cd, sizeof cd, dint[i] >= 0.0, dint[i]);
		fmt_ms(cl, sizeof cl, fr[i].status == 1, fr[i].pres - t);
		fmt_ms(cb, sizeof cb, k > 0, k > 0 ? t - us[tw[k - 1]].t_call : 0.0);
		fmt_ms(ca, sizeof ca, k < ntw, k < ntw ? us[tw[k]].t_call - t : 0.0);
		printf("%-1s %9.3f %6d %9.3f %9.3f %9s %9s %10s %10s\n", t < t_settle ? "*" : "", t * 1e-6, i + 1,
		       (t - fr[i - 1].t_call) * 1e-3, (fr[i].t_ret - t) * 1e-3, cd, cl, cb, ca);
	}
	if (nh > 40) printf("(%d further hitches not printed)\n", nh - 40);
	if (nh == 0) printf("no hitches\n");

	if (ntw == 0) printf("no timing-block writes\n");
	for (int w = 0, h = 0; w < ntw; w++) {
		double t = us[tw[w]].t_call;
		while (h < nh && fr[hit[h]].t_call <= t) h++;
		int react = h > 0 && t - fr[hit[h - 1]].t_call <= 150000.0;
		if (react) {
			ec.reactive++;
			printf("timing-block write at %+.3f s: reactive, %.3f ms after the hitch at frame %d\n",
			       t * 1e-6, (t - fr[hit[h - 1]].t_call) * 1e-3, hit[h - 1] + 1);
		} else {
			ec.unprompted++;
			if (h > 0) printf("timing-block write at %+.3f s: unprompted, last hitch %.3f ms before\n",
			                  t * 1e-6, (t - fr[hit[h - 1]].t_call) * 1e-3);
			else printf("timing-block write at %+.3f s: unprompted, no hitch before it\n", t * 1e-6);
		}
	}

	int na = 0, ng = 0, shown = 0;
	double prev_a = 0.0;
	for (int i = 0; i < nu; i++) {
		if (us[i].rc != 0 || us[i].ep != 1 || us[i].nbytes < 1 || us[i].b[0] != 0xAA) continue;
		if (na > 0) buf[ng++] = us[i].t_call - prev_a;
		prev_a = us[i].t_call;
		na++;
	}
	if (ng == 0) {
		printf("sync gaps: cannot decide (fewer than two 0xAA packets)\n");
	} else {
		double *srt = calloc((size_t)ng, sizeof *srt);
		memcpy(srt, buf, (size_t)ng * sizeof *buf);
		qsort(srt, (size_t)ng, sizeof *srt, cmp_double);
		double gmed = pct(srt, ng, 0.50);
		int ngap = 0, a = 0;
		for (int i = 0; i < nu; i++) {
			if (us[i].rc != 0 || us[i].ep != 1 || us[i].nbytes < 1 || us[i].b[0] != 0xAA) continue;
			if (a > 0 && buf[a - 1] > 1.5 * gmed) {
				ngap++;
				if (shown < 20) {
					printf("sync gap at %+.3f s: %.3f ms\n", us[i].t_call * 1e-6, buf[a - 1] * 1e-3);
					shown++;
				}
			}
			a++;
		}
		printf("sync gaps > 1.5 x median %.1f us: %d%s\n", gmed, ngap, ngap > shown ? " (only the first 20 printed)" : "");
		free(srt);
	}

	int after = 0;
	for (int h = 0; h < nh; h++) after += fr[hit[h]].t_call >= t_settle;
	ec.hitches = nh;
	if (nh) printf("summary: hitches %d (after settle %d), first %.3f s, last %.3f s", nh, after,
	               fr[hit[0]].t_call * 1e-6, fr[hit[nh - 1]].t_call * 1e-6);
	else printf("summary: hitches 0 (after settle 0)");
	printf(" | timing-block writes %d: reactive %d, unprompted %d\n", ntw, ec.reactive, ec.unprompted);
	free(buf);
	free(dint);
	free(tw);
	free(hit);
	return ec;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s PREFIX [SETTLE_S]\n", argv[0]);
		return 2;
	}
	const char *prefix = argv[1];
	double settle_s = argc > 2 ? atof(argv[2]) : 1.5;
	int have_hz = 0, have_ph = 0;
	double hz = meta_num(prefix, "hz", 96.0, &have_hz);
	double phase_us = meta_num(prefix, "phase_us", 14250.0, &have_ph);
	double meta_frames = meta_num(prefix, "frames", -1.0, NULL);
	double meta_usb = meta_num(prefix, "usb_out", -1.0, NULL);
	double busy = meta_num(prefix, "busy_pct", -1.0, NULL);
	double pres_clock = meta_num(prefix, "pres_clock_id", -1.0, NULL);
	double pix_checked = meta_num(prefix, "pixel_checked", 0.0, NULL);
	double pix_disagree = meta_num(prefix, "pixel_disagree", 0.0, NULL);
	double p = 1e6 / hz;
	char path[1024];

	/* ---- Load frames ---- */
	snprintf(path, sizeof path, "%s.frames.tsv", prefix);
	int nf_lines = count_lines(path);
	if (nf_lines < 0) { perror(path); return 2; }
	frame *fr = calloc((size_t)nf_lines + 1, sizeof *fr);
	FILE *f = fopen(path, "r");
	int nf = 0, bad_frames = 0;
	long long a_ns, b_ns, pr_ns;
	int seq, img, status, pix;
	unsigned refresh_ns, flags;
	int64_t base_ns = 0;
	char line[4096];
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "%lld\t%lld\t%d\t%d\t%d\t%lld\t%u\t%u\t%d", &a_ns, &b_ns, &seq, &img,
		           &status, &pr_ns, &refresh_ns, &flags, &pix) != 9) { bad_frames++; continue; }
		if (nf == 0) base_ns = (int64_t)a_ns;
		fr[nf].t_call = (double)((int64_t)a_ns - base_ns) * 1e-3;
		fr[nf].t_ret = (double)((int64_t)b_ns - base_ns) * 1e-3;
		fr[nf].pres = (double)((int64_t)pr_ns - base_ns) * 1e-3;
		fr[nf].refresh_us = (double)refresh_ns * 1e-3;
		fr[nf].flags = flags;
		fr[nf].status = status;
		fr[nf].seq = seq;
		fr[nf].img = img;
		nf++;
	}
	fclose(f);

	/* ---- Load USB ---- */
	snprintf(path, sizeof path, "%s.usb.tsv", prefix);
	int nu_lines = count_lines(path);
	if (nu_lines < 0) { perror(path); return 2; }
	usbrec *us = calloc((size_t)nu_lines + 1, sizeof *us);
	f = fopen(path, "r");
	int nu = 0, bad_usb = 0;
	while (fgets(line, sizeof line, f)) {
		int ep, len, rc;
		char hex[128] = "";
		int got = sscanf(line, "%lld\t%lld\t%d\t%d\t%d\t%120s", &a_ns, &b_ns, &ep, &len, &rc, hex);
		if (got < 5) { bad_usb++; continue; }
		us[nu].t_call = (double)((int64_t)a_ns - base_ns) * 1e-3;
		us[nu].t_ret = (double)((int64_t)b_ns - base_ns) * 1e-3;
		us[nu].ep = ep;
		us[nu].len = len;
		us[nu].rc = rc;
		int nb = (int)strlen(hex) / 2;
		if (nb > 32) nb = 32;
		for (int i = 0; i < nb; i++) {
			unsigned v = 0;
			sscanf(hex + 2 * i, "%2x", &v);
			us[nu].b[i] = (uint8_t)v;
		}
		us[nu].nbytes = nb;
		nu++;
	}
	fclose(f);

	printf("== swapscope %s\n", prefix);
	printf("input: hz=%.4f%s p=%.3f us, phase=%.1f us%s, busy=%.0f%%, settle=%.2f s\n",
	       hz, have_hz ? "" : " (DEFAULT: meta lacks hz)", p, phase_us,
	       have_ph ? "" : " (DEFAULT: meta lacks phase)", busy, settle_s);
	printf("check: frames parsed %d (meta %d, unparsable %d) | usb parsed %d (meta %d, unparsable %d)%s"
	       " | eye capture vs pixel control: %.0f disagree of %.0f\n",
	       nf, (int)meta_frames, bad_frames, nu, (int)meta_usb, bad_usb,
	       (nf == (int)meta_frames && nu == (int)meta_usb && !bad_frames && !bad_usb) ? " OK" : " MISMATCH",
	       pix_disagree, pix_checked);
	if (nf < 8) {
		printf("cannot decide: fewer than 8 frames\n");
		return 1;
	}

	/* ---- A. Commit timeline ---- */
	double t_settle = fr[0].t_call + settle_s * 1e6;
	int i0 = 0;
	while (i0 < nf && fr[i0].t_call < t_settle) i0++;
	int n = nf - i0;
	if (n < 8) {
		printf("cannot decide: fewer than 8 frames after settle\n");
		return 1;
	}
	double *iv = calloc((size_t)n, sizeof *iv);
	double *sw = calloc((size_t)n, sizeof *sw);
	slide_acc sa;
	memset(&sa, 0, sizeof sa);
	int repeats = 0, img_mismatch = 0, undecided = 0, nonmono = 0, niv = 0;
	double sum_iv = 0.0, sum_iv2 = 0.0, cs = 0.0, sn = 0.0;
	double base_us_mod = (double)(base_ns % 1000000000000LL) * 1e-3;
	for (int i = i0; i < nf; i++) {
		sw[i - i0] = fr[i].t_ret - fr[i].t_call;
		if (fr[i].seq < 0 || fr[i].img < 0) undecided++;
		else if (fr[i].seq != fr[i].img) img_mismatch++;
		double ang = 2.0 * M_PI * fmod(fr[i].t_call + base_us_mod, p) / p;
		cs += cos(ang);
		sn += sin(ang);
		if (i == i0) continue;
		double d = fr[i].t_call - fr[i - 1].t_call;
		if (d <= 0.0) nonmono++;
		iv[niv++] = d;
		sum_iv += d;
		sum_iv2 += d * d;
		slide_step(&sa, d, p);
		if (fr[i].seq >= 0 && fr[i].seq == fr[i - 1].seq) repeats++;
	}
	double span_s = (fr[nf - 1].t_call - fr[i0].t_call) * 1e-6;
	double mean_iv = sum_iv / niv;
	double sd_iv = sqrt(fmax(0.0, sum_iv2 / niv - mean_iv * mean_iv));
	qsort(iv, (size_t)niv, sizeof *iv, cmp_double);
	qsort(sw, (size_t)n, sizeof *sw, cmp_double);
	double R = sqrt(cs * cs + sn * sn) / (double)n;
	double circ_sd = (R > 1e-12 && R < 1.0) ? p / (2.0 * M_PI) * sqrt(-2.0 * log(R)) : 0.0;
	double circ_mean = fmod(atan2(sn, cs) / (2.0 * M_PI) * p + p, p);

	int par_viol = 0, par_flips = 0, prev_v = 0, anchor = -1;
	for (int i = i0; i < nf; i++) {
		if (fr[i].seq < 0) continue;
		if (anchor < 0) anchor = i;
		long long slots = llround((fr[i].t_call - fr[anchor].t_call) / p);
		int v = ((fr[i].seq ^ fr[anchor].seq) & 1) != (int)(slots & 1LL);
		par_viol += v;
		if (i > anchor && v != prev_v) par_flips++;
		prev_v = v;
	}

	printf("-- A. COMMIT (measured on the client clock, %d frames over %.3f s)\n", n, span_s);
	printf("interval us: mean %.2f sd %.2f min %.1f p50 %.1f p99 %.1f max %.1f | realized %.4f Hz\n",
	       mean_iv, sd_iv, iv[0], pct(iv, niv, 0.50), pct(iv, niv, 0.99), iv[niv - 1], 1e6 / mean_iv);
	printf("off-grid intervals (|dev| > 300 us): %d (late %d) | intervals spanning >= 2 slots: %d\n",
	       sa.offgrid, sa.late300, sa.gaps);
	printf("timeline slide vs ideal clock: net %+.1f us (%+.1f us/s), range [%+.1f, %+.1f] us\n",
	       sa.net, sa.net / span_s, sa.lo, sa.hi);
	printf("commit phase on the absolute grid (t mod p): circular mean %.1f us, circular sd %.1f us (R=%.4f)\n",
	       circ_mean, circ_sd, R);
	printf("eye vs elapsed-time parity: %d of %d frames inverted (%.2f%%), %d inversions of state\n",
	       par_viol, n, 100.0 * par_viol / n, par_flips);
	printf("same-eye consecutive frames: %d | image eye != slot eye: %d | frames without a draw: %d | non-monotonic: %d\n",
	       repeats, img_mismatch, undecided, nonmono);
	printf("eglSwapBuffers duration us: p50 %.1f p99 %.1f max %.1f\n",
	       pct(sw, n, 0.50), pct(sw, n, 0.99), sw[n - 1]);

	/* ---- B. USB ---- */
	int n_aa = 0, n_tim = 0, n_other = 0, n_err = 0, eye_fe = 0, eye_ff = 0, n_aa_settled = 0;
	double aa_prev = -1.0, lat_sum = 0.0, lat_max = 0.0, bound_first = -1.0;
	int bound_varies = 0;
	slide_acc ua;
	memset(&ua, 0, sizeof ua);
	for (int i = 0; i < nu; i++) {
		if (us[i].rc != 0) { n_err++; continue; }
		if (us[i].ep == 1 && us[i].nbytes >= 8 && us[i].b[0] == 0xAA) {
			n_aa++;
			if (us[i].b[1] == 0xFE) eye_fe++;
			else if (us[i].b[1] == 0xFF) eye_ff++;
			double bound = timer_us(us[i].b + 4, 12.0);
			if (bound_first < 0.0) bound_first = bound;
			else if (fabs(bound - bound_first) > 0.5) bound_varies = 1;
			double lat = us[i].t_ret - us[i].t_call;
			lat_sum += lat;
			if (lat > lat_max) lat_max = lat;
			if (us[i].t_call >= t_settle) {
				if (aa_prev >= 0.0) slide_step(&ua, us[i].t_call - aa_prev, p);
				aa_prev = us[i].t_call;
				n_aa_settled++;
			}
		} else if (us[i].ep == 2 && us[i].len == 28 && us[i].b[0] == 0x01 && us[i].b[1] == 0x00 && us[i].b[2] == 0x18) {
			n_tim++;
		} else {
			n_other++;
		}
	}
	printf("-- B. USB (measured)\n");
	printf("0xAA packets %d (eye byte 0xFE %d, 0xFF %d) | timing-block writes %d | other writes %d | failed %d\n",
	       n_aa, eye_fe, eye_ff, n_tim, n_other, n_err);
	printf("0xAA bound %.2f us%s | transfer latency mean %.1f us max %.1f us\n",
	       bound_first, bound_varies ? " (VARIES)" : "", n_aa ? lat_sum / n_aa : 0.0, lat_max);
	printf("0xAA timeline slide after settle (%d packets): net %+.1f us, range [%+.1f, %+.1f] us\n",
	       n_aa_settled, ua.net, ua.lo, ua.hi);

	/* ---- C. Firmware model against the commit timeline ---- */
	int cap = (int)((fr[nf - 1].t_call - fr[0].t_call) / (p * 0.5)) + 4096;
	openev *ev = calloc((size_t)cap, sizeof *ev);
	int nev = 0, running = 0, have_cfg = 0, acq = 0, en = 0, mism = 0, forced = 0, acq_resets = 0;
	double Z = p, X = 300.0, bc = band_corr_us(hz), bnext = 0.0, max_clamped_err = 0.0;
	for (int i = 0; i <= nu; i++) {
		double t = (i < nu) ? us[i].t_ret : fr[nf - 1].t_call + 6.0 * p;
		while (running && bnext <= t && nev < cap) {
			ev[nev].t = bnext + X + bc;
			ev[nev].eye = en;
			nev++;
			en ^= 1;
			bnext += Z;
		}
		if (i == nu || us[i].rc != 0) continue;
		const uint8_t *b = us[i].b;
		if (us[i].ep == 2 && us[i].len == 28 && b[0] == 0x01 && b[1] == 0x00 && b[2] == 0x18) {
			X = timer_us(b + 8, 4.0);
			Z = timer_us(b + 24, 12.0);
			bc = band_corr_us(1e6 / Z);
			acq = 0;
			have_cfg = 1;
			acq_resets++;
		} else if (us[i].ep == 2 && us[i].len == 5 && b[1] == 0x1B) {
			if (b[4] == 0x00) running = 0;
		} else if (us[i].ep == 1 && b[0] == 0xAA && have_cfg) {
			double bound = timer_us(b + 4, 12.0);
			int cmd_eye = (b[1] == 0xFE);
			if (!running) {
				bnext = t + bound;
				en = cmd_eye;
				mism = 0;
				running = 1;
			} else {
				double err = wrap_half((bnext - t) - bound, Z);
				if (acq < 64) {
					bnext -= err;
					en = cmd_eye;
					mism = 0;
				} else {
					double lim = 64.0 / 12.0;
					if (fabs(err) > max_clamped_err) max_clamped_err = fabs(err);
					bnext -= (err > lim) ? lim : ((err < -lim) ? -lim : err);
					if (en != cmd_eye) {
						if (++mism >= 20) { en = cmd_eye; mism = 0; forced++; }
					} else {
						mism = 0;
					}
				}
			}
			acq++;
		}
	}

	double cyc_ph = fmod(phase_us, 2.0 * p);
	double *off = calloc((size_t)n, sizeof *off);
	double *aoff = calloc((size_t)n, sizeof *aoff);
	int m = 0, wrong = 0, wrong_runs = 0, run = 0, longest = 0, over1000 = 0, no_model = 0, j = 0;
	for (int i = i0; i < nf; i++) {
		if (fr[i].seq < 0) continue;
		double target = fr[i].t_call + cyc_ph;
		if (nev < 2 || target < ev[0].t || target > ev[nev - 1].t) { no_model++; continue; }
		while (j + 1 < nev && ev[j + 1].t <= target) j++;
		int k = (j + 1 < nev && fabs(ev[j + 1].t - target) < fabs(ev[j].t - target)) ? j + 1 : j;
		double d = ev[k].t - target;
		int w = (ev[k].eye != fr[i].seq);
		off[m] = d;
		aoff[m] = fabs(d);
		m++;
		if (fabs(d) > 1000.0) over1000++;
		wrong += w;
		if (w) {
			if (run == 0) wrong_runs++;
			run++;
			if (run > longest) longest = run;
		} else {
			run = 0;
		}
	}
	double c_p95 = -1.0, c_med = 0.0;
	printf("-- C. SHUTTER vs COMMIT (MODEL of the documented firmware, not an optical measurement)\n");
	printf("model: Z=%.3f us X=%.1f us band=%.1f us | windows %d | acquisition resets %d | eye forced after 20 mismatches: %d\n",
	       Z, X, bc, nev, acq_resets, forced);
	if (m < 8) {
		printf("cannot decide: only %d frames overlap the model (no emitter packets?)\n", m);
	} else {
		qsort(off, (size_t)m, sizeof *off, cmp_double);
		qsort(aoff, (size_t)m, sizeof *aoff, cmp_double);
		c_p95 = pct(aoff, m, 0.95);
		c_med = pct(off, m, 0.50);
		printf("window offset vs (commit + phase) us: median %+.1f, |offset| p50 %.1f p95 %.1f max %.1f | largest clamped error %.1f us\n",
		       c_med, pct(aoff, m, 0.50), c_p95, aoff[m - 1], max_clamped_err);
		printf("frames with wrong-eye window: %d of %d (%.2f%%) in %d episodes, longest %d frames (%.1f ms) | "
		       "|offset| > 1000 us: %d (%.2f%%) | frames outside model: %d\n",
		       wrong, m, 100.0 * wrong / m, wrong_runs, longest, longest * p * 1e-3,
		       over1000, 100.0 * over1000 / m, no_model);
	}

	/* ---- D. Display timeline from wp_presentation ---- */
	int np = 0, n_disc = 0, n_none = 0;
	int *pi = calloc((size_t)n, sizeof *pi);
	for (int i = i0; i < nf; i++) {
		if (fr[i].status == 1) pi[np++] = i;
		else if (fr[i].status == 2) n_disc++;
		else n_none++;
	}
	int d_wrong = -1, d_over1000 = -1;
	double d_p95 = -1.0, d_client_pct = -1.0, d_mode_pct = -1.0, duty_lo = 0.0, duty_hi = 0.0, lat50 = -1.0;
	printf("-- D. DISPLAY (measured by the compositor: wp_presentation, clock id %.0f%s)\n",
	       pres_clock, pres_clock == 1.0 ? " = CLOCK_MONOTONIC" : " (NOT CLOCK_MONOTONIC: latency figures invalid)");
	printf("commits after settle: presented %d, discarded (never shown) %d, without feedback %d\n", np, n_disc, n_none);
	if (np < 16) {
		printf("cannot decide: fewer than 16 presented frames\n");
	} else {
		double mode_p = 0.0, rmin = 1e18, rmax = 0.0;
		int zc = 0, hwc = 0, hwdone = 0, vs = 0;
		for (int a = 0; a < np; a++) {
			const frame *q = &fr[pi[a]];
			if (q->refresh_us < rmin) rmin = q->refresh_us;
			if (q->refresh_us > rmax) rmax = q->refresh_us;
			zc += (q->flags & 8u) != 0;
			hwdone += (q->flags & 4u) != 0;
			hwc += (q->flags & 2u) != 0;
			vs += (q->flags & 1u) != 0;
		}
		mode_p = rmin;
		double *pd = calloc((size_t)np, sizeof *pd);
		double *lat = calloc((size_t)np, sizeof *lat);
		slide_acc da;
		memset(&da, 0, sizeof da);
		int at_client = 0, at_mode = 0, at_2mode = 0, other = 0, npd = 0, backwards = 0;
		double on[2] = {0.0, 0.0};
		for (int a = 0; a < np; a++) {
			const frame *q = &fr[pi[a]];
			lat[a] = q->pres - q->t_call;
			if (a == 0) continue;
			double d = q->pres - fr[pi[a - 1]].pres;
			if (d <= 0.0) { backwards++; continue; }
			pd[npd++] = d;
			slide_step(&da, d, p);
			if (fabs(d - p) <= 0.015 * p) at_client++;
			else if (mode_p > 100.0 && fabs(d - mode_p) <= 0.015 * mode_p) at_mode++;
			else if (mode_p > 100.0 && fabs(d - 2.0 * mode_p) <= 0.015 * 2.0 * mode_p) at_2mode++;
			else other++;
			int e = fr[pi[a - 1]].seq;
			if (e == 0 || e == 1) on[e] += d;
		}
		/* On-screen time per eye in 1 s windows stepped by 0.25 s. */
		double w_lo = 1e9, w_hi = -1e9;
		double t_first = fr[pi[0]].pres, t_last = fr[pi[np - 1]].pres;
		int nwin = 0;
		for (double ws = t_first; ws + 1e6 <= t_last; ws += 250000.0) {
			double o[2] = {0.0, 0.0};
			for (int a = 0; a + 1 < np; a++) {
				double s0 = fr[pi[a]].pres, s1 = fr[pi[a + 1]].pres;
				if (s1 <= ws || s0 >= ws + 1e6) continue;
				double lo = s0 > ws ? s0 : ws, hi = s1 < ws + 1e6 ? s1 : ws + 1e6;
				int e = fr[pi[a]].seq;
				if ((e == 0 || e == 1) && hi > lo) o[e] += hi - lo;
			}
			if (o[0] + o[1] > 0.0) {
				double bal = (o[0] - o[1]) / (o[0] + o[1]);
				if (bal < w_lo) w_lo = bal;
				if (bal > w_hi) w_hi = bal;
				nwin++;
			}
		}
		duty_lo = nwin ? 100.0 * w_lo : 0.0;
		duty_hi = nwin ? 100.0 * w_hi : 0.0;
		double sum_pd = 0.0;
		for (int a = 0; a < npd; a++) sum_pd += pd[a];
		qsort(pd, (size_t)npd, sizeof *pd, cmp_double);
		qsort(lat, (size_t)np, sizeof *lat, cmp_double);
		lat50 = pct(lat, np, 0.50);
		d_client_pct = npd ? 100.0 * at_client / npd : 0.0;
		d_mode_pct = npd ? 100.0 * at_mode / npd : 0.0;
		printf("reported refresh interval: %.2f..%.2f us (%.3f Hz) | flags: vsync %d, hw clock %d, hw completion %d, zero copy %d of %d\n",
		       rmin, rmax, rmin > 0.0 ? 1e6 / rmin : 0.0, vs, hwc, hwdone, zc, np);
		printf("interval between displayed frames us: mean %.2f min %.1f p50 %.1f p99 %.1f max %.1f | %.4f frames/s\n",
		       npd ? sum_pd / npd : 0.0, pd[0], pct(pd, npd, 0.50), pct(pd, npd, 0.99), pd[npd - 1],
		       npd ? 1e6 * npd / sum_pd : 0.0);
		printf("intervals: at client period %.1f us %d (%.1f%%) | at mode period %.1f us %d (%.1f%%) | at 2 mode periods %d (%.1f%%) | other %d (%.1f%%) | not increasing %d\n",
		       p, at_client, d_client_pct, mode_p, at_mode, d_mode_pct, at_2mode,
		       npd ? 100.0 * at_2mode / npd : 0.0, other, npd ? 100.0 * other / npd : 0.0, backwards);
		printf("commit to display latency us: min %.1f p50 %.1f p99 %.1f max %.1f\n",
		       lat[0], lat50, pct(lat, np, 0.99), lat[np - 1]);
		printf("display timeline slide vs ideal clock: net %+.1f us, range [%+.1f, %+.1f] us\n", da.net, da.lo, da.hi);
		printf("on-screen time: eye0 %.1f ms, eye1 %.1f ms, balance %+.2f%% overall | per 1 s window: %+.2f%% .. %+.2f%% (%d windows)\n",
		       on[0] * 1e-3, on[1] * 1e-3, (on[0] + on[1]) > 0.0 ? 100.0 * (on[0] - on[1]) / (on[0] + on[1]) : 0.0,
		       duty_lo, duty_hi, nwin);

		/* Shutter (model) against the moment each frame was displayed: same-eye window offset. */
		double *o = calloc((size_t)np, sizeof *o);
		double *dev = calloc((size_t)np, sizeof *dev);
		int mo = 0, jj = 0;
		for (int a = 0; a < np; a++) {
			const frame *q = &fr[pi[a]];
			if (q->seq < 0 || nev < 6) continue;
			double target = q->pres + cyc_ph;
			if (target < ev[2].t || target > ev[nev - 3].t) continue;
			while (jj + 1 < nev && ev[jj + 1].t <= target) jj++;
			double best = 1e18;
			for (int k = jj - 2; k <= jj + 3; k++) {
				if (k < 0 || k >= nev || ev[k].eye != q->seq) continue;
				double dd = ev[k].t - target;
				if (fabs(dd) < fabs(best)) best = dd;
			}
			if (best < 1e17) o[mo++] = best;
		}
		if (mo < 16) {
			printf("cannot decide (shutter vs display): %d frames overlap the model\n", mo);
		} else {
			memcpy(dev, o, (size_t)mo * sizeof *o);
			qsort(dev, (size_t)mo, sizeof *dev, cmp_double);
			double med = pct(dev, mo, 0.50);
			d_wrong = 0;
			d_over1000 = 0;
			for (int a = 0; a < mo; a++) {
				double dv = fabs(o[a] - med);
				dev[a] = dv;
				if (dv > 0.5 * Z) d_wrong++;
				if (dv > 1000.0) d_over1000++;
			}
			qsort(dev, (size_t)mo, sizeof *dev, cmp_double);
			d_p95 = pct(dev, mo, 0.95);
			printf("SHUTTER vs DISPLAY (model windows against measured display instants, %d frames):\n", mo);
			printf("same-eye window offset from (display + phase): median %+.1f us | deviation from median: p50 %.1f p95 %.1f max %.1f us\n",
			       med, pct(dev, mo, 0.50), d_p95, dev[mo - 1]);
			printf("frames whose window is nearer the other eye (deviation > Z/2): %d (%.2f%%) | deviation > 1000 us: %d (%.2f%%)\n",
			       d_wrong, 100.0 * d_wrong / mo, d_over1000, 100.0 * d_over1000 / mo);
		}
	}
	event_counts ec = section_events(fr, nf, us, nu, p, t_settle);
	printf("ROW\t%s\tbusy=%.0f\tframes=%d\tlate=%d\tgaps=%d\tslide=%+.0f\tcommit_sd=%.0f\ttim=%d\tC_wrong=%d\tC_p95=%.0f"
	       "\tshown=%d\tdisc=%d\tatClient=%.1f%%\tatMode=%.1f%%\tlat50=%.0f\tduty=%+.1f..%+.1f%%\tD_wrong=%d\tD_gt1ms=%d\tD_p95=%.0f"
	       "\thitches=%d\treactive_writes=%d\tunprompted_writes=%d\n",
	       prefix, busy, n, sa.late300, sa.gaps, sa.net, circ_sd, n_tim, wrong, c_p95,
	       np, n_disc, d_client_pct, d_mode_pct, lat50, duty_lo, duty_hi, d_wrong, d_over1000, d_p95,
	       ec.hitches, ec.reactive, ec.unprompted);
	return 0;
}
