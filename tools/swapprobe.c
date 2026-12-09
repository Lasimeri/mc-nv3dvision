/* swapprobe.c: live timeline probe for libnv3d_mc.so (any build, unmodified).
 *
 * Purpose: record what the stereo presenter, the compositor and the IR pacer actually do on
 * this machine, so two builds of the driver can be compared on the same hardware under the
 * same GPU load.
 *
 * Method: the executable exports its own eglSwapBuffers(), eglGetProcAddress() and
 * libusb_bulk_transfer(). The dynamic linker resolves the driver's calls to these first
 * (global scope precedes the driver's own dependencies), so every presented frame and every
 * USB transfer passes through a recorder and is then forwarded to the real function.
 *
 *   per frame  : entry and return instant of eglSwapBuffers (CLOCK_MONOTONIC ns);
 *                the eye of the frame, taken from the driver's own glUniform1i calls
 *                (contract of stereo_gl_pipe_draw: after glUseProgram the first integer
 *                uniform is the time slot's eye, the second is the displayed image's eye);
 *                the compositor's wp_presentation feedback for that commit: the instant the
 *                frame reached the display (kernel page-flip completion as KWin reports it),
 *                the refresh interval, the flags, or "discarded".
 *   per packet : entry instant, return instant, endpoint, length, return code, 28 bytes.
 *
 * With SWAPPROBE_PIXELS=1 two back-buffer pixels are read before every swap as a control
 * for the uniform capture (Col-Shut1px: even column lit = slot eye 0; left image is red,
 * right image is green). The readback delays the commit, so timing runs leave it off.
 *
 * The main thread plays the game's part: it renders a calibrated GPU load into an offscreen
 * 4K target, publishes a static red/green stereo pair and waits for the pair boundary, as
 * StereoEngine.java does (setVrr, configure, attach, publish, waitPairBoundary).
 *
 * Output: PREFIX.frames.tsv, PREFIX.usb.tsv, PREFIX.meta.txt (read by swapscope.c).
 *
 * Usage: swapprobe LIB.so SECONDS BUSY_PCT PREFIX [HZ PHASE_US SHUTTER_US FPS VRR_HZ]
 *        HZ is the display switching rate handed to nv3d_configure; VRR_HZ is the presenter
 *        pacer target handed to nv3d_set_vrr (default HZ; 0 = pacer off, one frame per
 *        compositor frame callback).
 */
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <EGL/egl.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <dlfcn.h>
#include <libusb.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

enum { MAX_FRAMES = 1 << 16, MAX_USB = 1 << 16, USB_KEEP = 28 };
enum { PRES_NONE = 0, PRES_PRESENTED = 1, PRES_DISCARDED = 2 };

typedef struct {
	int64_t t_call_ns;
	int64_t t_ret_ns;
	int64_t pres_ns;
	uint32_t refresh_ns;
	uint32_t pres_flags;
	int pres_status;
	int seq_eye;
	int img_eye;
	int pix_seq_eye;
} frame_rec;

typedef struct {
	int64_t t_call_ns;
	int64_t t_ret_ns;
	int rc;
	int len;
	uint8_t ep;
	uint8_t data[USB_KEEP];
} usb_rec;

static frame_rec *g_frames;
static usb_rec *g_usb;
static int g_nframes;
static int g_nusb;
static int g_rec_on;
static int g_pixels;
static int g_read_x;
static int g_read_y;

static inline int64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* ---- wp_presentation (stable presentation-time protocol), declared by hand ---- */

static const struct wl_interface wp_presentation_feedback_interface;

static const struct wl_interface *pres_types[] = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	&wl_surface_interface, &wp_presentation_feedback_interface,
	&wl_output_interface,
};

static const struct wl_message wp_presentation_requests[] = {
	{ "destroy", "", pres_types + 0 },
	{ "feedback", "on", pres_types + 7 },
};

static const struct wl_message wp_presentation_events[] = {
	{ "clock_id", "u", pres_types + 0 },
};

static const struct wl_interface wp_presentation_interface = {
	"wp_presentation", 1, 2, wp_presentation_requests, 1, wp_presentation_events,
};

static const struct wl_message wp_presentation_feedback_events[] = {
	{ "sync_output", "o", pres_types + 9 },
	{ "presented", "uuuuuuu", pres_types + 0 },
	{ "discarded", "", pres_types + 0 },
};

static const struct wl_interface wp_presentation_feedback_interface = {
	"wp_presentation_feedback", 1, 0, NULL, 3, wp_presentation_feedback_events,
};

static struct wl_display *g_wl_dpy;
static struct wl_surface *g_wl_surf;
static struct wl_event_queue *g_wl_queue;
static struct wl_proxy *g_wp_pres;
static uint32_t g_pres_clock = 0xFFFFFFFFu;

static void fb_sync_output(void *data, struct wl_proxy *fb, struct wl_output *out)
{
	(void)data; (void)fb; (void)out;
}

static void fb_presented(void *data, struct wl_proxy *fb, uint32_t sec_hi, uint32_t sec_lo,
                         uint32_t nsec, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags)
{
	(void)seq_hi; (void)seq_lo;
	int i = (int)(intptr_t)data - 1;
	if (i >= 0 && i < MAX_FRAMES) {
		g_frames[i].pres_ns = (int64_t)(((uint64_t)sec_hi << 32) | sec_lo) * 1000000000LL + (int64_t)nsec;
		g_frames[i].refresh_ns = refresh;
		g_frames[i].pres_flags = flags;
		g_frames[i].pres_status = PRES_PRESENTED;
	}
	wl_proxy_destroy(fb);
}

static void fb_discarded(void *data, struct wl_proxy *fb)
{
	int i = (int)(intptr_t)data - 1;
	if (i >= 0 && i < MAX_FRAMES) g_frames[i].pres_status = PRES_DISCARDED;
	wl_proxy_destroy(fb);
}

static const struct {
	void (*sync_output)(void *, struct wl_proxy *, struct wl_output *);
	void (*presented)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
	void (*discarded)(void *, struct wl_proxy *);
} fb_listener = { fb_sync_output, fb_presented, fb_discarded };

static void pres_clock_id(void *data, struct wl_proxy *pres, uint32_t clk)
{
	(void)data; (void)pres;
	g_pres_clock = clk;
}

static const struct {
	void (*clock_id)(void *, struct wl_proxy *, uint32_t);
} pres_listener = { pres_clock_id };

static void reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
	(void)data; (void)version;
	if (strcmp(iface, "wp_presentation") == 0 && !g_wp_pres) {
		g_wp_pres = (struct wl_proxy *)wl_registry_bind(reg, name, &wp_presentation_interface, 1);
		wl_proxy_add_listener(g_wp_pres, (void (**)(void))&pres_listener, NULL);
	}
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_global_remove };

/* Non-blocking: read what the socket holds and run this probe's own event queue. */
static void pres_pump(void)
{
	if (!g_wl_dpy || !g_wl_queue) return;
	while (wl_display_prepare_read_queue(g_wl_dpy, g_wl_queue) != 0) {
		wl_display_dispatch_queue_pending(g_wl_dpy, g_wl_queue);
	}
	wl_display_flush(g_wl_dpy);
	struct pollfd pfd = { wl_display_get_fd(g_wl_dpy), POLLIN, 0 };
	if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) wl_display_read_events(g_wl_dpy);
	else wl_display_cancel_read(g_wl_dpy);
	wl_display_dispatch_queue_pending(g_wl_dpy, g_wl_queue);
}

static void pres_setup(SDL_Window *win)
{
	SDL_PropertiesID wp = SDL_GetWindowProperties(win);
	g_wl_dpy = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
	g_wl_surf = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
	if (!g_wl_dpy || !g_wl_surf) return;
	g_wl_queue = wl_display_create_queue(g_wl_dpy);
	struct wl_display *wrapped = wl_proxy_create_wrapper(g_wl_dpy);
	wl_proxy_set_queue((struct wl_proxy *)wrapped, g_wl_queue);
	struct wl_registry *reg = wl_display_get_registry(wrapped);
	wl_proxy_wrapper_destroy(wrapped);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip_queue(g_wl_dpy, g_wl_queue);
	wl_display_roundtrip_queue(g_wl_dpy, g_wl_queue);
}

/* ---- Interposed entry points (resolved ahead of libEGL / libusb for the driver) ---- */

static __thread int tl_uni_idx = 2;
static __thread int tl_seq_eye = -1;
static __thread int tl_img_eye = -1;
static __thread int tl_drawn;

static void (*real_glUseProgram)(GLuint);
static void (*real_glUniform1i)(GLint, GLint);

static void probe_glUseProgram(GLuint prog)
{
	if (prog) {
		tl_uni_idx = 0;
		tl_drawn = 1;
	}
	real_glUseProgram(prog);
}

static void probe_glUniform1i(GLint loc, GLint v)
{
	if (tl_uni_idx == 0) tl_seq_eye = v;
	else if (tl_uni_idx == 1) tl_img_eye = v;
	if (tl_uni_idx < 2) tl_uni_idx++;
	real_glUniform1i(loc, v);
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name)
{
	static __eglMustCastToProperFunctionPointerType (*real)(const char *);
	if (!real) real = (__eglMustCastToProperFunctionPointerType (*)(const char *))dlsym(RTLD_NEXT, "eglGetProcAddress");
	__eglMustCastToProperFunctionPointerType fn = real(name);
	if (fn && strcmp(name, "glUseProgram") == 0) {
		real_glUseProgram = (void (*)(GLuint))fn;
		return (__eglMustCastToProperFunctionPointerType)probe_glUseProgram;
	}
	if (fn && strcmp(name, "glUniform1i") == 0) {
		real_glUniform1i = (void (*)(GLint, GLint))fn;
		return (__eglMustCastToProperFunctionPointerType)probe_glUniform1i;
	}
	return fn;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
{
	static EGLBoolean (*real)(EGLDisplay, EGLSurface);
	if (!real) real = (EGLBoolean (*)(EGLDisplay, EGLSurface))dlsym(RTLD_NEXT, "eglSwapBuffers");
	if (!__atomic_load_n(&g_rec_on, __ATOMIC_ACQUIRE)) return real(dpy, surface);

	int pix_seq = -2;
	if (g_pixels) {
		uint8_t px[8] = {0};
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glReadPixels(g_read_x, g_read_y, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		int lit0 = (px[0] | px[1]) > 96;
		int lit1 = (px[4] | px[5]) > 96;
		pix_seq = (lit0 && !lit1) ? 0 : ((lit1 && !lit0) ? 1 : -1);
	}
	int i = __atomic_fetch_add(&g_nframes, 1, __ATOMIC_RELAXED);
	if (i < MAX_FRAMES && g_wp_pres && g_wl_surf) {
		struct wl_proxy *fb = wl_proxy_marshal_flags(g_wp_pres, 1, &wp_presentation_feedback_interface,
		                                             wl_proxy_get_version(g_wp_pres), 0, g_wl_surf, NULL);
		if (fb) wl_proxy_add_listener(fb, (void (**)(void))&fb_listener, (void *)(intptr_t)(i + 1));
	}
	int64_t t0 = mono_ns();
	EGLBoolean rc = real(dpy, surface);
	int64_t t1 = mono_ns();
	if (i < MAX_FRAMES) {
		g_frames[i].t_call_ns = t0;
		g_frames[i].t_ret_ns = t1;
		g_frames[i].seq_eye = tl_drawn ? tl_seq_eye : -1;
		g_frames[i].img_eye = tl_drawn ? tl_img_eye : -1;
		g_frames[i].pix_seq_eye = pix_seq;
	}
	tl_drawn = 0;
	pres_pump();
	return rc;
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
	void (*set_vrr)(void *, double, int);
	int (*configure)(void *, double, int, double, double, double);
	int (*attach)(void *);
	void (*set_flags)(void *, int, int, int, float);
	void (*publish)(void *, uint32_t, uint32_t, int, int, int, int, int, float);
	void (*wait_pair)(void *, int);
	void (*stats)(void *, double *);
	void (*detach)(void *);
	void (*close)(void *);
} drv_api;

static void *must_sym(void *dl, const char *name)
{
	void *p = dlsym(dl, name);
	if (!p) {
		fprintf(stderr, "swapprobe: driver lacks symbol %s\n", name);
		exit(2);
	}
	return p;
}

static void bind_driver(void *dl, drv_api *a)
{
	a->open        = (void *(*)(const char *))must_sym(dl, "nv3d_open");
	a->has_emitter = (int (*)(void *))must_sym(dl, "nv3d_has_emitter");
	a->set_vrr     = (void (*)(void *, double, int))must_sym(dl, "nv3d_set_vrr");
	a->configure   = (int (*)(void *, double, int, double, double, double))must_sym(dl, "nv3d_configure");
	a->attach      = (int (*)(void *))must_sym(dl, "nv3d_presenter_attach");
	a->set_flags   = (void (*)(void *, int, int, int, float))must_sym(dl, "nv3d_presenter_set_flags");
	a->publish     = (void (*)(void *, uint32_t, uint32_t, int, int, int, int, int, float))
	                 must_sym(dl, "nv3d_presenter_publish");
	a->wait_pair   = (void (*)(void *, int))must_sym(dl, "nv3d_wait_pair_boundary");
	a->stats       = (void (*)(void *, double *))must_sym(dl, "nv3d_stats");
	a->detach      = (void (*)(void *))must_sym(dl, "nv3d_presenter_detach");
	a->close       = (void (*)(void *))must_sym(dl, "nv3d_close");
}

/* ---- GPU load: a loop-heavy fragment shader over an offscreen target ---- */

static const char *VS_SRC =
	"#version 330 core\n"
	"void main() {\n"
	"    vec2 p = vec2((gl_VertexID & 1) << 2, (gl_VertexID & 2) << 1) - 1.0;\n"
	"    gl_Position = vec4(p, 0.0, 1.0);\n"
	"}\n";

static const char *LOAD_FS_SRC =
	"#version 330 core\n"
	"out vec4 o;\n"
	"uniform int u_iters;\n"
	"uniform float u_seed;\n"
	"void main() {\n"
	"    vec2 p = gl_FragCoord.xy * 0.001 + u_seed;\n"
	"    float a = 0.0;\n"
	"    for (int i = 0; i < u_iters; i++) {\n"
	"        p = vec2(sin(p.x * 1.7 + p.y), cos(p.y * 1.3 - p.x)) + 0.01 * float(i);\n"
	"        a += p.x * p.y;\n"
	"    }\n"
	"    o = vec4(fract(a), p, 1.0);\n"
	"}\n";

static GLuint build_program(const char *vs_src, const char *fs_src)
{
	GLuint prog = glCreateProgram();
	const char *src[2] = {vs_src, fs_src};
	GLenum kind[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
	for (int i = 0; i < 2; i++) {
		GLuint s = glCreateShader(kind[i]);
		glShaderSource(s, 1, &src[i], NULL);
		glCompileShader(s);
		GLint ok = 0;
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			char log[512];
			glGetShaderInfoLog(s, (GLsizei)sizeof log, NULL, log);
			fprintf(stderr, "swapprobe: shader %d failed: %s\n", i, log);
			exit(2);
		}
		glAttachShader(prog, s);
		glDeleteShader(s);
	}
	glLinkProgram(prog);
	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		fprintf(stderr, "swapprobe: program link failed\n");
		exit(2);
	}
	return prog;
}

static GLuint solid_texture(GLuint fbo, int w, int h, float r, float g, float b)
{
	GLuint tex = 0;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glViewport(0, 0, w, h);
	glClearColor(r, g, b, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	return tex;
}

static void load_passes(GLuint prog, GLint loc_iters, GLint loc_seed, int iters, int passes, int *seed)
{
	glUseProgram(prog);
	glUniform1i(loc_iters, iters);
	for (int i = 0; i < passes; i++) {
		glUniform1f(loc_seed, (float)((*seed)++ & 1023) * 0.37f);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFlush();
	}
}

int main(int argc, char **argv)
{
	if (argc < 5) {
		fprintf(stderr, "usage: %s LIB.so SECONDS BUSY_PCT PREFIX [HZ PHASE_US SHUTTER_US FPS VRR_HZ]\n", argv[0]);
		return 2;
	}
	const char *lib_path = argv[1];
	double seconds   = atof(argv[2]);
	double busy_pct  = atof(argv[3]);
	const char *pref = argv[4];
	double hz        = argc > 5 ? atof(argv[5]) : 96.0;
	double phase_us  = argc > 6 ? atof(argv[6]) : 14250.0;
	double shut_us   = argc > 7 ? atof(argv[7]) : 2000.0;
	double fps       = argc > 8 ? atof(argv[8]) : 24.0;
	double vrr_hz    = argc > 9 ? atof(argv[9]) : hz;
	if (!(seconds > 0.0 && seconds <= 120.0) || !(busy_pct >= 0.0 && busy_pct <= 400.0) ||
	    !(hz >= 30.0 && hz <= 240.0) || !(fps >= 5.0 && fps <= 120.0) ||
	    !(vrr_hz == 0.0 || (vrr_hz >= 30.0 && vrr_hz <= 240.0))) {
		fprintf(stderr, "swapprobe: argument out of range\n");
		return 2;
	}
	const char *pix_env = getenv("SWAPPROBE_PIXELS");
	g_pixels = (pix_env && pix_env[0] == '1');

	g_frames = calloc(MAX_FRAMES, sizeof *g_frames);
	g_usb = calloc(MAX_USB, sizeof *g_usb);
	if (!g_frames || !g_usb) return 2;

	void *dl = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
	if (!dl) {
		fprintf(stderr, "swapprobe: dlopen %s: %s\n", lib_path, dlerror());
		return 2;
	}
	drv_api drv;
	bind_driver(dl, &drv);

	SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland");
	if (!SDL_Init(SDL_INIT_VIDEO)) {
		fprintf(stderr, "swapprobe: SDL_Init: %s\n", SDL_GetError());
		return 2;
	}
	/* Largest display = the stereo panel; never assume it is the primary one. */
	int ndisp = 0;
	SDL_DisplayID *disp = SDL_GetDisplays(&ndisp);
	SDL_DisplayID best = 0;
	SDL_Rect best_r = {0, 0, 0, 0};
	for (int i = 0; disp && i < ndisp; i++) {
		SDL_Rect r;
		if (SDL_GetDisplayBounds(disp[i], &r) && (int64_t)r.w * r.h > (int64_t)best_r.w * best_r.h) {
			best = disp[i];
			best_r = r;
		}
	}
	SDL_free(disp);
	if (!best) {
		fprintf(stderr, "swapprobe: no display found\n");
		return 2;
	}

	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
	SDL_PropertiesID props = SDL_CreateProperties();
	SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "nv3d swapprobe");
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_UNDEFINED_DISPLAY(best));
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_UNDEFINED_DISPLAY(best));
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, best_r.w);
	SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, best_r.h);
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);
	SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
	SDL_Window *win = SDL_CreateWindowWithProperties(props);
	SDL_DestroyProperties(props);
	if (!win) {
		fprintf(stderr, "swapprobe: window: %s\n", SDL_GetError());
		return 2;
	}
	SDL_GLContext ctx = SDL_GL_CreateContext(win);
	if (!ctx || !SDL_GL_MakeCurrent(win, ctx)) {
		fprintf(stderr, "swapprobe: GL context: %s\n", SDL_GetError());
		return 2;
	}
	/* Let the compositor map and size the fullscreen surface before measuring. */
	int w = 0, h = 0;
	for (int i = 0; i < 40; i++) {
		SDL_Event ev;
		while (SDL_PollEvent(&ev)) {}
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		SDL_GL_SwapWindow(win);
		SDL_GetWindowSizeInPixels(win, &w, &h);
	}
	if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
		fprintf(stderr, "swapprobe: SDL did not create an EGL context (video driver %s)\n",
		        SDL_GetCurrentVideoDriver());
		return 2;
	}
	g_read_x = (w / 2) & ~1;
	g_read_y = h / 2;
	pres_setup(win);

	GLuint vao = 0, fbo = 0;
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenFramebuffers(1, &fbo);
	GLuint tex_l = solid_texture(fbo, w, h, 1.0f, 0.0f, 0.0f);
	GLuint tex_r = solid_texture(fbo, w, h, 0.0f, 1.0f, 0.0f);
	GLuint tex_load = solid_texture(fbo, w, h, 0.0f, 0.0f, 0.0f);
	GLuint prog = build_program(VS_SRC, LOAD_FS_SRC);
	GLint loc_iters = glGetUniformLocation(prog, "u_iters");
	GLint loc_seed = glGetUniformLocation(prog, "u_seed");
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);

	/* Calibrate: iterations per pass so that one 4K pass costs about 0.5 ms of GPU time. */
	int seed = 0;
	int iters = 8;
	double pass_ms = 0.0;
	for (int round = 0; round < 8; round++) {
		load_passes(prog, loc_iters, loc_seed, iters, 4, &seed);
		glFinish();
		int64_t c0 = mono_ns();
		load_passes(prog, loc_iters, loc_seed, iters, 16, &seed);
		glFinish();
		pass_ms = (double)(mono_ns() - c0) * 1e-6 / 16.0;
		if (pass_ms >= 0.4 && pass_ms <= 0.65) break;
		double scale = 0.5 / (pass_ms > 1e-3 ? pass_ms : 1e-3);
		if (scale > 4.0) scale = 4.0;
		if (scale < 0.25) scale = 0.25;
		iters = (int)lround((double)iters * scale);
		if (iters < 1) iters = 1;
		if (iters > 4096) iters = 4096;
	}
	double pair_ms = 1000.0 / fps;
	int passes = (int)lround(busy_pct * 0.01 * pair_ms / (pass_ms > 1e-3 ? pass_ms : 1e-3));

	void *nv = drv.open(NULL);
	if (!nv) {
		fprintf(stderr, "swapprobe: nv3d_open failed\n");
		return 2;
	}
	int has_usb = drv.has_emitter(nv);
	drv.set_vrr(nv, vrr_hz, 0);
	drv.configure(nv, hz, 2, 0.0, phase_us, shut_us);
	__atomic_store_n(&g_rec_on, 1, __ATOMIC_RELEASE);
	int arc = drv.attach(nv);
	if (arc != 0) {
		fprintf(stderr, "swapprobe: presenter attach failed rc=%d\n", arc);
		drv.close(nv);
		return 2;
	}
	drv.set_flags(nv, 0, 0, 0, 0.0f);

	int pair_div = (int)lround((hz * 0.5) / fps);
	if (pair_div < 1) pair_div = 1;
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_load, 0);
	glViewport(0, 0, w, h);

	int64_t t_start = mono_ns();
	int64_t t_end = t_start + (int64_t)(seconds * 1e9);
	int pairs = 0;
	double game_ms_acc = 0.0, game_ms_max = 0.0;
	while (mono_ns() < t_end) {
		SDL_Event ev;
		while (SDL_PollEvent(&ev)) {}
		int64_t g0 = mono_ns();
		load_passes(prog, loc_iters, loc_seed, iters, passes, &seed);
		drv.publish(nv, tex_l, tex_r, w, h, 0, 0, 0, 0.0f);
		double gms = (double)(mono_ns() - g0) * 1e-6;
		game_ms_acc += gms;
		if (gms > game_ms_max) game_ms_max = gms;
		pairs++;
		drv.wait_pair(nv, pair_div);
	}
	double ran_s = (double)(mono_ns() - t_start) * 1e-9;
	__atomic_store_n(&g_rec_on, 0, __ATOMIC_RELEASE);

	double st[20];
	drv.stats(nv, st);
	drv.detach(nv);
	/* The presenter thread is gone: collect the feedback of the last commits here. */
	for (int i = 0; i < 20; i++) {
		pres_pump();
		SDL_Delay(5);
	}
	drv.close(nv);

	int nf = g_nframes < MAX_FRAMES ? g_nframes : MAX_FRAMES;
	int nu = g_nusb < MAX_USB ? g_nusb : MAX_USB;
	char path[1024];

	snprintf(path, sizeof path, "%s.frames.tsv", pref);
	FILE *f = fopen(path, "w");
	if (!f) { perror(path); return 2; }
	int undecided = 0, presented = 0, discarded = 0, pix_checked = 0, pix_disagree = 0;
	for (int i = 0; i < nf; i++) {
		const frame_rec *r = &g_frames[i];
		if (r->seq_eye < 0 || r->img_eye < 0) undecided++;
		if (r->pres_status == PRES_PRESENTED) presented++;
		if (r->pres_status == PRES_DISCARDED) discarded++;
		if (r->pix_seq_eye >= 0 && r->seq_eye >= 0) {
			pix_checked++;
			if (r->pix_seq_eye != r->seq_eye) pix_disagree++;
		}
		fprintf(f, "%lld\t%lld\t%d\t%d\t%d\t%lld\t%u\t%u\t%d\n", (long long)r->t_call_ns,
		        (long long)r->t_ret_ns, r->seq_eye, r->img_eye, r->pres_status,
		        (long long)r->pres_ns, r->refresh_ns, r->pres_flags, r->pix_seq_eye);
	}
	fclose(f);

	snprintf(path, sizeof path, "%s.usb.tsv", pref);
	f = fopen(path, "w");
	if (!f) { perror(path); return 2; }
	for (int i = 0; i < nu; i++) {
		fprintf(f, "%lld\t%lld\t%d\t%d\t%d\t", (long long)g_usb[i].t_call_ns,
		        (long long)g_usb[i].t_ret_ns, (int)g_usb[i].ep, g_usb[i].len, g_usb[i].rc);
		int keep = g_usb[i].len < USB_KEEP ? g_usb[i].len : USB_KEEP;
		for (int b = 0; b < keep; b++) fprintf(f, "%02x", g_usb[i].data[b]);
		fputc('\n', f);
	}
	fclose(f);

	snprintf(path, sizeof path, "%s.meta.txt", pref);
	f = fopen(path, "w");
	if (!f) { perror(path); return 2; }
	fprintf(f, "lib=%s\nhz=%.6f\nvrr_hz=%.6f\nphase_us=%.3f\nshutter_us=%.3f\nfps=%.3f\nbusy_pct=%.1f\n",
	        lib_path, hz, vrr_hz, phase_us, shut_us, fps, busy_pct);
	fprintf(f, "window=%dx%d\nvideo_driver=%s\nload_iters=%d\nload_pass_ms=%.4f\nload_passes_per_pair=%d\n",
	        w, h, SDL_GetCurrentVideoDriver(), iters, pass_ms, passes);
	fprintf(f, "ran_s=%.4f\npairs=%d\ngame_ms_mean=%.3f\ngame_ms_max=%.3f\n",
	        ran_s, pairs, pairs ? game_ms_acc / pairs : 0.0, game_ms_max);
	fprintf(f, "frames=%d\nframes_dropped_by_recorder=%d\nusb_out=%d\nundecided_eye_frames=%d\n",
	        nf, g_nframes - nf, nu, undecided);
	fprintf(f, "wp_presentation=%d\npres_clock_id=%u\npresented=%d\ndiscarded=%d\n",
	        g_wp_pres ? 1 : 0, g_pres_clock, presented, discarded);
	fprintf(f, "pixel_control=%d\npixel_checked=%d\npixel_disagree=%d\n", g_pixels, pix_checked, pix_disagree);
	fprintf(f, "has_emitter=%d\nstat_sent=%.0f\nstat_errs=%.0f\nstat_reacquires=%.0f\n",
	        has_usb, st[0], st[1], st[11]);
	fprintf(f, "stat_pres_hz=%.4f\nstat_pres_max_dt_ms=%.4f\nstat_vrr_state=%.0f\nstat_pll_hz=%.5f\nstat_emit_hz=%.5f\n",
	        st[13], st[14], st[16], st[5], st[6]);
	fclose(f);

	printf("swapprobe: %dx%d %s | load %.0f%% = %d passes x %.3f ms (iters %d) | %.2f s, %d pairs, %d frames "
	       "(presented %d, discarded %d, clock %u), %d usb, emitter=%d, undecided=%d, pixel control %d/%d disagree\n",
	       w, h, SDL_GetCurrentVideoDriver(), busy_pct, passes, pass_ms, iters, ran_s, pairs, nf,
	       presented, discarded, g_pres_clock, nu, has_usb, undecided, pix_disagree, pix_checked);

	SDL_GL_DestroyContext(ctx);
	SDL_DestroyWindow(win);
	SDL_Quit();
	free(g_frames);
	free(g_usb);
	return 0;
}
