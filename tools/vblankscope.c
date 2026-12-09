/* vblankscope.c: what the panel really does, read from the kernel (DRM), not from the client.
 *
 * Purpose: decide whether an output follows a client's frame pacing (variable refresh) or
 * scans out at its fixed mode rate. A client that commits at 96 Hz measures 96 Hz on its own
 * clock in both cases; only the CRTC's scanout sequence tells them apart.
 *
 * Method: no DRM master is needed. The tool lists every card's connectors, resolves the
 * connector to its CRTC, prints the mode and the VRR properties (connector vrr_capable,
 * CRTC VRR_ENABLED), then polls DRM_IOCTL_CRTC_GET_SEQUENCE and records every change of the
 * scanout sequence with the kernel's CLOCK_MONOTONIC timestamp of that vblank.
 *
 * Output: the interval distribution between consecutive scanouts, classified against the
 * mode period and against an optional client period, plus PREFIX.vbl.tsv (sequence, ns).
 *
 * Usage: vblankscope CONNECTOR SECONDS [CLIENT_HZ] [PREFIX]     e.g. vblankscope DP-1 8 96
 *        vblankscope list
 */
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static const char *conn_type_name(uint32_t t)
{
	switch (t) {
	case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
	case DRM_MODE_CONNECTOR_HDMIA:       return "HDMI-A";
	case DRM_MODE_CONNECTOR_HDMIB:       return "HDMI-B";
	case DRM_MODE_CONNECTOR_eDP:         return "eDP";
	case DRM_MODE_CONNECTOR_DVID:        return "DVI-D";
	case DRM_MODE_CONNECTOR_DVII:        return "DVI-I";
	case DRM_MODE_CONNECTOR_VGA:         return "VGA";
	default:                             return "OTHER";
	}
}

static int64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* Value of a named property of a DRM object; returns 0 when found. */
static int object_prop(int fd, uint32_t obj_id, uint32_t obj_type, const char *name, uint64_t *out)
{
	struct drm_mode_obj_get_properties gp;
	memset(&gp, 0, sizeof gp);
	gp.obj_id = obj_id;
	gp.obj_type = obj_type;
	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) != 0 || gp.count_props == 0) return -1;
	uint32_t n = gp.count_props;
	uint32_t *ids = calloc(n, sizeof *ids);
	uint64_t *vals = calloc(n, sizeof *vals);
	if (!ids || !vals) { free(ids); free(vals); return -1; }
	gp.props_ptr = (uint64_t)(uintptr_t)ids;
	gp.prop_values_ptr = (uint64_t)(uintptr_t)vals;
	int rc = -1;
	if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) == 0) {
		uint32_t got = gp.count_props < n ? gp.count_props : n;
		for (uint32_t i = 0; i < got; i++) {
			struct drm_mode_get_property pr;
			memset(&pr, 0, sizeof pr);
			pr.prop_id = ids[i];
			if (ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &pr) == 0 && strcmp(pr.name, name) == 0) {
				*out = vals[i];
				rc = 0;
				break;
			}
		}
	}
	free(ids);
	free(vals);
	return rc;
}

typedef struct {
	int fd;
	uint32_t connector_id;
	uint32_t crtc_id;
	struct drm_mode_modeinfo mode;
	char card[64];
} target;

/* Walk every card; print each connected connector; fill *out for the one named `want`. */
static int find_connector(const char *want, target *out, int verbose)
{
	DIR *d = opendir("/dev/dri");
	if (!d) { perror("/dev/dri"); return -1; }
	struct dirent *de;
	int found = -1;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "card", 4) != 0) continue;
		char path[64];
		snprintf(path, sizeof path, "/dev/dri/%.50s", de->d_name);
		int fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0) continue;
		struct drm_set_client_cap cap = { DRM_CLIENT_CAP_ATOMIC, 1 };
		(void)ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
		struct drm_mode_card_res res;
		memset(&res, 0, sizeof res);
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0 || res.count_connectors == 0) { close(fd); continue; }
		uint32_t nc = res.count_connectors;
		uint32_t *conns = calloc(nc, sizeof *conns);
		memset(&res, 0, sizeof res);
		res.count_connectors = nc;
		res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
		int keep = 0;
		if (conns && ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0) {
			for (uint32_t i = 0; i < nc && i < res.count_connectors; i++) {
				struct drm_mode_get_connector gc;
				memset(&gc, 0, sizeof gc);
				gc.connector_id = conns[i];
				if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) != 0) continue;
				if (gc.connection != 1) continue;
				char name[48];
				snprintf(name, sizeof name, "%s-%u", conn_type_name(gc.connector_type), gc.connector_type_id);
				struct drm_mode_get_encoder ge;
				memset(&ge, 0, sizeof ge);
				ge.encoder_id = gc.encoder_id;
				uint32_t crtc_id = 0;
				if (gc.encoder_id && ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &ge) == 0) crtc_id = ge.crtc_id;
				struct drm_mode_crtc cr;
				memset(&cr, 0, sizeof cr);
				cr.crtc_id = crtc_id;
				int have_mode = crtc_id && ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &cr) == 0 && cr.mode_valid;
				uint64_t vcap = 0, ven = 0;
				int has_vcap = object_prop(fd, conns[i], DRM_MODE_OBJECT_CONNECTOR, "vrr_capable", &vcap) == 0;
				int has_ven = crtc_id && object_prop(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "VRR_ENABLED", &ven) == 0;
				double mode_hz = (have_mode && cr.mode.htotal && cr.mode.vtotal)
				                 ? (double)cr.mode.clock * 1000.0 / ((double)cr.mode.htotal * cr.mode.vtotal) : 0.0;
				if (verbose) {
					printf("%s %s connector=%u crtc=%u mode=%ux%u@%.3f Hz vrr_capable=%s VRR_ENABLED=%s\n",
					       path, name, conns[i], crtc_id,
					       have_mode ? cr.mode.hdisplay : 0, have_mode ? cr.mode.vdisplay : 0, mode_hz,
					       has_vcap ? (vcap ? "1" : "0") : "n/a", has_ven ? (ven ? "1" : "0") : "n/a");
				}
				if (want && strcmp(name, want) == 0 && crtc_id && have_mode) {
					out->fd = fd;
					out->connector_id = conns[i];
					out->crtc_id = crtc_id;
					out->mode = cr.mode;
					snprintf(out->card, sizeof out->card, "%s", path);
					keep = 1;
					found = 0;
				}
			}
		}
		free(conns);
		if (!keep) close(fd);
	}
	closedir(d);
	return found;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s CONNECTOR SECONDS [CLIENT_HZ] [PREFIX] | %s list\n", argv[0], argv[0]);
		return 2;
	}
	target tg;
	memset(&tg, 0, sizeof tg);
	tg.fd = -1;
	if (strcmp(argv[1], "list") == 0) {
		find_connector(NULL, &tg, 1);
		return 0;
	}
	if (argc < 3) {
		fprintf(stderr, "vblankscope: SECONDS missing\n");
		return 2;
	}
	double seconds = atof(argv[2]);
	double client_hz = argc > 3 ? atof(argv[3]) : 0.0;
	const char *prefix = argc > 4 ? argv[4] : NULL;
	if (!(seconds > 0.0 && seconds <= 600.0)) {
		fprintf(stderr, "vblankscope: SECONDS out of range\n");
		return 2;
	}
	if (find_connector(argv[1], &tg, 1) != 0) {
		fprintf(stderr, "vblankscope: connector %s not found, not connected, or without an active CRTC\n", argv[1]);
		return 1;
	}
	double mode_hz = (double)tg.mode.clock * 1000.0 / ((double)tg.mode.htotal * tg.mode.vtotal);
	double mode_p = 1e6 / mode_hz;
	double client_p = client_hz > 0.0 ? 1e6 / client_hz : 0.0;

	struct drm_crtc_get_sequence gs;
	memset(&gs, 0, sizeof gs);
	gs.crtc_id = tg.crtc_id;
	if (ioctl(tg.fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &gs) != 0) {
		printf("cannot decide: DRM_IOCTL_CRTC_GET_SEQUENCE on crtc %u failed: %s\n", tg.crtc_id, strerror(errno));
		return 1;
	}

	int cap = (int)(seconds * 400.0) + 1024;
	uint64_t *seqs = calloc((size_t)cap, sizeof *seqs);
	int64_t *stamps = calloc((size_t)cap, sizeof *stamps);
	if (!seqs || !stamps) return 2;
	int n = 0, polls = 0, errs = 0;
	uint64_t last_seq = gs.sequence;
	int64_t last_ns = gs.sequence_ns;
	int64_t t_end = mono_ns() + (int64_t)(seconds * 1e9);
	while (mono_ns() < t_end && n < cap) {
		memset(&gs, 0, sizeof gs);
		gs.crtc_id = tg.crtc_id;
		if (ioctl(tg.fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &gs) != 0) {
			errs++;
		} else if (gs.sequence != last_seq || gs.sequence_ns != last_ns) {
			seqs[n] = gs.sequence;
			stamps[n] = gs.sequence_ns;
			n++;
			last_seq = gs.sequence;
			last_ns = gs.sequence_ns;
		}
		polls++;
		struct timespec sl = { 0, 250000L };
		nanosleep(&sl, NULL);
	}

	printf("== vblankscope %s crtc=%u mode %ux%u@%.4f Hz (period %.2f us), %.1f s, %d polls, %d ioctl errors\n",
	       argv[1], tg.crtc_id, tg.mode.hdisplay, tg.mode.vdisplay, mode_hz, mode_p, seconds, polls, errs);
	if (n < 8) {
		printf("cannot decide: only %d scanout sequence changes observed\n", n);
		return 1;
	}
	int at_mode = 0, at_client = 0, multiple_mode = 0, other = 0, seq_skips = 0, stamp_frozen = 0;
	double sum = 0.0, mn = 1e18, mx = 0.0;
	for (int i = 1; i < n; i++) {
		double d = (double)(stamps[i] - stamps[i - 1]) * 1e-3;
		uint64_t ds = seqs[i] - seqs[i - 1];
		if (ds > 1) seq_skips++;
		if (stamps[i] == stamps[i - 1]) { stamp_frozen++; continue; }
		sum += d;
		if (d < mn) mn = d;
		if (d > mx) mx = d;
		double per_seq = ds ? d / (double)ds : d;
		double r = d / mode_p;
		if (fabs(per_seq - mode_p) <= 0.015 * mode_p) at_mode++;
		else if (client_p > 0.0 && fabs(per_seq - client_p) <= 0.015 * client_p) at_client++;
		else if (fabs(r - floor(r + 0.5)) <= 0.03 && r > 1.5) multiple_mode++;
		else other++;
	}
	int m = n - 1 - stamp_frozen;
	double span_s = (double)(stamps[n - 1] - stamps[0]) * 1e-9;
	printf("scanouts %d over %.3f s = %.4f Hz | sequence advance %llu = %.4f Hz | interval us: mean %.2f min %.1f max %.1f\n",
	       n, span_s, (double)(n - 1) / span_s, (unsigned long long)(seqs[n - 1] - seqs[0]),
	       (double)(seqs[n - 1] - seqs[0]) / span_s, m > 0 ? sum / m : 0.0, mn, mx);
	printf("intervals per sequence step: at mode period %d (%.1f%%)", at_mode, m > 0 ? 100.0 * at_mode / m : 0.0);
	if (client_p > 0.0) printf(" | at client period %.2f us %d (%.1f%%)", client_p, at_client, m > 0 ? 100.0 * at_client / m : 0.0);
	printf(" | whole multiples of mode period %d | other %d\n", multiple_mode, other);
	printf("polls that missed a sequence (step > 1): %d | changes with an unchanged timestamp: %d\n",
	       seq_skips, stamp_frozen);
	if (client_p > 0.0 && m > 0) {
		if (at_client >= (int)(0.9 * m)) printf("verdict: the CRTC follows the client period (variable refresh in effect)\n");
		else if (at_mode >= (int)(0.9 * m)) printf("verdict: the CRTC scans out at the fixed mode period (the client's %.2f Hz pacing is NOT followed)\n", client_hz);
		else printf("verdict: mixed cadence, neither the mode period nor the client period holds 90%% of intervals\n");
	}
	if (prefix) {
		char path[1024];
		snprintf(path, sizeof path, "%s.vbl.tsv", prefix);
		FILE *f = fopen(path, "w");
		if (!f) { perror(path); return 2; }
		for (int i = 0; i < n; i++) fprintf(f, "%llu\t%lld\n", (unsigned long long)seqs[i], (long long)stamps[i]);
		fclose(f);
	}
	free(seqs);
	free(stamps);
	close(tg.fd);
	return 0;
}
