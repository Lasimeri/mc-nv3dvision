/* nv3d_mc.c (v5.0.0): True 3-Thread Decoupled Native Linux 120.00 Hz (60.00 Hz/eye) EGL + Col-Shut1px
 * + Per-Eye Depth-Synced GLSL 330 Core + Decimated 30-60 Hz FX2LP USB IR Driver for Minecraft 26.3.
 *
 * FX2LP 266.21 silicon proof (nvstusb.fw):
 *   - 0x04E1..0x0570 gates Timer-2 RCAP2L/H period adaptation strictly to |interval - Z| < |Z|/32 (3.125%),
 *     so decimated 0xAA sync polling (poll_div >= 2, 30-60 Hz on 120-180 Hz switching) leaves RCAP2L/H
 *     untouched at exact crystal-trimmed Z.
 *   - 0x03A8..0x03AE autonomously flips eye bit 0xB2 and fires Timer-0 IR tokens on every free-running
 *     boundary while 0x0591..0x0676 executes the +/- 5.33 us phase-lock nudge and resets the 40-period
 *     (333 ms) LED/watchdog counter (0x54..0x55) on every 0xAA packet.
 *
 *
 * Thread 1 (Minecraft Render thread, 30.00 FPS, surfaceless EGL_NO_SURFACE):
 *   Renders Left & Right eyes offscreen into triple-buffered RenderPearl GL textures and calls
 *   nv3d_presenter_publish() which inserts a GLsync fence + glFlush() and returns immediately.
 *   Even multi-second chunk loads, Iris shader compiles, or GC pauses NEVER stall 3D sync.
 *
 * Thread 2 (nv3d_present_thread, pure C, zero JVM/GC, owns Minecraft's EGLSurface):
 *   Drives VRR-wired 3D presentation (e.g. 90.00 Hz VRR-paced via glFinish() + CLOCK_MONOTONIC
 *   TIMER_ABSTIME + x86 pause spin before eglSwapBuffers, matching nexigo-stereo's verified
 *   G70NC profile with 144 Hz fast-scan + 4.21 ms VA settling blanking). Automatically probes
 *   whether KWin/VRR is active (Fullscreen under Vrr:Automatic or anywhere under Vrr:Always):
 *   locks VRR cleanly when active, and falls back to native panel VSync (120 Hz) if windowed
 *   compositor quantization is detected, re-probing immediately on F11 / resize.
 *   Renders Col-Shut1px / Col-Shut2px / Full-Shut + linear-RGB cancel_xtalk + native-4K CalCard.
 *
 * Thread 3 (nv3d_pacer, pure C, SCHED_RR prio 20, CLOCK_MONOTONIC TIMER_ABSTIME + pause spin):
 *   Locks to Thread 2's vblank PLL (alpha=0.03, beta=0.00022, 2000 us wake reserve) + Dynamic
 *   VRR Frequency Follower (automatically tracks live VRR refresh shifts 48..240 Hz without
 *   p_nom clamp lockup) + FX2LP Timer-2 Z crystal auto-trim (crystal_n >= 90, 0.015 Hz, 8 s
 *   cooldown) + 266.21 cmd_tim-last 0x140D invariant + physical pyramid button/wheel 10 Hz poll.
 */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GL/gl.h>
#include <jni.h>
#include <libusb.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Core GL 3.3 function pointers loaded dynamically via eglGetProcAddress */
typedef GLsync (*pfn_glFenceSync)(GLenum, GLbitfield);
typedef GLenum (*pfn_glClientWaitSync)(GLsync, GLbitfield, GLuint64);
typedef void   (*pfn_glDeleteSync)(GLsync);
typedef void   (*pfn_glBindFramebuffer)(GLenum, GLuint);
typedef void   (*pfn_glGenFramebuffers)(GLsizei, GLuint *);
typedef void   (*pfn_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void   (*pfn_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLuint (*pfn_glCreateShader)(GLenum);
typedef void   (*pfn_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void   (*pfn_glCompileShader)(GLuint);
typedef void   (*pfn_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void   (*pfn_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void   (*pfn_glDeleteShader)(GLuint);
typedef GLuint (*pfn_glCreateProgram)(void);
typedef void   (*pfn_glAttachShader)(GLuint, GLuint);
typedef void   (*pfn_glLinkProgram)(GLuint);
typedef void   (*pfn_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void   (*pfn_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void   (*pfn_glDeleteProgram)(GLuint);
typedef void   (*pfn_glUseProgram)(GLuint);
typedef GLint  (*pfn_glGetUniformLocation)(GLuint, const GLchar *);
typedef void   (*pfn_glUniform1i)(GLint, GLint);
typedef void   (*pfn_glUniform1f)(GLint, GLfloat);
typedef void   (*pfn_glActiveTexture)(GLenum);
typedef void   (*pfn_glGenVertexArrays)(GLsizei, GLuint *);
typedef void   (*pfn_glBindVertexArray)(GLuint);
typedef void   (*pfn_glDeleteVertexArrays)(GLsizei, const GLuint *);
typedef void   (*pfn_glGenSamplers)(GLsizei, GLuint *);
typedef void   (*pfn_glDeleteSamplers)(GLsizei, const GLuint *);
typedef void   (*pfn_glSamplerParameteri)(GLuint, GLenum, GLint);
typedef void   (*pfn_glBindSampler)(GLuint, GLuint);

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER                0x8D40
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER           0x8CA9
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0          0x8CE0
#endif
#ifndef GL_SYNC_GPU_COMMANDS_COMPLETE
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#endif
#ifndef GL_ALREADY_SIGNALED
#define GL_ALREADY_SIGNALED           0x911A
#endif
#ifndef GL_CONDITION_SATISFIED
#define GL_CONDITION_SATISFIED        0x911C
#endif
#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER              0x8B31
#endif
#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER            0x8B30
#endif
#ifndef GL_COMPILE_STATUS
#define GL_COMPILE_STATUS             0x8B81
#endif
#ifndef GL_LINK_STATUS
#define GL_LINK_STATUS                0x8B82
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0                   0x84C0
#endif
#ifndef GL_TEXTURE1
#define GL_TEXTURE1                   0x84C1
#endif
#ifndef GL_TEXTURE2
#define GL_TEXTURE2                   0x84C2
#endif
#ifndef GL_TEXTURE3
#define GL_TEXTURE3                   0x84C3
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE              0x812F
#endif
#ifndef GL_CONTEXT_FLAGS
#define GL_CONTEXT_FLAGS              0x821E
#endif
#ifndef GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT
#define GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT 0x00000001
#endif
#ifndef GL_CONTEXT_FLAG_DEBUG_BIT
#define GL_CONTEXT_FLAG_DEBUG_BIT              0x00000002
#endif
#ifndef GL_CONTEXT_FLAG_NO_ERROR_BIT_KHR
#define GL_CONTEXT_FLAG_NO_ERROR_BIT_KHR       0x00000008
#endif
#ifndef EGL_CONTEXT_OPENGL_NO_ERROR_KHR
#define EGL_CONTEXT_OPENGL_NO_ERROR_KHR        0x31B3
#endif

static pfn_glFenceSync            p_glFenceSync;
static pfn_glClientWaitSync       p_glClientWaitSync;
static pfn_glDeleteSync           p_glDeleteSync;
static pfn_glBindFramebuffer      p_glBindFramebuffer;
static pfn_glGenFramebuffers      p_glGenFramebuffers;
static pfn_glDeleteFramebuffers   p_glDeleteFramebuffers;
static pfn_glFramebufferTexture2D p_glFramebufferTexture2D;
static pfn_glCreateShader         p_glCreateShader;
static pfn_glShaderSource         p_glShaderSource;
static pfn_glCompileShader        p_glCompileShader;
static pfn_glGetShaderiv          p_glGetShaderiv;
static pfn_glGetShaderInfoLog     p_glGetShaderInfoLog;
static pfn_glDeleteShader         p_glDeleteShader;
static pfn_glCreateProgram        p_glCreateProgram;
static pfn_glAttachShader         p_glAttachShader;
static pfn_glLinkProgram          p_glLinkProgram;
static pfn_glGetProgramiv         p_glGetProgramiv;
static pfn_glGetProgramInfoLog    p_glGetProgramInfoLog;
static pfn_glDeleteProgram        p_glDeleteProgram;
static pfn_glUseProgram           p_glUseProgram;
static pfn_glGetUniformLocation   p_glGetUniformLocation;
static pfn_glUniform1i            p_glUniform1i;
static pfn_glUniform1f            p_glUniform1f;
static pfn_glActiveTexture        p_glActiveTexture;
static pfn_glGenVertexArrays      p_glGenVertexArrays;
static pfn_glBindVertexArray      p_glBindVertexArray;
static pfn_glDeleteVertexArrays   p_glDeleteVertexArrays;
static pfn_glGenSamplers          p_glGenSamplers;
static pfn_glDeleteSamplers       p_glDeleteSamplers;
static pfn_glSamplerParameteri    p_glSamplerParameteri;
static pfn_glBindSampler          p_glBindSampler;

static int load_gl_procs(void)
{
	if (p_glFenceSync && p_glCreateProgram && p_glBindSampler) return 1;
	p_glFenceSync            = (pfn_glFenceSync)eglGetProcAddress("glFenceSync");
	p_glClientWaitSync       = (pfn_glClientWaitSync)eglGetProcAddress("glClientWaitSync");
	p_glDeleteSync           = (pfn_glDeleteSync)eglGetProcAddress("glDeleteSync");
	p_glBindFramebuffer      = (pfn_glBindFramebuffer)eglGetProcAddress("glBindFramebuffer");
	p_glGenFramebuffers      = (pfn_glGenFramebuffers)eglGetProcAddress("glGenFramebuffers");
	p_glDeleteFramebuffers   = (pfn_glDeleteFramebuffers)eglGetProcAddress("glDeleteFramebuffers");
	p_glFramebufferTexture2D = (pfn_glFramebufferTexture2D)eglGetProcAddress("glFramebufferTexture2D");
	p_glCreateShader         = (pfn_glCreateShader)eglGetProcAddress("glCreateShader");
	p_glShaderSource         = (pfn_glShaderSource)eglGetProcAddress("glShaderSource");
	p_glCompileShader        = (pfn_glCompileShader)eglGetProcAddress("glCompileShader");
	p_glGetShaderiv          = (pfn_glGetShaderiv)eglGetProcAddress("glGetShaderiv");
	p_glGetShaderInfoLog     = (pfn_glGetShaderInfoLog)eglGetProcAddress("glGetShaderInfoLog");
	p_glDeleteShader         = (pfn_glDeleteShader)eglGetProcAddress("glDeleteShader");
	p_glCreateProgram        = (pfn_glCreateProgram)eglGetProcAddress("glCreateProgram");
	p_glAttachShader         = (pfn_glAttachShader)eglGetProcAddress("glAttachShader");
	p_glLinkProgram          = (pfn_glLinkProgram)eglGetProcAddress("glLinkProgram");
	p_glGetProgramiv         = (pfn_glGetProgramiv)eglGetProcAddress("glGetProgramiv");
	p_glGetProgramInfoLog    = (pfn_glGetProgramInfoLog)eglGetProcAddress("glGetProgramInfoLog");
	p_glDeleteProgram        = (pfn_glDeleteProgram)eglGetProcAddress("glDeleteProgram");
	p_glUseProgram           = (pfn_glUseProgram)eglGetProcAddress("glUseProgram");
	p_glGetUniformLocation   = (pfn_glGetUniformLocation)eglGetProcAddress("glGetUniformLocation");
	p_glUniform1i            = (pfn_glUniform1i)eglGetProcAddress("glUniform1i");
	p_glUniform1f            = (pfn_glUniform1f)eglGetProcAddress("glUniform1f");
	p_glActiveTexture        = (pfn_glActiveTexture)eglGetProcAddress("glActiveTexture");
	p_glGenVertexArrays      = (pfn_glGenVertexArrays)eglGetProcAddress("glGenVertexArrays");
	p_glBindVertexArray      = (pfn_glBindVertexArray)eglGetProcAddress("glBindVertexArray");
	p_glDeleteVertexArrays   = (pfn_glDeleteVertexArrays)eglGetProcAddress("glDeleteVertexArrays");
	p_glGenSamplers          = (pfn_glGenSamplers)eglGetProcAddress("glGenSamplers");
	p_glDeleteSamplers       = (pfn_glDeleteSamplers)eglGetProcAddress("glDeleteSamplers");
	p_glSamplerParameteri    = (pfn_glSamplerParameteri)eglGetProcAddress("glSamplerParameteri");
	p_glBindSampler          = (pfn_glBindSampler)eglGetProcAddress("glBindSampler");
	return p_glFenceSync && p_glClientWaitSync && p_glDeleteSync &&
	       p_glBindFramebuffer && p_glGenFramebuffers && p_glDeleteFramebuffers &&
	       p_glFramebufferTexture2D &&
	       p_glCreateShader && p_glShaderSource && p_glCompileShader &&
	       p_glGetShaderiv && p_glGetShaderInfoLog && p_glDeleteShader &&
	       p_glCreateProgram && p_glAttachShader && p_glLinkProgram &&
	       p_glGetProgramiv && p_glGetProgramInfoLog && p_glDeleteProgram &&
	       p_glUseProgram && p_glGetUniformLocation && p_glUniform1i && p_glUniform1f &&
	       p_glActiveTexture && p_glGenVertexArrays && p_glBindVertexArray &&
	       p_glDeleteVertexArrays && p_glGenSamplers && p_glDeleteSamplers &&
	       p_glSamplerParameteri && p_glBindSampler;
}

/* Core 3.3 Fullscreen Triangle Vertex Shader (zero VBO, upright RenderPearl UVs) */
static const char *STEREO_VS_SRC =
	"#version 330 core\n"
	"out vec2 v_uv;\n"
	"void main() {\n"
	"    vec2 p = vec2((gl_VertexID & 1) << 2, (gl_VertexID & 2) << 1) - 1.0;\n"
	"    v_uv = p * 0.5 + 0.5;\n"
	"    gl_Position = vec4(p, 0.0, 1.0);\n"
	"}\n";

/* Core 3.3 Col-Shut1px / Col-Shut2px / Full-Shut + Per-Eye Depth-Synced Crosstalk & Depth View Shader */
static const char *STEREO_FS_SRC =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec4 fragColor;\n"
	"uniform sampler2D u_tex_self;\n"
	"uniform sampler2D u_tex_other;\n"
	"uniform sampler2D u_depth_self;\n"
	"uniform sampler2D u_depth_other;\n"
	"uniform int u_seq_eye;\n"
	"uniform int u_disp_eye;\n"
	"uniform int u_col_mode;\n"
	"uniform int u_cal_card;\n"
	"uniform int u_has_depth;\n"
	"uniform int u_depth_view;\n"
	"uniform float u_xtalk;\n"
	"\n"
	"vec3 srgb_to_lin(vec3 c) {\n"
	"    bvec3 lo = lessThanEqual(c, vec3(0.04045));\n"
	"    return mix(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, lo);\n"
	"}\n"
	"\n"
	"vec3 lin_to_srgb(vec3 c) {\n"
	"    c = clamp(c, 0.0, 1.0);\n"
	"    bvec3 lo = lessThanEqual(c, vec3(0.0031308));\n"
	"    return mix(1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, c * 12.92, lo);\n"
	"}\n"
	"\n"
	"vec3 cancel_xtalk(vec3 cSelf, vec3 cOther, float g) {\n"
	"    if (g <= 1e-4) return cSelf;\n"
	"    float gc = clamp(g, 0.0, 0.18);\n"
	"    float b = gc / (1.0 - gc);\n"
	"    vec3 sLin = mix(vec3(b), vec3(1.0), srgb_to_lin(cSelf));\n"
	"    vec3 oLin = mix(vec3(b), vec3(1.0), srgb_to_lin(cOther));\n"
	"    vec3 comp = ((1.0 - gc) * sLin - gc * oLin) / max(1e-4, 1.0 - 2.0 * gc);\n"
	"    return lin_to_srgb(comp);\n"
	"}\n"
	"\n"
	"void main() {\n"
	"    if (u_col_mode < 2) {\n"
	"        int px = int(gl_FragCoord.x);\n"
	"        int colBit = (px >> u_col_mode) & 1;\n"
	"        if (colBit != u_seq_eye) {\n"
	"            fragColor = vec4(0.0, 0.0, 0.0, 1.0);\n"
	"            return;\n"
	"        }\n"
	"    }\n"
	"    if (u_cal_card != 0) {\n"
	"        vec2 p = vec2(v_uv.x, 1.0 - v_uv.y);\n"
	"        vec3 col = vec3(0.03, 0.03, 0.04);\n"
	"        if ((abs(p.x - 0.5) < 0.002 && abs(p.y - 0.5) < 0.05) ||\n"
	"            (abs(p.y - 0.5) < 0.003 && abs(p.x - 0.5) < 0.03)) {\n"
	"            col = vec3(0.0, 0.85, 0.35);\n"
	"        }\n"
	"        if (u_disp_eye == 0) {\n"
	"            bool stem = (p.x >= 0.22 && p.x <= 0.26 && p.y >= 0.34 && p.y <= 0.66);\n"
	"            bool foot = (p.x >= 0.22 && p.x <= 0.36 && p.y >= 0.60 && p.y <= 0.66);\n"
	"            if (stem || foot) col = vec3(0.95);\n"
	"            if (p.x >= 0.08 && p.x <= 0.19 && p.y >= 0.38 && p.y <= 0.62) {\n"
	"                int bar = int(floor((p.x - 0.08) * 60.0)) & 1;\n"
	"                col = (bar == 0) ? vec3(0.95) : vec3(0.0);\n"
	"            }\n"
	"        } else {\n"
	"            bool stem = (p.x >= 0.64 && p.x <= 0.68 && p.y >= 0.34 && p.y <= 0.66);\n"
	"            bool topb = (p.x >= 0.64 && p.x <= 0.77 && p.y >= 0.34 && p.y <= 0.39);\n"
	"            bool midb = (p.x >= 0.64 && p.x <= 0.77 && p.y >= 0.48 && p.y <= 0.53);\n"
	"            bool rbar = (p.x >= 0.73 && p.x <= 0.77 && p.y >= 0.34 && p.y <= 0.53);\n"
	"            float dx = p.x - 0.68;\n"
	"            float dy = p.y - 0.50;\n"
	"            bool leg = (p.y >= 0.50 && p.y <= 0.66 && abs(dx - 0.55 * dy) < 0.022);\n"
	"            if (stem || topb || midb || rbar || leg) col = vec3(0.95);\n"
	"            if (p.x >= 0.81 && p.x <= 0.92 && p.y >= 0.38 && p.y <= 0.62) {\n"
	"                int bar = int(floor((p.x - 0.81) * 60.0)) & 1;\n"
	"                col = (bar == 0) ? vec3(0.95) : vec3(0.0);\n"
	"            }\n"
	"        }\n"
	"        fragColor = vec4(col, 1.0);\n"
	"        return;\n"
	"    }\n"
	"    if (u_depth_view != 0 && u_has_depth != 0) {\n"
	"        float dSelf  = textureLod(u_depth_self,  v_uv, 0.0).r;\n"
	"        float dOther = textureLod(u_depth_other, v_uv, 0.0).r;\n"
	"        /* Reversed-Z (near=1.0, far=0.0) logarithmic depth visualization + eye-parity tint */\n"
	"        float v = clamp(pow(clamp(dSelf, 0.0, 1.0), 0.35), 0.0, 1.0);\n"
	"        float diff = clamp(abs(dSelf - dOther) * 16.0, 0.0, 1.0);\n"
	"        vec3 tint = (u_disp_eye == 0) ? vec3(0.85, 1.0, 0.90) : vec3(0.90, 0.92, 1.0);\n"
	"        fragColor = vec4(v * tint + vec3(diff * 0.25, 0.0, 0.0), 1.0);\n"
	"        return;\n"
	"    }\n"
	"    vec3 cSelf  = textureLod(u_tex_self,  v_uv, 0.0).rgb;\n"
	"    vec3 cOther = textureLod(u_tex_other, v_uv, 0.0).rgb;\n"
	"    float effXt = u_xtalk;\n"
	"    if (effXt > 1e-4 && u_has_depth != 0) {\n"
	"        float dSelf  = textureLod(u_depth_self,  v_uv, 0.0).r;\n"
	"        float dOther = textureLod(u_depth_other, v_uv, 0.0).r;\n"
	"        /* Depth-synced modulation: boost cancel at high-disparity depth edges, calm flat sky */\n"
	"        float edge = clamp(abs(dSelf - dOther) * 12.0, 0.0, 1.0);\n"
	"        effXt = clamp(effXt * (0.65 + 0.55 * edge), 0.0, 0.18);\n"
	"    }\n"
	"    fragColor = vec4(cancel_xtalk(cSelf, cOther, effXt), 1.0);\n"
	"}\n";

typedef struct {
	GLuint prog;
	GLuint vao;
	GLuint samp_nearest;
	GLuint samp_linear;
	GLint loc_tex_self;
	GLint loc_tex_other;
	GLint loc_depth_self;
	GLint loc_depth_other;
	GLint loc_seq_eye;
	GLint loc_disp_eye;
	GLint loc_col_mode;
	GLint loc_cal_card;
	GLint loc_has_depth;
	GLint loc_depth_view;
	GLint loc_xtalk;
} stereo_gl_pipe;

static GLuint compile_shader_stage(GLenum stage, const char *src)
{
	GLuint s = p_glCreateShader(stage);
	if (!s) return 0;
	p_glShaderSource(s, 1, &src, NULL);
	p_glCompileShader(s);
	GLint ok = 0;
	p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		GLsizei n = 0;
		p_glGetShaderInfoLog(s, (GLsizei)sizeof log - 1, &n, log);
		log[n] = '\0';
		fprintf(stderr, "[nv3d_mc] shader compile error (0x%x): %s\n", (unsigned)stage, log);
		p_glDeleteShader(s);
		return 0;
	}
	return s;
}

static int stereo_gl_pipe_init(stereo_gl_pipe *gp)
{
	memset(gp, 0, sizeof *gp);
	GLuint vs = compile_shader_stage(GL_VERTEX_SHADER, STEREO_VS_SRC);
	if (!vs) return 0;
	GLuint fs = compile_shader_stage(GL_FRAGMENT_SHADER, STEREO_FS_SRC);
	if (!fs) { p_glDeleteShader(vs); return 0; }

	GLuint prog = p_glCreateProgram();
	p_glAttachShader(prog, vs);
	p_glAttachShader(prog, fs);
	p_glLinkProgram(prog);
	p_glDeleteShader(vs);
	p_glDeleteShader(fs);

	GLint ok = 0;
	p_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[512];
		GLsizei n = 0;
		p_glGetProgramInfoLog(prog, (GLsizei)sizeof log - 1, &n, log);
		log[n] = '\0';
		fprintf(stderr, "[nv3d_mc] program link error: %s\n", log);
		p_glDeleteProgram(prog);
		return 0;
	}

	gp->prog            = prog;
	gp->loc_tex_self    = p_glGetUniformLocation(prog, "u_tex_self");
	gp->loc_tex_other   = p_glGetUniformLocation(prog, "u_tex_other");
	gp->loc_depth_self  = p_glGetUniformLocation(prog, "u_depth_self");
	gp->loc_depth_other = p_glGetUniformLocation(prog, "u_depth_other");
	gp->loc_seq_eye     = p_glGetUniformLocation(prog, "u_seq_eye");
	gp->loc_disp_eye    = p_glGetUniformLocation(prog, "u_disp_eye");
	gp->loc_col_mode    = p_glGetUniformLocation(prog, "u_col_mode");
	gp->loc_cal_card    = p_glGetUniformLocation(prog, "u_cal_card");
	gp->loc_has_depth   = p_glGetUniformLocation(prog, "u_has_depth");
	gp->loc_depth_view  = p_glGetUniformLocation(prog, "u_depth_view");
	gp->loc_xtalk       = p_glGetUniformLocation(prog, "u_xtalk");

	p_glGenVertexArrays(1, &gp->vao);
	p_glGenSamplers(1, &gp->samp_nearest);
	p_glGenSamplers(1, &gp->samp_linear);

	p_glSamplerParameteri(gp->samp_nearest, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	p_glSamplerParameteri(gp->samp_nearest, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	p_glSamplerParameteri(gp->samp_nearest, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	p_glSamplerParameteri(gp->samp_nearest, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	p_glSamplerParameteri(gp->samp_linear, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	p_glSamplerParameteri(gp->samp_linear, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	p_glSamplerParameteri(gp->samp_linear, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	p_glSamplerParameteri(gp->samp_linear, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	p_glUseProgram(prog);
	p_glUniform1i(gp->loc_tex_self, 0);
	p_glUniform1i(gp->loc_tex_other, 1);
	p_glUniform1i(gp->loc_depth_self, 2);
	p_glUniform1i(gp->loc_depth_other, 3);
	p_glUseProgram(0);
	return 1;
}

static void stereo_gl_pipe_destroy(stereo_gl_pipe *gp)
{
	if (gp->samp_nearest) p_glDeleteSamplers(1, &gp->samp_nearest);
	if (gp->samp_linear)  p_glDeleteSamplers(1, &gp->samp_linear);
	if (gp->vao)          p_glDeleteVertexArrays(1, &gp->vao);
	if (gp->prog)         p_glDeleteProgram(gp->prog);
	memset(gp, 0, sizeof *gp);
}

static void stereo_gl_pipe_draw(const stereo_gl_pipe *gp,
                                GLuint tex_self, GLuint tex_other,
                                GLuint depth_self, GLuint depth_other,
                                int nearest, int seq_eye, int disp_eye,
                                int col_mode, int cal_card, int depth_view, float xtalk)
{
	int has_depth = (depth_self != 0u && depth_other != 0u) ? 1 : 0;
	p_glUseProgram(gp->prog);
	p_glBindVertexArray(gp->vao);
	p_glUniform1i(gp->loc_seq_eye, seq_eye & 1);
	p_glUniform1i(gp->loc_disp_eye, disp_eye & 1);
	p_glUniform1i(gp->loc_col_mode, col_mode);
	p_glUniform1i(gp->loc_cal_card, cal_card ? 1 : 0);
	p_glUniform1i(gp->loc_has_depth, has_depth);
	p_glUniform1i(gp->loc_depth_view, depth_view ? 1 : 0);
	p_glUniform1f(gp->loc_xtalk, xtalk);

	GLuint samp = nearest ? gp->samp_nearest : gp->samp_linear;
	p_glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, cal_card ? 0u : tex_self);
	p_glBindSampler(0, samp);
	p_glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, cal_card ? 0u : tex_other);
	p_glBindSampler(1, samp);
	p_glActiveTexture(GL_TEXTURE2);
	glBindTexture(GL_TEXTURE_2D, (cal_card || !has_depth) ? 0u : depth_self);
	p_glBindSampler(2, gp->samp_nearest);
	p_glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D, (cal_card || !has_depth) ? 0u : depth_other);
	p_glBindSampler(3, gp->samp_nearest);

	glDrawArrays(GL_TRIANGLES, 0, 3);
}

enum {
	NVST_VID        = 0x0955,
	NVST_PID_BOOT   = 0x7003,
	NVST_PID_RUN    = 0x0007,
	NVST_EP_EYE     = 0x01,
	NVST_EP_CMD     = 0x02,
	NVST_EP_READ    = 0x04,
	NVST_CMD_WR     = 0x01,
	NVST_CMD_RD     = 0x02,
	NVST_CMD_CLR    = 0x40,
	NVST_CMD_EYE    = 0xAA,

	NV3D_SEQ_HOLD2  = 0,
	NV3D_SEQ_BFI    = 1,
	NV3D_SEQ_ALT    = 2,
	NV3D_SEQ_AUTO   = 3,

	NV3D_COL_1PX    = 0,
	NV3D_COL_2PX    = 1,
	NV3D_COL_FULL   = 2,

	NV3D_VRR_VSYNC     = 0,
	NV3D_VRR_LOCKED    = 1,
	NV3D_VRR_FALLBACK  = 2,
	NV3D_VRR_PROBING   = 3,

	CYCLE_HOLD2     = 4u,
	CYCLE_BFI       = 4u,
	CYCLE_ALT       = 2u
};

/* Disassembled FX2LP 8051 timing constants (microseconds) */
static const double NV_MIN_SHUTTER_US     = 250.0;
static const double NV_BOUNDARY_MARGIN_US = 1000.0;
static const double NV_DELAY_MIN_US       = 300.0;
static const double NV_SEQ_GUARD_US       = 1000.0;
static const double NV_LOCK_BIAS_US       = 6.0;
/* Empirically verified on user's P1431 glasses: 90.00 Hz locks across 5,417 frames; 60 Hz Hold-2 drops */
static const double NV_P1431_MIN_HZ       = 85.0;

/* Local-anchor critically damped Type-II PLL gains (zeta = 1.01) */
static const double PLL_ALPHA      = 0.03;
static const double PLL_BETA       = 0.00022;
static const double PLL_OUTLIER_US = 2200.0;

typedef struct {
	uint8_t div;
	uint8_t cycle;
	uint8_t trig_off;
	uint8_t eye_mask;
	uint8_t blk_mask;
	const char *name;
} seq_desc;

static const seq_desc SEQ_TAB[3] = {
	{ 2u, CYCLE_HOLD2, 1u, 0x0Cu, 0x00u, "Hold-2" },
	{ 2u, CYCLE_BFI,   0u, 0x04u, 0x0Au, "BFI"    },
	{ 1u, CYCLE_ALT,   0u, 0x02u, 0x00u, "Alt"    }
};

_Static_assert((sizeof SEQ_TAB / sizeof SEQ_TAB[0]) == 3, "SEQ_TAB must have 3 concrete modes");
_Static_assert((CYCLE_HOLD2 & (CYCLE_HOLD2 - 1u)) == 0u, "HOLD2 cycle must be power of 2");
_Static_assert((CYCLE_BFI   & (CYCLE_BFI   - 1u)) == 0u, "BFI cycle must be power of 2");
_Static_assert((CYCLE_ALT   & (CYCLE_ALT   - 1u)) == 0u, "ALT cycle must be power of 2");

typedef struct nv3d_ctx {
	/* USB emitter (may be NULL in software-only mode, still runs decoupled presenter!) */
	libusb_context *ctx;
	libusb_device_handle *dev;
	pthread_t thr;
	int thr_started;
	pthread_mutex_t mtx;
	pthread_cond_t cv;
	int die;

	/* Requested emitter config */
	int want_enabled;
	int cfg_dirty;
	int reacquire_req;
	int req_seq;
	double req_disp_hz;
	double req_emit_override_hz;
	double req_poll_hz;    /* 0 = 1:1 un-decimated, 30..60 = decimated USB 0xAA sync poll (poll_div >= 2) */
	double req_phase_us;
	double req_shutter_us;

	/* Active hardware emitter state */
	int hw_initialized;
	int hw_enabled;
	int hw_seq;
	double hw_emit_hz;
	int hw_poll_div;
	double hw_usb_poll_hz;
	double eff_shutter_us;
	double boundary_us;
	int parity_flip;
	int harmonic_lock;
	int p1431_in_spec;
	int hw_poll_ok;
	int want_hw_poll;      /* 0 = disabled (default, prevents phantom button/wheel off-toggles), 1 = opt-in */

	/* Physical pyramid hardware inputs */
	int32_t acc_wheel;
	int32_t acc_pressed_wheel;
	int32_t acc_button_presses;

	/* Local-anchor Type-II PLL + Dynamic VRR Frequency Follower + monitor crystal span estimator */
	int pll_locked;
	int64_t k_ref;
	double t_ref_us;
	double disp_period_us;
	double track_nom_period_us;  /* Tracks realized VRR rate so PLL clamp never fights live VRR shifts */
	int64_t last_drawn_k;
	double prev_raw_swap_us;
	double vrr_dt_ema_us;
	int vrr_rate_cnt;
	double crystal_t0_us;
	int64_t crystal_k0;
	uint64_t crystal_n;
	double crystal_period_us;
	double last_z_trim_us;
	int step_cnt;
	double step_err_us;

	int64_t ov_k;
	double ov_t0_us;

	/* Emitter telemetry */
	uint64_t sent;
	uint64_t errs;
	uint64_t reacquires;
	double send_us_acc;
	uint64_t send_us_n;
	double jitter_sq_ema;

	/* ---- Decoupled Native C VRR-Wired EGL Present Thread ---- */
	pthread_mutex_t pres_mtx;
	pthread_t pres_thr;
	int pres_attached;
	int pres_stop;
	int pres_shader_ok;
	EGLDisplay egl_dpy;
	EGLSurface egl_win_surf;
	EGLSurface egl_dummy_surf;
	EGLContext egl_game_ctx;
	EGLContext egl_pres_ctx;

	/* VRR Pacing & Auto-Probe Control (protected by pres_mtx) */
	double req_vrr_hz;     /* 0 = unthrottled VSync/VRR max, 30..180 = VRR-paced display+IR Hz */
	int req_vrr_force;     /* 0 = smart probe + windowed fallback, 1 = force VRR pace unconditionally */
	int vrr_state;         /* NV3D_VRR_* */
	int vrr_reprobe_req;   /* Triggered on F11 fullscreen toggle, resize, or target change */
	int is_fullscreen;

	/* Published triple-buffered stereo color+depth pair (written by Render thread, latched by Present thread) */
	GLuint pub_tex[2];
	GLuint pub_depth[2];
	int pub_w, pub_h;
	GLsync pub_fence;
	uint64_t pub_gen;

	/* Ready pair (fence signaled, awaiting Eye-0 boundary latch) */
	GLuint ready_tex[2];
	GLuint ready_depth[2];
	int ready_w, ready_h;
	int ready_valid;

	/* Active front pair currently presented at 120.00 Hz (60.00 Hz/eye) */
	GLuint front_tex[2];
	GLuint front_depth[2];
	int front_w, front_h;
	int front_valid;

	/* Presentation render options */
	int pres_swap_eyes;
	int pres_cal_card;
	int pres_col_mode;
	int pres_depth_view;
	float pres_xtalk;

	/* Decoupled presenter telemetry */
	double pres_meas_hz;
	double pres_max_dt_ms;
	uint64_t pres_swaps;
	uint64_t pres_gl_errs;
} nv3d_ctx;

static inline int resolve_seq(int req_seq, double disp_hz)
{
	if (req_seq == NV3D_SEQ_AUTO) {
		return (disp_hz > 185.0) ? NV3D_SEQ_BFI : NV3D_SEQ_ALT;
	}
	return (req_seq >= NV3D_SEQ_HOLD2 && req_seq <= NV3D_SEQ_ALT) ? req_seq : NV3D_SEQ_ALT;
}

static inline int clamp_col_mode(int m)
{
	return (m >= NV3D_COL_1PX && m <= NV3D_COL_FULL) ? m : NV3D_COL_1PX;
}

static inline float clamp_xtalk(float g)
{
	if (!(g >= 0.0f)) return 0.0f;
	if (g > 0.18f) return 0.18f;
	return g;
}

static inline int64_t floor_div_i64(int64_t a, int64_t b)
{
	int64_t q = a / b;
	int64_t r = a % b;
	return q - (int64_t)((r != 0) & ((a ^ b) < 0));
}

static inline int64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static inline double now_us(void)
{
	return (double)now_ns() * 1e-3;
}

static inline double wrap_phase(double v, double mod)
{
	double r = fmod(v, mod);
	return r < 0.0 ? r + mod : r;
}

static inline double band_corr_us(double emit_hz)
{
	double p = 1e6 / emit_hz;
	return p > 9523.75 ? 91.0 : (p > 8695.6 ? 66.0 : 53.5);
}

static inline uint32_t nv_timer(double us, double mhz)
{
	return (uint32_t)(int32_t)llround(1.0 - us * mhz);
}

static inline void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void compute_schedule(double emit_hz, double phase_us,
                             double *out_boundary, double *out_x, double *out_open)
{
	double p = 1e6 / emit_hz;
	double bc = band_corr_us(emit_hz);
	double ph = wrap_phase(phase_us, p);
	double lo = NV_BOUNDARY_MARGIN_US;
	double hi = p - NV_BOUNDARY_MARGIN_US;
	double x = NV_DELAY_MIN_US;
	double boundary = wrap_phase(ph - (x + bc) + NV_LOCK_BIAS_US, p);
	if (boundary > hi) {
		x += boundary - hi;
		boundary = hi;
	} else if (boundary < lo) {
		x += boundary + p - hi;
		boundary = hi;
	}
	*out_boundary = boundary;
	*out_x = x;
	*out_open = boundary - NV_LOCK_BIAS_US + x + bc;
}

static int bulk_out(libusb_device_handle *h, uint8_t ep, const uint8_t *buf, int len, unsigned timeout_ms)
{
	int sent = 0;
	int rc = libusb_bulk_transfer(h, (unsigned char)(ep | LIBUSB_ENDPOINT_OUT),
	                              (unsigned char *)(uintptr_t)buf, len, &sent, timeout_ms);
	if (rc != 0 || sent != len) return rc ? rc : LIBUSB_ERROR_IO;
	return 0;
}

static int bulk_in(libusb_device_handle *h, uint8_t ep, uint8_t *buf, int len, unsigned timeout_ms)
{
	int got = 0;
	int rc = libusb_bulk_transfer(h, (unsigned char)(ep | LIBUSB_ENDPOINT_IN),
	                              buf, len, &got, timeout_ms);
	if (rc != 0 || got != len) return rc ? rc : LIBUSB_ERROR_IO;
	return 0;
}

static int get_num_endpoints(libusb_device_handle *h)
{
	struct libusb_config_descriptor *cfg = NULL;
	int rc = libusb_get_active_config_descriptor(libusb_get_device(h), &cfg);
	if (rc < 0) rc = libusb_get_config_descriptor(libusb_get_device(h), 0, &cfg);
	if (rc < 0 || !cfg) return -1;
	int n = (cfg->bNumInterfaces > 0 && cfg->interface[0].num_altsetting > 0)
	        ? cfg->interface[0].altsetting[0].bNumEndpoints : 0;
	libusb_free_config_descriptor(cfg);
	return n;
}

static int upload_firmware(libusb_device_handle *h, const char *fw_path)
{
	FILE *f = fopen(fw_path, "rb");
	if (!f) { fprintf(stderr, "[nv3d_mc] cannot open firmware: %s\n", fw_path); return -1; }
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 16 || sz > 65536) { fclose(f); return -1; }
	uint8_t *raw = malloc((size_t)sz);
	if (!raw) { fclose(f); return -1; }
	if (fread(raw, 1, (size_t)sz, f) != (size_t)sz) { free(raw); fclose(f); return -1; }
	fclose(f);

	size_t off = 0;
	int nblk = 0;
	uint16_t a_first = 0, a_last = 0;
	uint8_t b_first = 0xFF, b_last = 0xFF;
	while (off < (size_t)sz) {
		if ((size_t)sz - off < 4) { free(raw); return -2; }
		unsigned len = ((unsigned)raw[off] << 8) | raw[off + 1];
		unsigned addr = ((unsigned)raw[off + 2] << 8) | raw[off + 3];
		off += 4;
		if (!len || len > 4096 || len > (size_t)sz - off) { free(raw); return -2; }
		int is_cpucs = (addr == 0xE600 && len == 1);
		int is_ram = (addr < 0x4000 && addr + len <= 0x4000);
		if (!is_cpucs && !is_ram) { free(raw); return -2; }
		if (nblk == 0) { a_first = (uint16_t)addr; b_first = raw[off]; }
		a_last = (uint16_t)addr; b_last = raw[off];
		off += len;
		nblk++;
	}
	if (nblk < 3 || a_first != 0xE600 || b_first != 1 || a_last != 0xE600 || b_last != 0) {
		free(raw);
		return -2;
	}
	off = 0;
	while (off < (size_t)sz) {
		uint16_t len = (uint16_t)(((unsigned)raw[off] << 8) | raw[off + 1]);
		uint16_t addr = (uint16_t)(((unsigned)raw[off + 2] << 8) | raw[off + 3]);
		off += 4;
		int rc = libusb_control_transfer(h, 0x40, 0xA0, addr, 0, raw + off, len, 500);
		if (rc != (int)len) { free(raw); return -3; }
		off += len;
	}
	free(raw);
	return nblk;
}

/* 266.21 FIRMWARE INVARIANT: cmd_tim (28 B) MUST be written LAST after 0x1C/0x1E/0x1B */
static int hw_apply_timing(nv3d_ctx *nv, double emit_hz, double phase_us, double shutter_us, int full_init)
{
	double p = 1e6 / emit_hz;
	double boundary = 0.0, x = 0.0, open_after = 0.0;
	compute_schedule(emit_hz, phase_us, &boundary, &x, &open_after);

	double max_sh = p - x - band_corr_us(emit_hz) - NV_SEQ_GUARD_US;
	if (max_sh < NV_MIN_SHUTTER_US) max_sh = NV_MIN_SHUTTER_US;
	double eff_sh = shutter_us;
	if (eff_sh < NV_MIN_SHUTTER_US) eff_sh = NV_MIN_SHUTTER_US;
	if (eff_sh > max_sh) eff_sh = max_sh;

	if (full_init) {
		uint8_t cmd_1c[6] = {NVST_CMD_WR, 0x1C, 0x02, 0x00, 0x02, 0x00};
		uint16_t timeout = (uint16_t)llround(emit_hz * 4.0);
		if (timeout < 120u) timeout = 120u;
		uint8_t cmd_to[6] = {NVST_CMD_WR, 0x1E, 0x02, 0x00, (uint8_t)(timeout & 0xFFu), (uint8_t)(timeout >> 8)};
		uint8_t cmd_en[5] = {NVST_CMD_WR, 0x1B, 0x01, 0x00, 0x07};
		if (bulk_out(nv->dev, NVST_EP_CMD, cmd_1c, sizeof cmd_1c, 30) ||
		    bulk_out(nv->dev, NVST_EP_CMD, cmd_to, sizeof cmd_to, 30) ||
		    bulk_out(nv->dev, NVST_EP_CMD, cmd_en, sizeof cmd_en, 30))
			return -1;
	}

	uint8_t cmd_tim[28];
	cmd_tim[0] = NVST_CMD_WR;
	cmd_tim[1] = 0x00;
	cmd_tim[2] = 0x18;
	cmd_tim[3] = 0x00;
	put32(cmd_tim + 4, nv_timer(4568.5, 12.0));
	put32(cmd_tim + 8, nv_timer(x, 4.0));
	put32(cmd_tim + 12, nv_timer(eff_sh, 4.0));
	cmd_tim[16] = 0x30;
	cmd_tim[17] = 0x28;
	cmd_tim[18] = 0x24;
	cmd_tim[19] = 0x22;
	cmd_tim[20] = 0x0A;
	cmd_tim[21] = 0x08;
	cmd_tim[22] = 0x05;
	cmd_tim[23] = 0x04;
	put32(cmd_tim + 24, nv_timer(p, 12.0));

	if (bulk_out(nv->dev, NVST_EP_CMD, cmd_tim, sizeof cmd_tim, 30)) return -1;

	double cyc_ph = wrap_phase(phase_us, 2.0 * p);
	nv->parity_flip = (llround((open_after - cyc_ph) / p) & 1LL) != 0;
	nv->eff_shutter_us = eff_sh;
	nv->boundary_us = boundary;
	nv->hw_emit_hz = emit_hz;
	return 0;
}

static void flush_hardware_controls(libusb_device_handle *dev)
{
	uint8_t cmd[4] = { (uint8_t)(NVST_CMD_RD | NVST_CMD_CLR), 0x18, 0x03, 0x00 };
	uint8_t rsp[7];
	for (int i = 0; i < 2; i++) {
		if (bulk_out(dev, NVST_EP_CMD, cmd, sizeof cmd, 10) != 0 ||
		    bulk_in(dev, NVST_EP_READ, rsp, sizeof rsp, 10) != 0) {
			break;
		}
	}
}

static void poll_hardware_controls(nv3d_ctx *nv)
{
	uint8_t cmd[4] = { (uint8_t)(NVST_CMD_RD | NVST_CMD_CLR), 0x18, 0x03, 0x00 };
	uint8_t rsp[7];
	if (bulk_out(nv->dev, NVST_EP_CMD, cmd, sizeof cmd, 4) != 0 ||
	    bulk_in(nv->dev, NVST_EP_READ, rsp, sizeof rsp, 4) != 0) {
		nv->hw_poll_ok = 0;
		return;
	}
	/* Strictly validate FX2LP echo header (offset 0x18, length 0x03) before consuming input bytes */
	if (rsp[0] != 0x18u || rsp[1] != 0x03u) {
		return;
	}
	int8_t dwheel = (int8_t)rsp[4];
	int8_t pwheel = (int8_t)rsp[5];
	int btn = (rsp[6] & 0x01u) ? 1 : 0;
	if (dwheel || pwheel || btn) {
		pthread_mutex_lock(&nv->mtx);
		nv->acc_wheel += (int32_t)dwheel;
		nv->acc_pressed_wheel += (int32_t)pwheel;
		nv->acc_button_presses += btn;
		pthread_mutex_unlock(&nv->mtx);
	}
}

static void sleep_until_us(double target_us, double reserve_us)
{
	double rem = target_us - now_us();
	if (rem > reserve_us + 250.0) {
		double wake = target_us - reserve_us;
		struct timespec ts;
		ts.tv_sec = (time_t)(wake * 1e-6);
		ts.tv_nsec = (long)((wake - (double)ts.tv_sec * 1e6) * 1e3);
		if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
	}
	while (now_us() < target_us) {
#if defined(__x86_64__) || defined(__i386__)
		__asm__ volatile("pause" ::: "memory");
#else
		sched_yield();
#endif
	}
}

static void *nv3d_pacer(void *arg)
{
	nv3d_ctx *nv = (nv3d_ctx *)arg;
	int64_t next_k = 0;
	int64_t prev_sent_k = -1;
	int pacing = 0;
	int prev_seq = -1;
	int prev_poll_div = -1;
	double prev_ov = -1.0;
	double last_hw_poll_us = 0.0;

	/* Best-effort real-time priority for USB pacer thread */
	struct sched_param sp;
	memset(&sp, 0, sizeof sp);
	sp.sched_priority = 20;
	(void)pthread_setschedparam(pthread_self(), SCHED_RR, &sp);

	while (1) {
		pthread_mutex_lock(&nv->mtx);
		while (!nv->die && !nv->want_enabled) {
			if (nv->hw_enabled) {
				pthread_mutex_unlock(&nv->mtx);
				uint8_t cmd_dis[5] = {NVST_CMD_WR, 0x1B, 0x01, 0x00, 0x00};
				bulk_out(nv->dev, NVST_EP_CMD, cmd_dis, sizeof cmd_dis, 40);
				pthread_mutex_lock(&nv->mtx);
				nv->hw_enabled = 0;
				nv->hw_initialized = 0;
				pacing = 0;
				prev_sent_k = -1;
			}
			if (nv->die) break;
			struct timespec wt;
			clock_gettime(CLOCK_REALTIME, &wt);
			wt.tv_nsec += 100000000L;
			if (wt.tv_nsec >= 1000000000L) { wt.tv_sec++; wt.tv_nsec -= 1000000000L; }
			pthread_cond_timedwait(&nv->cv, &nv->mtx, &wt);
			if (!nv->die && !nv->want_enabled && nv->hw_poll_ok && nv->want_hw_poll) {
				pthread_mutex_unlock(&nv->mtx);
				poll_hardware_controls(nv);
				pthread_mutex_lock(&nv->mtx);
			}
		}
		if (nv->die) { pthread_mutex_unlock(&nv->mtx); break; }

		double disp_hz = nv->req_disp_hz;
		double ov_hz = nv->req_emit_override_hz;
		double poll_hz = nv->req_poll_hz;
		double ph = nv->req_phase_us;
		double sh = nv->req_shutter_us;

		double t_now = now_us();
		if (!nv->pll_locked) {
			nv->k_ref = 0;
			nv->t_ref_us = t_now;
			nv->disp_period_us = 1e6 / disp_hz;
			nv->track_nom_period_us = nv->disp_period_us;
			nv->last_drawn_k = -1;
			nv->pll_locked = 1;
		}
		int64_t k_ref = nv->k_ref;
		double t_ref = nv->t_ref_us;
		double disp_p = nv->disp_period_us;
		double pll_disp_hz = 1e6 / disp_p;
		int seq = resolve_seq(nv->req_seq, pll_disp_hz);
		const seq_desc *sd = &SEQ_TAB[seq];
		double pll_emit_hz = pll_disp_hz / (double)sd->div;
		double crys_p = (nv->crystal_n >= 90u && nv->crystal_period_us > 100.0)
		                ? nv->crystal_period_us : disp_p;
		double crys_emit_hz = 1e6 / (crys_p * (double)sd->div);

		int use_override = (ov_hz >= 30.0 && ov_hz <= 180.0);
		double eff_emit_hz = use_override ? ov_hz
		                     : ((nv->crystal_n >= 90u) ? crys_emit_hz : pll_emit_hz);
		if (eff_emit_hz < 30.0) eff_emit_hz = 30.0;
		if (eff_emit_hz > 240.0) eff_emit_hz = 240.0;

		/* Decimated USB 0xAA sync polling (FX2LP 0x04E1..0x0570 |interval-Z| < |Z|/32 gate):
		 * poll_div >= 2 keeps RCAP2L/H untouched at crystal-trimmed Z (e.g. 120 Hz -> 60 Hz/eye)
		 * while 0x03A8..0x03AE flips 0xB2 autonomously and 0x0591..0x0676 nudges +/-5.33 us
		 * and resets the 40-period (333 ms) watchdog 0x54..0x55 on every 0xAA packet. */
		int poll_div = 1;
		if (poll_hz >= 25.0 && poll_hz < eff_emit_hz - 0.5) {
			int d = (int)llround(eff_emit_hz / poll_hz);
			if (d < 2) d = 2;
			if (d > 20) d = 20;
			poll_div = d;
		}
		double usb_poll_hz = eff_emit_hz / (double)poll_div;

		double ratio = pll_disp_hz / eff_emit_hz;
		double r_int = round(ratio);
		int is_harmonic = (!use_override) || (r_int >= 1.0 && fabs(ratio - r_int) < 0.008);
		int in_spec = (eff_emit_hz >= NV_P1431_MIN_HZ);

		int mode_changed = (seq != prev_seq) || (poll_div != prev_poll_div) || (fabs(ov_hz - prev_ov) > 0.05);
		int z_trim = !use_override && nv->hw_initialized && (nv->crystal_n >= 90u) &&
		             (fabs(crys_emit_hz - nv->hw_emit_hz) > 0.015) &&
		             ((t_now - nv->last_z_trim_us) > 8e6);
		int hz_jump = nv->hw_initialized && (fabs(eff_emit_hz - nv->hw_emit_hz) > 0.50);
		int reacq = nv->hw_initialized && nv->reacquire_req;
		int need_cfg = nv->cfg_dirty || !nv->hw_initialized || mode_changed || z_trim || hz_jump || reacq;
		int full_init = !nv->hw_initialized || mode_changed;
		if (need_cfg) { nv->cfg_dirty = 0; nv->reacquire_req = 0; }
		nv->harmonic_lock = is_harmonic;
		nv->p1431_in_spec = in_spec;
		nv->hw_poll_div = poll_div;
		nv->hw_usb_poll_hz = usb_poll_hz;
		pthread_mutex_unlock(&nv->mtx);

		if (need_cfg) {
			if (hw_apply_timing(nv, eff_emit_hz, ph, sh, full_init) == 0) {
				pthread_mutex_lock(&nv->mtx);
				nv->hw_initialized = 1;
				nv->hw_enabled = 1;
				nv->hw_seq = seq;
				if (z_trim) nv->last_z_trim_us = now_us();
				if (reacq || z_trim || hz_jump) nv->reacquires++;
				if (mode_changed) {
					nv->ov_k = 0;
					nv->ov_t0_us = now_us();
				}
				pthread_mutex_unlock(&nv->mtx);
				prev_seq = seq;
				prev_poll_div = poll_div;
				prev_ov = ov_hz;
				if (mode_changed) { pacing = 0; prev_sent_k = -1; }
			} else {
				pthread_mutex_lock(&nv->mtx);
				nv->errs++;
				nv->cfg_dirty = 1;
				pthread_mutex_unlock(&nv->mtx);
				usleep(4000);
				continue;
			}
		}

		double deadline;
		int logical_right;
		int64_t div = (int64_t)sd->div;
		int64_t step_k = div * (int64_t)poll_div;
		if (!use_override) {
			t_now = now_us();
			int64_t toff = (int64_t)sd->trig_off;
			if (!pacing || ((next_k - toff) % step_k) != 0) {
				int64_t cur_k = k_ref + (int64_t)floor((t_now - t_ref) / disp_p);
				next_k = (floor_div_i64(cur_k - toff, step_k) + 1) * step_k + toff;
				pacing = 1;
			}
			deadline = t_ref + (double)(next_k - k_ref) * disp_p;
			if (deadline < t_now - 1.5 * disp_p || deadline > t_now + 3.0 * (double)step_k * disp_p) {
				int64_t cur_k = k_ref + (int64_t)floor((t_now - t_ref) / disp_p);
				next_k = (floor_div_i64(cur_k - toff, step_k) + 1) * step_k + toff;
				deadline = t_ref + (double)(next_k - k_ref) * disp_p;
			}
			unsigned slot = (unsigned)next_k & (unsigned)(sd->cycle - 1u);
			logical_right = (int)((sd->eye_mask >> slot) & 1u);
		} else {
			double ep = (1e6 / eff_emit_hz) * (double)poll_div;
			t_now = now_us();
			pthread_mutex_lock(&nv->mtx);
			if (!pacing) {
				nv->ov_t0_us = t_now;
				nv->ov_k = 1;
				pacing = 1;
			} else {
				int64_t expect_k = (int64_t)floor((t_now - nv->ov_t0_us) / ep) + 1;
				if (nv->ov_k < expect_k || nv->ov_k > expect_k + 2)
					nv->ov_k = expect_k;
			}
			int64_t ok = nv->ov_k;
			deadline = nv->ov_t0_us + (double)ok * ep;
			nv->ov_k = ok + 1;
			pthread_mutex_unlock(&nv->mtx);
			logical_right = (int)((ok * (int64_t)poll_div) & 1LL);
		}

		t_now = now_us();
		if (nv->hw_poll_ok && nv->want_hw_poll && (t_now - last_hw_poll_us) >= 100000.0 && (deadline - t_now) > 4500.0) {
			last_hw_poll_us = t_now;
			poll_hardware_controls(nv);
		}

		sleep_until_us(deadline, 2000.0);

		pthread_mutex_lock(&nv->mtx);
		int go = !nv->die && nv->want_enabled && nv->hw_enabled && (nv->hw_seq == seq);
		double bound = nv->boundary_us;
		int pflip = nv->parity_flip;
		pthread_mutex_unlock(&nv->mtx);
		if (!go) continue;

		double t_fire = now_us();
		double jitter = t_fire - deadline;
		if (jitter > 600.0) {
			pthread_mutex_lock(&nv->mtx);
			nv->reacquire_req = 1;
			pthread_mutex_unlock(&nv->mtx);
			if (!use_override) next_k += step_k;
			continue;
		}
		if (!use_override) {
			if (prev_sent_k >= 0 && next_k != prev_sent_k + step_k) {
				pthread_mutex_lock(&nv->mtx);
				nv->reacquire_req = 1;
				pthread_mutex_unlock(&nv->mtx);
			}
			prev_sent_k = next_k;
		}

		int phys_right = logical_right ^ pflip;
		uint32_t r = nv_timer(bound, 12.0);
		uint8_t pkt[8] = {
			NVST_CMD_EYE,
			(uint8_t)(0xFFu - (uint8_t)phys_right),
			0x00, 0x00,
			(uint8_t)(r & 0xFFu), (uint8_t)((r >> 8) & 0xFFu),
			(uint8_t)((r >> 16) & 0xFFu), (uint8_t)((r >> 24) & 0xFFu)
		};
		int rc = bulk_out(nv->dev, NVST_EP_EYE, pkt, sizeof pkt, 10);
		double dt = now_us() - t_fire;

		pthread_mutex_lock(&nv->mtx);
		if (rc == 0) {
			nv->sent++;
			nv->send_us_acc += dt;
			nv->send_us_n++;
			nv->jitter_sq_ema = nv->jitter_sq_ema > 0.0
			                    ? 0.96 * nv->jitter_sq_ema + 0.04 * jitter * jitter
			                    : jitter * jitter;
		} else {
			nv->errs++;
			nv->reacquire_req = 1;
		}
		pthread_mutex_unlock(&nv->mtx);
		if (!use_override) next_k += step_k;
	}

	if (nv->hw_enabled) {
		uint8_t cmd_dis[5] = {NVST_CMD_WR, 0x1B, 0x01, 0x00, 0x00};
		bulk_out(nv->dev, NVST_EP_CMD, cmd_dis, sizeof cmd_dis, 50);
		nv->hw_enabled = 0;
	}
	return NULL;
}

/* Forward declarations for presenter thread */
int64_t nv3d_predict_slot_packed(nv3d_ctx *nv, int64_t t_now_ns);
void nv3d_vblank_hint(nv3d_ctx *nv, int64_t t_swap_ns, int64_t slot_k);

/* ---- Thread 2: Dedicated Pure-C VRR-Wired EGL Col-Shut1px Presenter ---- */

static void *nv3d_present_thread(void *arg)
{
	nv3d_ctx *nv = (nv3d_ctx *)arg;
	if (!eglBindAPI(EGL_OPENGL_API)) {
		fprintf(stderr, "[nv3d_mc] presenter eglBindAPI failed\n");
		return NULL;
	}
	if (!eglMakeCurrent(nv->egl_dpy, nv->egl_win_surf, nv->egl_win_surf, nv->egl_pres_ctx)) {
		fprintf(stderr, "[nv3d_mc] presenter eglMakeCurrent failed: 0x%x\n", eglGetError());
		return NULL;
	}
	eglSwapInterval(nv->egl_dpy, 1);

	/* Best-effort elevated scheduling so VRR frame pacing hits sub-10 us accuracy */
	struct sched_param sp;
	memset(&sp, 0, sizeof sp);
	sp.sched_priority = 15;
	(void)pthread_setschedparam(pthread_self(), SCHED_RR, &sp);

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	stereo_gl_pipe pipe;
	int pipe_ok = stereo_gl_pipe_init(&pipe);
	pthread_mutex_lock(&nv->pres_mtx);
	nv->pres_shader_ok = pipe_ok;
	pthread_mutex_unlock(&nv->pres_mtx);
	if (!pipe_ok) {
		fprintf(stderr, "[nv3d_mc] FATAL: Col-Shut1px GLSL 330 shader failed to compile/link\n");
		eglMakeCurrent(nv->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		return NULL;
	}

	uint64_t seen_gen = 0;
	GLuint pend_tex[2] = {0, 0};
	GLuint pend_depth[2] = {0, 0};
	int pend_w = 0, pend_h = 0;
	GLsync pend_fence = NULL;
	int have_pend = 0;

	int64_t win_start_ns = now_ns();
	int64_t prev_swap_ns = 0;
	int swaps_win = 0;
	double max_dt_win = 0.0;

	/* VRR pacing & quantization-detection probe state */
	double next_pace_us = 0.0;
	double prev_vrr_hz = -1.0;
	int probe_frames = 0;
	double probe_t0_us = 0.0;
	EGLint last_win_w = 0, last_win_h = 0;

	while (1) {
		pthread_mutex_lock(&nv->pres_mtx);
		if (nv->pres_stop) {
			pthread_mutex_unlock(&nv->pres_mtx);
			break;
		}
		if (nv->pub_gen != seen_gen && nv->pub_tex[0] && nv->pub_tex[1]) {
			if (pend_fence) {
				p_glDeleteSync(pend_fence);
				pend_fence = NULL;
			}
			pend_tex[0] = nv->pub_tex[0];
			pend_tex[1] = nv->pub_tex[1];
			pend_depth[0] = nv->pub_depth[0];
			pend_depth[1] = nv->pub_depth[1];
			pend_w = nv->pub_w;
			pend_h = nv->pub_h;
			pend_fence = nv->pub_fence;
			nv->pub_fence = NULL;
			seen_gen = nv->pub_gen;
			have_pend = 1;
		}
		int swap_eyes     = nv->pres_swap_eyes;
		int cal_card      = nv->pres_cal_card;
		int col_mode      = nv->pres_col_mode;
		int depth_view    = nv->pres_depth_view;
		float xtalk       = nv->pres_xtalk;
		double vrr_hz     = nv->req_vrr_hz;
		int vrr_force     = nv->req_vrr_force;
		int reprobe       = nv->vrr_reprobe_req;
		nv->vrr_reprobe_req = 0;
		int vrr_state     = nv->vrr_state;
		pthread_mutex_unlock(&nv->pres_mtx);

		EGLint win_w = 0, win_h = 0;
		eglQuerySurface(nv->egl_dpy, nv->egl_win_surf, EGL_WIDTH, &win_w);
		eglQuerySurface(nv->egl_dpy, nv->egl_win_surf, EGL_HEIGHT, &win_h);
		if (win_w < 1) win_w = 1;
		if (win_h < 1) win_h = 1;

		/* Window resize / F11 fullscreen transition triggers fresh VRR lock probe */
		if (last_win_w > 0 && (win_w != last_win_w || win_h != last_win_h)) {
			reprobe = 1;
		}
		last_win_w = win_w;
		last_win_h = win_h;

		if (fabs(vrr_hz - prev_vrr_hz) > 0.1 || reprobe) {
			prev_vrr_hz = vrr_hz;
			next_pace_us = 0.0;
			probe_frames = 0;
			probe_t0_us = 0.0;
			if (vrr_hz >= 30.0) {
				vrr_state = vrr_force ? NV3D_VRR_LOCKED : NV3D_VRR_PROBING;
			} else {
				vrr_state = NV3D_VRR_VSYNC;
			}
			pthread_mutex_lock(&nv->pres_mtx);
			nv->vrr_state = vrr_state;
			pthread_mutex_unlock(&nv->pres_mtx);
		}

		/* Non-blocking GPU fence poll: NEVER stalls display swap! */
		if (have_pend) {
			int done = 1;
			if (pend_fence) {
				GLenum wr = p_glClientWaitSync(pend_fence, 0, 0);
				if (wr == GL_ALREADY_SIGNALED || wr == GL_CONDITION_SATISFIED) {
					p_glDeleteSync(pend_fence);
					pend_fence = NULL;
				} else {
					done = 0;
				}
			}
			if (done) {
				nv->ready_tex[0] = pend_tex[0];
				nv->ready_tex[1] = pend_tex[1];
				nv->ready_depth[0] = pend_depth[0];
				nv->ready_depth[1] = pend_depth[1];
				nv->ready_w = pend_w;
				nv->ready_h = pend_h;
				nv->ready_valid = 1;
				have_pend = 0;
			}
		}

		int64_t packed = nv3d_predict_slot_packed(nv, now_ns());
		int eye = (int)(packed & 1LL);
		int is_black = (int)((packed >> 1) & 1LL);
		int64_t slot_k = packed >> 2;

		/* Atomic stereo-pair color+depth latch ONLY on Left-eye non-black boundary -> zero mid-cycle tear */
		if (nv->ready_valid && (!nv->front_valid || (eye == 0 && !is_black))) {
			nv->front_tex[0] = nv->ready_tex[0];
			nv->front_tex[1] = nv->ready_tex[1];
			nv->front_depth[0] = nv->ready_depth[0];
			nv->front_depth[1] = nv->ready_depth[1];
			nv->front_w = nv->ready_w;
			nv->front_h = nv->ready_h;
			nv->front_valid = 1;
			nv->ready_valid = 0;
		}

		p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		glViewport(0, 0, win_w, win_h);

		int disp_eye = swap_eyes ? (eye ^ 1) : eye;
		if (!is_black && cal_card) {
			stereo_gl_pipe_draw(&pipe, 0u, 0u, 0u, 0u, 1, eye, disp_eye, col_mode, 1, 0, 0.0f);
		} else if (!is_black && nv->front_valid && nv->front_tex[0] && nv->front_tex[1]) {
			GLuint t_self  = nv->front_tex[disp_eye];
			GLuint t_other = nv->front_tex[disp_eye ^ 1];
			GLuint d_self  = nv->front_depth[disp_eye];
			GLuint d_other = nv->front_depth[disp_eye ^ 1];
			int nearest = (nv->front_w == win_w && nv->front_h == win_h);
			stereo_gl_pipe_draw(&pipe, t_self, t_other, d_self, d_other, nearest, eye, disp_eye, col_mode, 0, depth_view, xtalk);
		} else {
			glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT);
		}

		if (glGetError() != GL_NO_ERROR) {
			pthread_mutex_lock(&nv->pres_mtx);
			nv->pres_gl_errs++;
			pthread_mutex_unlock(&nv->pres_mtx);
		}

		/* VRR-Wired Master CLOCK_MONOTONIC Frame Pacer (stereo_view.c:2393-2401):
		 * Completes tiny Col-Shut1px GPU draw BEFORE sleeping to exact VRR boundary so Thread-1
		 * GPU contention never wobbles Adaptive Sync VBI timing! */
		int pace_active = (vrr_hz >= 30.0) &&
		                  (vrr_force || vrr_state == NV3D_VRR_LOCKED || vrr_state == NV3D_VRR_PROBING);
		if (pace_active) {
			glFinish();
			double step_us = 1e6 / vrr_hz;
			double tn = now_us();
			if (next_pace_us <= 0.0 || tn > next_pace_us + 2.0 * step_us) {
				next_pace_us = tn + step_us;
			}
			sleep_until_us(next_pace_us, 1500.0);
			next_pace_us += step_us;
		}

		eglSwapBuffers(nv->egl_dpy, nv->egl_win_surf);
		int64_t t_swap = now_ns();
		nv3d_vblank_hint(nv, t_swap, slot_k);

		/* Evaluate VRR probe over 18 post-warmup swaps (~200 ms): detect KWin windowed quantization! */
		if (vrr_state == NV3D_VRR_PROBING && !vrr_force && vrr_hz >= 30.0) {
			double ts_us = (double)t_swap * 1e-3;
			probe_frames++;
			if (probe_frames == 4) {
				probe_t0_us = ts_us;
			} else if (probe_frames >= 22 && probe_t0_us > 0.0) {
				double probe_hz = 18.0e6 / (ts_us - probe_t0_us);
				int new_st = (fabs(probe_hz - vrr_hz) <= 3.5) ? NV3D_VRR_LOCKED : NV3D_VRR_FALLBACK;
				vrr_state = new_st;
				if (new_st == NV3D_VRR_FALLBACK) {
					next_pace_us = 0.0;
					fprintf(stderr,
					        "[nv3d_mc] VRR probe %.1f Hz realized %.1f Hz (compositor quantized, e.g. windowed Vrr:Automatic) -> native VSync fallback (press F11 for VRR)\n",
					        vrr_hz, probe_hz);
				} else {
					fprintf(stderr, "[nv3d_mc] VRR LOCKED at %.2f Hz (target %.2f Hz)\n", probe_hz, vrr_hz);
				}
				pthread_mutex_lock(&nv->pres_mtx);
				nv->vrr_state = new_st;
				pthread_mutex_unlock(&nv->pres_mtx);
			}
		}

		if (prev_swap_ns > 0) {
			double dt_ms = (double)(t_swap - prev_swap_ns) * 1e-6;
			if (dt_ms > max_dt_win) max_dt_win = dt_ms;
		}
		prev_swap_ns = t_swap;
		swaps_win++;

		int64_t wdt = t_swap - win_start_ns;
		if (wdt >= 500000000LL) {
			double hz = (double)swaps_win / ((double)wdt * 1e-9);
			pthread_mutex_lock(&nv->pres_mtx);
			nv->pres_meas_hz = hz;
			nv->pres_max_dt_ms = max_dt_win;
			nv->pres_swaps += (uint64_t)swaps_win;
			pthread_mutex_unlock(&nv->pres_mtx);
			swaps_win = 0;
			max_dt_win = 0.0;
			win_start_ns = t_swap;
		}
	}

	if (pend_fence) p_glDeleteSync(pend_fence);
	stereo_gl_pipe_destroy(&pipe);
	eglMakeCurrent(nv->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	return NULL;
}

/* ---- Pure C API ---- */

nv3d_ctx *nv3d_open(const char *fw_path)
{
	nv3d_ctx *nv = calloc(1, sizeof *nv);
	if (!nv) return NULL;
	pthread_mutex_init(&nv->mtx, NULL);
	pthread_cond_init(&nv->cv, NULL);
	pthread_mutex_init(&nv->pres_mtx, NULL);
	nv->req_seq = NV3D_SEQ_ALT;
	nv->req_disp_hz = 120.0;
	nv->req_emit_override_hz = 0.0;
	nv->req_poll_hz = 60.0;
	nv->req_phase_us = 5000.0;
	nv->req_shutter_us = 1200.0;
	nv->disp_period_us = 1e6 / 120.0;
	nv->track_nom_period_us = nv->disp_period_us;
	nv->crystal_period_us = nv->disp_period_us;
	nv->last_drawn_k = -1;
	nv->harmonic_lock = 1;
	nv->p1431_in_spec = 1;
	nv->hw_poll_div = 2;
	nv->hw_usb_poll_hz = 60.0;
	nv->pres_swap_eyes = 1;
	nv->pres_col_mode = NV3D_COL_1PX;
	nv->pres_depth_view = 0;
	nv->pres_xtalk = 0.0f;
	nv->req_vrr_hz = 0.0;
	nv->req_vrr_force = 0;
	nv->vrr_state = NV3D_VRR_VSYNC;

	libusb_context *ctx = NULL;
	libusb_device_handle *h = NULL;
	if (libusb_init(&ctx) == 0) {
		h = libusb_open_device_with_vid_pid(ctx, NVST_VID, NVST_PID_RUN);
		if (!h) {
			libusb_device_handle *hb = libusb_open_device_with_vid_pid(ctx, NVST_VID, NVST_PID_BOOT);
			if (hb && fw_path && *fw_path && upload_firmware(hb, fw_path) >= 0) {
				libusb_reset_device(hb);
				libusb_close(hb);
				for (int i = 0; i < 30; i++) {
					usleep(100000);
					h = libusb_open_device_with_vid_pid(ctx, NVST_VID, NVST_PID_RUN);
					if (h && get_num_endpoints(h) >= 2) break;
					if (h) { libusb_close(h); h = NULL; }
				}
			} else if (hb) {
				libusb_close(hb);
			}
		} else if (get_num_endpoints(h) == 0) {
			if (fw_path && *fw_path && upload_firmware(h, fw_path) >= 0) {
				libusb_reset_device(h);
				libusb_close(h);
				usleep(300000);
				h = libusb_open_device_with_vid_pid(ctx, NVST_VID, NVST_PID_RUN);
				if (h && get_num_endpoints(h) < 2) { libusb_close(h); h = NULL; }
			} else {
				libusb_close(h);
				h = NULL;
			}
		}
		if (h) {
			int neps = get_num_endpoints(h);
			libusb_set_configuration(h, 1);
			if (libusb_claim_interface(h, 0) == 0) {
				nv->ctx = ctx;
				nv->dev = h;
				nv->hw_poll_ok = (neps >= 4) ? 1 : 0;
				nv->want_hw_poll = 0;
				if (nv->hw_poll_ok) {
					flush_hardware_controls(h);
				}
				if (pthread_create(&nv->thr, NULL, nv3d_pacer, nv) == 0) {
					nv->thr_started = 1;
				} else {
					libusb_release_interface(h, 0);
					libusb_close(h);
					libusb_exit(ctx);
					nv->dev = NULL;
					nv->ctx = NULL;
				}
			} else {
				libusb_close(h);
				libusb_exit(ctx);
			}
		} else {
			libusb_exit(ctx);
		}
	}
	return nv;
}

int nv3d_has_emitter(nv3d_ctx *nv)
{
	return (nv && nv->dev && nv->thr_started) ? 1 : 0;
}

int nv3d_presenter_shader_ok(nv3d_ctx *nv)
{
	if (!nv) return 0;
	pthread_mutex_lock(&nv->pres_mtx);
	int ok = nv->pres_shader_ok;
	pthread_mutex_unlock(&nv->pres_mtx);
	return ok;
}

int nv3d_test_render_verify(uint32_t tex_l, uint32_t tex_r, int w, int h,
                            int col_mode, float xtalk, int seq_eye, int swap_eyes,
                            int cal_card, uint8_t *out_rgba)
{
	if (!out_rgba || w <= 0 || h <= 0) return -1;
	if (!load_gl_procs()) return -2;

	stereo_gl_pipe pipe;
	if (!stereo_gl_pipe_init(&pipe)) return -3;

	GLuint fbo = 0, dst_tex = 0;
	p_glGenFramebuffers(1, &fbo);
	glGenTextures(1, &dst_tex);
	glBindTexture(GL_TEXTURE_2D, dst_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

	p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
	glViewport(0, 0, w, h);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	int disp_eye = swap_eyes ? ((seq_eye & 1) ^ 1) : (seq_eye & 1);
	GLuint t_self  = (disp_eye == 0) ? tex_l : tex_r;
	GLuint t_other = (disp_eye == 0) ? tex_r : tex_l;
	stereo_gl_pipe_draw(&pipe, t_self, t_other, 0u, 0u, 1, seq_eye & 1, disp_eye,
	                    clamp_col_mode(col_mode), cal_card ? 1 : 0, 0, clamp_xtalk(xtalk));
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out_rgba);
	GLenum err = glGetError();

	p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
	p_glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &dst_tex);
	stereo_gl_pipe_destroy(&pipe);
	return (err == GL_NO_ERROR) ? 0 : -4;
}

int nv3d_test_depth_verify(uint32_t tex_l, uint32_t tex_r, uint32_t depth_l, uint32_t depth_r,
                           int w, int h, int col_mode, int seq_eye, int swap_eyes,
                           int depth_view, float xtalk, uint8_t *out_rgba)
{
	if (!out_rgba || w <= 0 || h <= 0) return -1;
	if (!load_gl_procs()) return -2;

	stereo_gl_pipe pipe;
	if (!stereo_gl_pipe_init(&pipe)) return -3;

	GLuint fbo = 0, dst_tex = 0;
	p_glGenFramebuffers(1, &fbo);
	glGenTextures(1, &dst_tex);
	glBindTexture(GL_TEXTURE_2D, dst_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

	p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
	glViewport(0, 0, w, h);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	int disp_eye = swap_eyes ? ((seq_eye & 1) ^ 1) : (seq_eye & 1);
	GLuint t_self  = (disp_eye == 0) ? tex_l : tex_r;
	GLuint t_other = (disp_eye == 0) ? tex_r : tex_l;
	GLuint d_self  = (disp_eye == 0) ? depth_l : depth_r;
	GLuint d_other = (disp_eye == 0) ? depth_r : depth_l;
	stereo_gl_pipe_draw(&pipe, t_self, t_other, d_self, d_other, 1, seq_eye & 1, disp_eye,
	                    clamp_col_mode(col_mode), 0, depth_view ? 1 : 0, clamp_xtalk(xtalk));
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out_rgba);
	GLenum err = glGetError();

	p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
	p_glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &dst_tex);
	stereo_gl_pipe_destroy(&pipe);
	return (err == GL_NO_ERROR) ? 0 : -4;
}

void nv3d_set_vrr(nv3d_ctx *nv, double vrr_hz, int vrr_force)
{
	if (!nv) return;
	if (vrr_hz < 0.0 || !isfinite(vrr_hz)) vrr_hz = 0.0;
	if (vrr_hz > 0.0 && vrr_hz < 30.0) vrr_hz = 30.0;
	if (vrr_hz > 240.0) vrr_hz = 240.0;

	pthread_mutex_lock(&nv->pres_mtx);
	nv->req_vrr_hz = vrr_hz;
	nv->req_vrr_force = vrr_force ? 1 : 0;
	nv->vrr_reprobe_req = 1;
	pthread_mutex_unlock(&nv->pres_mtx);
}

void nv3d_notify_fullscreen(nv3d_ctx *nv, int is_fullscreen)
{
	if (!nv) return;
	int fs = is_fullscreen ? 1 : 0;
	pthread_mutex_lock(&nv->pres_mtx);
	if (nv->is_fullscreen != fs) {
		nv->is_fullscreen = fs;
		if (nv->req_vrr_hz >= 30.0) {
			nv->vrr_reprobe_req = 1;
		}
	}
	pthread_mutex_unlock(&nv->pres_mtx);
}

int nv3d_presenter_attach(nv3d_ctx *nv)
{
	if (!nv) return -1;
	if (nv->pres_attached) return 0;
	if (!load_gl_procs()) {
		fprintf(stderr, "[nv3d_mc] failed to load GL 3.3 procs for decoupled VRR Col-Shut1px presenter\n");
		return -2;
	}

	EGLDisplay dpy = eglGetCurrentDisplay();
	EGLSurface win_surf = eglGetCurrentSurface(EGL_DRAW);
	EGLContext game_ctx = eglGetCurrentContext();
	if (dpy == EGL_NO_DISPLAY || win_surf == EGL_NO_SURFACE || game_ctx == EGL_NO_CONTEXT) {
		fprintf(stderr, "[nv3d_mc] presenter_attach: current context is not EGL (%p/%p/%p)\n",
		        (void *)dpy, (void *)win_surf, (void *)game_ctx);
		return -3;
	}

	/* Query live GL_CONTEXT_FLAGS on game_ctx (Sodium sets SDL_GL_CONTEXT_NO_ERROR -> bit 3;
	 * EGL_KHR_create_context_no_error mandates share contexts match NO_ERROR or fail with 0x3009!) */
	GLint gl_flags = 0;
	glGetIntegerv(GL_CONTEXT_FLAGS, &gl_flags);
	int want_no_err = (gl_flags & GL_CONTEXT_FLAG_NO_ERROR_BIT_KHR) ? 1 : 0;
	int want_fwd    = (gl_flags & GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT) ? 1 : 0;
	int want_dbg    = (gl_flags & GL_CONTEXT_FLAG_DEBUG_BIT) ? 1 : 0;

	EGLint cfg_id = 0, maj = 3, min = 3;
	if (!eglQueryContext(dpy, game_ctx, EGL_CONFIG_ID, &cfg_id) || cfg_id <= 0) {
		eglQuerySurface(dpy, win_surf, EGL_CONFIG_ID, &cfg_id);
	}
	eglQueryContext(dpy, game_ctx, EGL_CONTEXT_MAJOR_VERSION, &maj);
	eglQueryContext(dpy, game_ctx, EGL_CONTEXT_MINOR_VERSION, &min);
	if (maj < 3) { maj = 3; min = 3; }

	EGLint cfg_attr[] = { EGL_CONFIG_ID, cfg_id, EGL_NONE };
	EGLConfig ecfg = NULL;
	EGLint ncfg = 0;
	if (!eglChooseConfig(dpy, cfg_attr, &ecfg, 1, &ncfg) || ncfg < 1) {
		fprintf(stderr, "[nv3d_mc] presenter_attach: eglChooseConfig failed (cfg_id=%d)\n", cfg_id);
		return -4;
	}

	eglBindAPI(EGL_OPENGL_API);
	EGLContext pres_ctx = EGL_NO_CONTEXT;
	int winning_cand = -1;
	EGLint last_err = EGL_SUCCESS;

	/* Candidate 0: exact match of game_ctx flags (incl. Sodium NO_ERROR_KHR & FORWARD_COMPATIBLE) */
	{
		EGLint attr[16];
		int n = 0;
		attr[n++] = EGL_CONTEXT_MAJOR_VERSION; attr[n++] = maj;
		attr[n++] = EGL_CONTEXT_MINOR_VERSION; attr[n++] = min;
		attr[n++] = EGL_CONTEXT_OPENGL_PROFILE_MASK; attr[n++] = EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT;
		if (want_fwd)    { attr[n++] = EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE; attr[n++] = EGL_TRUE; }
		if (want_no_err) { attr[n++] = EGL_CONTEXT_OPENGL_NO_ERROR_KHR;       attr[n++] = EGL_TRUE; }
		if (want_dbg)    { attr[n++] = EGL_CONTEXT_OPENGL_DEBUG;              attr[n++] = EGL_TRUE; }
		attr[n++] = EGL_NONE;
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 0; else last_err = eglGetError();
	}
	/* Candidate 1: 3.3 Core + NO_ERROR_KHR (in case GL_CONTEXT_FLAGS hid bit 3) */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = {
			EGL_CONTEXT_MAJOR_VERSION, maj, EGL_CONTEXT_MINOR_VERSION, min,
			EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
			EGL_CONTEXT_OPENGL_NO_ERROR_KHR, EGL_TRUE, EGL_NONE
		};
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 1; else last_err = eglGetError();
	}
	/* Candidate 2: 3.3 Core + FORWARD_COMPATIBLE (standard non-NO_ERROR) */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = {
			EGL_CONTEXT_MAJOR_VERSION, maj, EGL_CONTEXT_MINOR_VERSION, min,
			EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
			EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE, EGL_TRUE, EGL_NONE
		};
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 2; else last_err = eglGetError();
	}
	/* Candidate 3: 3.3 Core minimal */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = {
			EGL_CONTEXT_MAJOR_VERSION, maj, EGL_CONTEXT_MINOR_VERSION, min,
			EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE
		};
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 3; else last_err = eglGetError();
	}
	/* Candidate 4: default + NO_ERROR_KHR */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = { EGL_CONTEXT_OPENGL_NO_ERROR_KHR, EGL_TRUE, EGL_NONE };
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 4; else last_err = eglGetError();
	}
	/* Candidate 5: default empty attr list */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = { EGL_NONE };
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 5; else last_err = eglGetError();
	}
	if (pres_ctx == EGL_NO_CONTEXT) {
		fprintf(stderr, "[nv3d_mc] presenter_attach: all 6 shared eglCreateContext candidates failed (gl_flags=0x%x, cfg=%d, last_err=0x%x)\n",
		        (unsigned)gl_flags, cfg_id, last_err);
		return -5;
	}
	fprintf(stderr, "[nv3d_mc] shared pres_ctx created (cand=%d, GL %d.%d, gl_flags=0x%x, no_err=%d)\n",
	        winning_cand, maj, min, (unsigned)gl_flags, want_no_err);

	glFlush();

	EGLSurface dummy = EGL_NO_SURFACE;
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, game_ctx)) {
		EGLint pb_attr[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
		dummy = eglCreatePbufferSurface(dpy, ecfg, pb_attr);
		if (dummy == EGL_NO_SURFACE || !eglMakeCurrent(dpy, dummy, dummy, game_ctx)) {
			fprintf(stderr, "[nv3d_mc] presenter_attach: surfaceless+pbuffer handoff failed: 0x%x\n", eglGetError());
			if (dummy != EGL_NO_SURFACE) eglDestroySurface(dpy, dummy);
			eglDestroyContext(dpy, pres_ctx);
			return -6;
		}
	}

	nv->egl_dpy = dpy;
	nv->egl_win_surf = win_surf;
	nv->egl_dummy_surf = dummy;
	nv->egl_game_ctx = game_ctx;
	nv->egl_pres_ctx = pres_ctx;
	nv->pres_stop = 0;
	nv->pres_shader_ok = 0;
	nv->front_valid = 0;
	nv->ready_valid = 0;
	nv->pub_gen = 0;
	nv->pub_fence = NULL;
	nv->vrr_reprobe_req = 1;

	if (pthread_create(&nv->pres_thr, NULL, nv3d_present_thread, nv) != 0) {
		eglMakeCurrent(dpy, win_surf, win_surf, game_ctx);
		if (dummy != EGL_NO_SURFACE) eglDestroySurface(dpy, dummy);
		eglDestroyContext(dpy, pres_ctx);
		return -7;
	}
	nv->pres_attached = 1;
	fprintf(stderr, "[nv3d_mc] DECOUPLED VRR-WIRED EGL Col-Shut1px PRESENT THREAD ATTACHED (GL %d.%d, surfaceless=%d)\n",
	        maj, min, dummy == EGL_NO_SURFACE ? 1 : 0);
	return 0;
}

void nv3d_presenter_publish(nv3d_ctx *nv, uint32_t tex_l, uint32_t tex_r,
                            uint32_t depth_l, uint32_t depth_r, int w, int h,
                            int swap_eyes, int cal_card, int col_mode, int depth_view, float xtalk)
{
	if (!nv || !nv->pres_attached) return;
	GLsync fence = p_glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	glFlush();

	pthread_mutex_lock(&nv->pres_mtx);
	if (nv->pub_fence) {
		p_glDeleteSync(nv->pub_fence);
	}
	nv->pub_tex[0] = tex_l;
	nv->pub_tex[1] = tex_r;
	nv->pub_depth[0] = depth_l;
	nv->pub_depth[1] = depth_r;
	nv->pub_w = w;
	nv->pub_h = h;
	nv->pub_fence = fence;
	nv->pub_gen++;
	nv->pres_swap_eyes  = swap_eyes ? 1 : 0;
	nv->pres_cal_card   = cal_card ? 1 : 0;
	nv->pres_col_mode   = clamp_col_mode(col_mode);
	nv->pres_depth_view = depth_view ? 1 : 0;
	nv->pres_xtalk      = clamp_xtalk(xtalk);
	pthread_mutex_unlock(&nv->pres_mtx);
}

void nv3d_presenter_set_flags(nv3d_ctx *nv, int swap_eyes, int cal_card, int col_mode,
                              int depth_view, float xtalk)
{
	if (!nv) return;
	pthread_mutex_lock(&nv->pres_mtx);
	nv->pres_swap_eyes  = swap_eyes ? 1 : 0;
	nv->pres_cal_card   = cal_card ? 1 : 0;
	nv->pres_col_mode   = clamp_col_mode(col_mode);
	nv->pres_depth_view = depth_view ? 1 : 0;
	nv->pres_xtalk      = clamp_xtalk(xtalk);
	pthread_mutex_unlock(&nv->pres_mtx);
}

void nv3d_presenter_detach(nv3d_ctx *nv)
{
	if (!nv || !nv->pres_attached) return;
	pthread_mutex_lock(&nv->pres_mtx);
	nv->pres_stop = 1;
	pthread_mutex_unlock(&nv->pres_mtx);
	pthread_join(nv->pres_thr, NULL);

	if (nv->pub_fence) {
		p_glDeleteSync(nv->pub_fence);
		nv->pub_fence = NULL;
	}
	eglMakeCurrent(nv->egl_dpy, nv->egl_win_surf, nv->egl_win_surf, nv->egl_game_ctx);
	if (nv->egl_dummy_surf != EGL_NO_SURFACE) {
		eglDestroySurface(nv->egl_dpy, nv->egl_dummy_surf);
		nv->egl_dummy_surf = EGL_NO_SURFACE;
	}
	if (nv->egl_pres_ctx != EGL_NO_CONTEXT) {
		eglDestroyContext(nv->egl_dpy, nv->egl_pres_ctx);
		nv->egl_pres_ctx = EGL_NO_CONTEXT;
	}
	nv->pres_attached = 0;
	nv->front_valid = 0;
	nv->ready_valid = 0;
	fprintf(stderr, "[nv3d_mc] DECOUPLED EGL PRESENT THREAD DETACHED (winSurf restored to gameCtx)\n");
}

int nv3d_configure(nv3d_ctx *nv, double disp_hz, int seq, double emit_override_hz,
                   double poll_hz, double phase_us, double shutter_us)
{
	if (!nv) return -1;
	if (disp_hz < 30.0) disp_hz = 30.0;
	if (disp_hz > 240.0) disp_hz = 240.0;
	if (seq < NV3D_SEQ_HOLD2 || seq > NV3D_SEQ_AUTO) seq = NV3D_SEQ_AUTO;
	if (emit_override_hz < 0.0) emit_override_hz = 0.0;
	if (emit_override_hz > 0.0 && emit_override_hz < 30.0) emit_override_hz = 30.0;
	if (emit_override_hz > 180.0) emit_override_hz = 180.0;
	if (poll_hz < 0.0 || !isfinite(poll_hz)) poll_hz = 0.0;
	if (poll_hz > 0.0 && poll_hz < 25.0) poll_hz = 25.0;
	if (poll_hz > 180.0) poll_hz = 180.0;

	pthread_mutex_lock(&nv->mtx);
	if (fabs(disp_hz - nv->req_disp_hz) > 0.5) {
		nv->disp_period_us = 1e6 / disp_hz;
		nv->track_nom_period_us = nv->disp_period_us;
		nv->pll_locked = 0;
		nv->crystal_n = 0;
		nv->crystal_period_us = nv->disp_period_us;
		nv->last_z_trim_us = 0.0;
		nv->step_cnt = 0;
		nv->vrr_rate_cnt = 0;
	}
	nv->req_disp_hz = disp_hz;
	nv->req_seq = seq;
	nv->req_emit_override_hz = emit_override_hz;
	nv->req_poll_hz = poll_hz;
	nv->req_phase_us = phase_us;
	nv->req_shutter_us = shutter_us;
	nv->cfg_dirty = 1;
	nv->want_enabled = 1;
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);
	return 0;
}

void nv3d_reacquire(nv3d_ctx *nv)
{
	if (!nv) return;
	pthread_mutex_lock(&nv->mtx);
	nv->reacquire_req = 1;
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);
}

void nv3d_set_hw_poll(nv3d_ctx *nv, int on)
{
	if (!nv) return;
	pthread_mutex_lock(&nv->mtx);
	nv->want_hw_poll = on ? 1 : 0;
	nv->acc_wheel = 0;
	nv->acc_pressed_wheel = 0;
	nv->acc_button_presses = 0;
	pthread_mutex_unlock(&nv->mtx);
}

int nv3d_set_enabled(nv3d_ctx *nv, int on)
{
	if (!nv) return -1;
	pthread_mutex_lock(&nv->mtx);
	nv->want_enabled = on ? 1 : 0;
	if (on) nv->cfg_dirty = 1;
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);
	return 0;
}

int64_t nv3d_predict_slot_packed(nv3d_ctx *nv, int64_t t_now_ns)
{
	if (!nv) {
		static int64_t sw_k = 0;
		int64_t k = sw_k++;
		unsigned slot = (unsigned)k & 1u;
		int eye = (int)((SEQ_TAB[NV3D_SEQ_ALT].eye_mask >> slot) & 1u);
		return (k << 2) | eye;
	}
	double tn = (double)t_now_ns * 1e-3;
	pthread_mutex_lock(&nv->mtx);
	double cur_hz = nv->disp_period_us > 100.0 ? (1e6 / nv->disp_period_us) : nv->req_disp_hz;
	int seq = resolve_seq(nv->req_seq, cur_hz);
	const seq_desc *sd = &SEQ_TAB[seq];
	int64_t k_next;
	if (!nv->pll_locked) {
		k_next = nv->last_drawn_k + 1;
	} else {
		double p = nv->disp_period_us;
		k_next = nv->k_ref + (int64_t)floor((tn - nv->t_ref_us + 0.35 * p) / p) + 1;
		if (k_next <= nv->last_drawn_k) k_next = nv->last_drawn_k + 1;
		if (k_next > nv->last_drawn_k + 8) nv->last_drawn_k = k_next - 1;
	}
	nv->last_drawn_k = k_next;
	unsigned slot = (unsigned)k_next & (unsigned)(sd->cycle - 1u);
	int eye = (int)((sd->eye_mask >> slot) & 1u);
	int blk = (int)((sd->blk_mask >> slot) & 1u);
	pthread_mutex_unlock(&nv->mtx);
	return (k_next << 2) | ((int64_t)blk << 1) | (int64_t)eye;
}

void nv3d_vblank_hint(nv3d_ctx *nv, int64_t t_swap_ns, int64_t slot_k)
{
	if (!nv) return;
	double ts = (double)t_swap_ns * 1e-3;
	pthread_mutex_lock(&nv->mtx);

	/* Dynamic VRR Frequency Follower: tracks raw inter-swap period across 28.5..240 Hz VRR range.
	 * If 12 consecutive swaps hold a stable new VRR period (> 3% delta from disp_period_us),
	 * seamlessly re-anchor track_nom_period_us, disp_period_us, crystal span & FX2LP Z! */
	if (nv->prev_raw_swap_us > 0.0) {
		double dt_raw = ts - nv->prev_raw_swap_us;
		if (dt_raw >= 4166.0 && dt_raw <= 35000.0) {
			if (nv->vrr_dt_ema_us <= 0.0 || fabs(dt_raw - nv->vrr_dt_ema_us) > 650.0) {
				nv->vrr_dt_ema_us = dt_raw;
				nv->vrr_rate_cnt = 1;
			} else {
				nv->vrr_dt_ema_us += 0.25 * (dt_raw - nv->vrr_dt_ema_us);
				nv->vrr_rate_cnt++;
			}
			if (nv->pll_locked && nv->vrr_rate_cnt >= 12 &&
			    fabs(nv->vrr_dt_ema_us - nv->disp_period_us) > 0.03 * nv->disp_period_us) {
				int64_t base_k = slot_k >= 0 ? slot_k : (nv->k_ref + 1);
				nv->disp_period_us = nv->vrr_dt_ema_us;
				nv->track_nom_period_us = nv->vrr_dt_ema_us;
				nv->t_ref_us = ts;
				nv->k_ref = base_k;
				nv->last_drawn_k = base_k;
				nv->crystal_n = 0;
				nv->crystal_period_us = nv->vrr_dt_ema_us;
				nv->last_z_trim_us = 0.0;
				nv->step_cnt = 0;
				nv->vrr_rate_cnt = 0;
				nv->reacquire_req = 1;
				nv->prev_raw_swap_us = ts;
				pthread_mutex_unlock(&nv->mtx);
				return;
			}
		} else {
			nv->vrr_rate_cnt = 0;
		}
	}
	nv->prev_raw_swap_us = ts;

	double p_nom = nv->track_nom_period_us > 100.0 ? nv->track_nom_period_us : (1e6 / nv->req_disp_hz);
	if (!nv->pll_locked) {
		nv->disp_period_us = p_nom;
		nv->track_nom_period_us = p_nom;
		nv->t_ref_us = ts;
		nv->k_ref = slot_k >= 0 ? slot_k : 0;
		nv->last_drawn_k = nv->k_ref;
		nv->pll_locked = 1;
	} else {
		double p = nv->disp_period_us;
		int64_t dk = llround((ts - nv->t_ref_us) / p);
		if (dk >= 1 && dk <= 8) {
			double t_pred = nv->t_ref_us + (double)dk * p;
			double err = ts - t_pred;
			if (fabs(err) < PLL_OUTLIER_US) {
				nv->step_cnt = 0;
				nv->t_ref_us = t_pred + PLL_ALPHA * err;
				nv->k_ref += dk;
				if (dk == 1) {
					double np = p + PLL_BETA * err;
					if (np < p_nom * 0.995) np = p_nom * 0.995;
					if (np > p_nom * 1.005) np = p_nom * 1.005;
					nv->disp_period_us = np;
					if (fabs(err) < 1200.0) {
						if (nv->crystal_n == 0u) {
							nv->crystal_t0_us = ts;
							nv->crystal_k0 = nv->k_ref;
							nv->crystal_n = 1u;
						} else {
							int64_t span_k = nv->k_ref - nv->crystal_k0;
							if (span_k >= 1) {
								double span_p = (ts - nv->crystal_t0_us) / (double)span_k;
								if (span_p > p_nom * 0.994 && span_p < p_nom * 1.006) {
									nv->crystal_n++;
									if (nv->crystal_n <= 240u) nv->crystal_period_us = span_p;
									else nv->crystal_period_us += 0.005 * (span_p - nv->crystal_period_us);
								}
							}
						}
					}
				}
			} else {
				/* Genuine VRR phase step (>= 2.2 ms): require 4 consistent frames before snapping (nvst.c reacq=0) */
				double wrap_err = err;
				while (wrap_err > 0.5 * p) wrap_err -= p;
				while (wrap_err < -0.5 * p) wrap_err += p;
				if (nv->step_cnt > 0 && fabs(wrap_err - nv->step_err_us) < 400.0) nv->step_cnt++;
				else { nv->step_cnt = 1; nv->step_err_us = wrap_err; }
				if (nv->step_cnt >= 4) {
					int64_t new_k = slot_k >= 0 ? slot_k : (nv->k_ref + dk);
					nv->t_ref_us = ts;
					nv->k_ref = new_k;
					nv->last_drawn_k = new_k;
					nv->step_cnt = 0;
					nv->reacquire_req = 1;
				}
			}
		} else if (dk > 8 || dk < -4) {
			double cur_hz = nv->disp_period_us > 100.0 ? (1e6 / nv->disp_period_us) : nv->req_disp_hz;
			int seq = resolve_seq(nv->req_seq, cur_hz);
			const seq_desc *sd = &SEQ_TAB[seq];
			int64_t base_k = slot_k >= 0 ? slot_k : (nv->k_ref + (int64_t)sd->cycle);
			nv->t_ref_us = ts;
			nv->k_ref = base_k;
			nv->last_drawn_k = base_k;
			nv->step_cnt = 0;
			nv->reacquire_req = 1;
		}
	}
	pthread_mutex_unlock(&nv->mtx);
}

void nv3d_poll_input(nv3d_ctx *nv, int32_t out[3])
{
	out[0] = out[1] = out[2] = 0;
	if (!nv) return;
	pthread_mutex_lock(&nv->mtx);
	out[0] = nv->acc_wheel;
	out[1] = nv->acc_pressed_wheel;
	out[2] = nv->acc_button_presses;
	nv->acc_wheel = 0;
	nv->acc_pressed_wheel = 0;
	nv->acc_button_presses = 0;
	pthread_mutex_unlock(&nv->mtx);
}

/* Fill out[22]:
 * [0]=sent, [1]=errs, [2]=avg_usb_us, [3]=jitter_rms_us, [4]=eff_shutter_us,
 * [5]=disp_pll_hz, [6]=emit_hz, [7]=resolved_seq, [8]=hw_enabled, [9]=harmonic_lock,
 * [10]=p1431_in_spec, [11]=reacquires,
 * [12]=pres_attached, [13]=pres_meas_hz, [14]=pres_max_dt_ms, [15]=pres_gl_errs,
 * [16]=vrr_state (0=VSYNC, 1=VRR_LOCKED, 2=VRR_FALLBACK, 3=VRR_PROBING),
 * [17]=req_vrr_hz, [18]=crystal_hz, [19]=crystal_n,
 * [20]=usb_poll_hz (decimated 0xAA sync Hz), [21]=poll_div */
void nv3d_stats(nv3d_ctx *nv, double out[22])
{
	memset(out, 0, 22 * sizeof(double));
	if (!nv) return;
	pthread_mutex_lock(&nv->mtx);
	double dp = nv->disp_period_us > 1.0 ? nv->disp_period_us : (1e6 / nv->req_disp_hz);
	double dhz = 1e6 / dp;
	int seq = resolve_seq(nv->req_seq, dhz);
	double ehz = (nv->req_emit_override_hz >= 30.0)
	             ? nv->req_emit_override_hz
	             : (dhz / (double)SEQ_TAB[seq].div);
	double active_ehz = nv->hw_emit_hz > 1.0 ? nv->hw_emit_hz : ehz;
	int pdiv = nv->hw_poll_div >= 1 ? nv->hw_poll_div : 1;
	if (!nv->hw_initialized && nv->req_poll_hz >= 25.0 && nv->req_poll_hz < active_ehz - 0.5) {
		pdiv = (int)llround(active_ehz / nv->req_poll_hz);
		if (pdiv < 2) pdiv = 2;
		if (pdiv > 20) pdiv = 20;
	}
	out[0]  = (double)nv->sent;
	out[1]  = (double)nv->errs;
	out[2]  = nv->send_us_n ? nv->send_us_acc / (double)nv->send_us_n : 0.0;
	out[3]  = sqrt(nv->jitter_sq_ema);
	out[4]  = nv->eff_shutter_us;
	out[5]  = dhz;
	out[6]  = active_ehz;
	out[7]  = (double)seq;
	out[8]  = (double)nv->hw_enabled;
	out[9]  = (double)nv->harmonic_lock;
	out[10] = (double)nv->p1431_in_spec;
	out[11] = (double)nv->reacquires;
	out[18] = nv->crystal_period_us > 100.0 ? (1e6 / nv->crystal_period_us) : dhz;
	out[19] = (double)nv->crystal_n;
	out[20] = nv->hw_initialized ? nv->hw_usb_poll_hz : (active_ehz / (double)pdiv);
	out[21] = (double)pdiv;
	pthread_mutex_unlock(&nv->mtx);

	pthread_mutex_lock(&nv->pres_mtx);
	out[12] = (double)nv->pres_attached;
	out[13] = nv->pres_meas_hz;
	out[14] = nv->pres_max_dt_ms;
	out[15] = (double)nv->pres_gl_errs;
	out[16] = (double)nv->vrr_state;
	out[17] = nv->req_vrr_hz;
	pthread_mutex_unlock(&nv->pres_mtx);
}

double nv3d_max_shutter_us(double disp_hz, int seq, double emit_override_hz)
{
	if (disp_hz < 30.0) disp_hz = 30.0;
	if (disp_hz > 240.0) disp_hz = 240.0;
	int rs = resolve_seq(seq, disp_hz);
	double ehz = (emit_override_hz >= 30.0) ? emit_override_hz : (disp_hz / (double)SEQ_TAB[rs].div);
	if (ehz < 30.0) ehz = 30.0;
	double p = 1e6 / ehz;
	double m = p - NV_DELAY_MIN_US - band_corr_us(ehz) - NV_SEQ_GUARD_US;
	return m > NV_MIN_SHUTTER_US ? m : NV_MIN_SHUTTER_US;
}

void nv3d_close(nv3d_ctx *nv)
{
	if (!nv) return;
	if (nv->pres_attached) {
		nv3d_presenter_detach(nv);
	}
	if (nv->thr_started) {
		pthread_mutex_lock(&nv->mtx);
		nv->die = 1;
		nv->want_enabled = 0;
		pthread_cond_signal(&nv->cv);
		pthread_mutex_unlock(&nv->mtx);
		pthread_join(nv->thr, NULL);
	}
	pthread_mutex_destroy(&nv->pres_mtx);
	pthread_mutex_destroy(&nv->mtx);
	pthread_cond_destroy(&nv->cv);
	if (nv->dev) {
		libusb_release_interface(nv->dev, 0);
		libusb_close(nv->dev);
	}
	if (nv->ctx) libusb_exit(nv->ctx);
	free(nv);
}

int64_t nv3d_mono_ns(void)
{
	return now_ns();
}

/* ---- JNI Bridge for io.github.lasimeri.nv3dvision.NativeEmitter ---- */

JNIEXPORT jlong JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nOpen(
	JNIEnv *env, jclass cls, jstring jfw)
{
	(void)cls;
	const char *fw = jfw ? (*env)->GetStringUTFChars(env, jfw, NULL) : NULL;
	nv3d_ctx *nv = nv3d_open(fw);
	if (jfw && fw) (*env)->ReleaseStringUTFChars(env, jfw, fw);
	return (jlong)(intptr_t)nv;
}

JNIEXPORT jboolean JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nHasEmitter(
	JNIEnv *env, jclass cls, jlong ptr)
{
	(void)env; (void)cls;
	return nv3d_has_emitter((nv3d_ctx *)(intptr_t)ptr) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPresenterAttach(
	JNIEnv *env, jclass cls, jlong ptr)
{
	(void)env; (void)cls;
	return (jint)nv3d_presenter_attach((nv3d_ctx *)(intptr_t)ptr);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPresenterPublish(
	JNIEnv *env, jclass cls, jlong ptr, jint texL, jint texR, jint depthL, jint depthR,
	jint w, jint h, jboolean swapEyes, jboolean calCard, jint colMode, jboolean depthView, jfloat xtalk)
{
	(void)env; (void)cls;
	nv3d_presenter_publish((nv3d_ctx *)(intptr_t)ptr, (uint32_t)texL, (uint32_t)texR,
	                       (uint32_t)depthL, (uint32_t)depthR, (int)w, (int)h,
	                       swapEyes ? 1 : 0, calCard ? 1 : 0, (int)colMode,
	                       depthView ? 1 : 0, (float)xtalk);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPresenterSetFlags(
	JNIEnv *env, jclass cls, jlong ptr, jboolean swapEyes, jboolean calCard,
	jint colMode, jboolean depthView, jfloat xtalk)
{
	(void)env; (void)cls;
	nv3d_presenter_set_flags((nv3d_ctx *)(intptr_t)ptr, swapEyes ? 1 : 0, calCard ? 1 : 0,
	                         (int)colMode, depthView ? 1 : 0, (float)xtalk);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nSetVrr(
	JNIEnv *env, jclass cls, jlong ptr, jdouble vrrHz, jboolean vrrForce)
{
	(void)env; (void)cls;
	nv3d_set_vrr((nv3d_ctx *)(intptr_t)ptr, (double)vrrHz, vrrForce ? 1 : 0);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nNotifyFullscreen(
	JNIEnv *env, jclass cls, jlong ptr, jboolean isFullscreen)
{
	(void)env; (void)cls;
	nv3d_notify_fullscreen((nv3d_ctx *)(intptr_t)ptr, isFullscreen ? 1 : 0);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPresenterDetach(
	JNIEnv *env, jclass cls, jlong ptr)
{
	(void)env; (void)cls;
	nv3d_presenter_detach((nv3d_ctx *)(intptr_t)ptr);
}

JNIEXPORT jint JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nConfigure(
	JNIEnv *env, jclass cls, jlong ptr, jdouble disp_hz, jint seq,
	jdouble emit_override_hz, jdouble poll_hz, jdouble phase_us, jdouble shutter_us)
{
	(void)env; (void)cls;
	return (jint)nv3d_configure((nv3d_ctx *)(intptr_t)ptr, disp_hz, seq,
	                            emit_override_hz, poll_hz, phase_us, shutter_us);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nReacquire(
	JNIEnv *env, jclass cls, jlong ptr)
{
	(void)env; (void)cls;
	nv3d_reacquire((nv3d_ctx *)(intptr_t)ptr);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nSetHwPoll(
	JNIEnv *env, jclass cls, jlong ptr, jboolean on)
{
	(void)env; (void)cls;
	nv3d_set_hw_poll((nv3d_ctx *)(intptr_t)ptr, on ? 1 : 0);
}

JNIEXPORT jint JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nSetEnabled(
	JNIEnv *env, jclass cls, jlong ptr, jboolean on)
{
	(void)env; (void)cls;
	return (jint)nv3d_set_enabled((nv3d_ctx *)(intptr_t)ptr, on ? 1 : 0);
}

JNIEXPORT jlong JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPredictSlotPacked(
	JNIEnv *env, jclass cls, jlong ptr, jlong t_now_ns)
{
	(void)env; (void)cls;
	return (jlong)nv3d_predict_slot_packed((nv3d_ctx *)(intptr_t)ptr, (int64_t)t_now_ns);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nVblankHint(
	JNIEnv *env, jclass cls, jlong ptr, jlong t_swap_ns, jlong slot_k)
{
	(void)env; (void)cls;
	nv3d_vblank_hint((nv3d_ctx *)(intptr_t)ptr, (int64_t)t_swap_ns, (int64_t)slot_k);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPollInput(
	JNIEnv *env, jclass cls, jlong ptr, jintArray jout)
{
	(void)cls;
	int32_t tmp[3] = {0, 0, 0};
	nv3d_poll_input((nv3d_ctx *)(intptr_t)ptr, tmp);
	if (jout && (*env)->GetArrayLength(env, jout) >= 3) {
		(*env)->SetIntArrayRegion(env, jout, 0, 3, (const jint *)tmp);
	}
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nStats(
	JNIEnv *env, jclass cls, jlong ptr, jdoubleArray jout)
{
	(void)cls;
	double tmp[22];
	nv3d_stats((nv3d_ctx *)(intptr_t)ptr, tmp);
	if (jout) {
		jsize len = (*env)->GetArrayLength(env, jout);
		if (len > 22) len = 22;
		if (len > 0) (*env)->SetDoubleArrayRegion(env, jout, 0, len, tmp);
	}
}

JNIEXPORT jdouble JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nMaxShutterUs(
	JNIEnv *env, jclass cls, jdouble disp_hz, jint seq, jdouble emit_override_hz)
{
	(void)env; (void)cls;
	return (jdouble)nv3d_max_shutter_us(disp_hz, seq, emit_override_hz);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nClose(
	JNIEnv *env, jclass cls, jlong ptr)
{
	(void)env; (void)cls;
	nv3d_close((nv3d_ctx *)(intptr_t)ptr);
}

JNIEXPORT jlong JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nMonoNs(
	JNIEnv *env, jclass cls)
{
	(void)env; (void)cls;
	return (jlong)nv3d_mono_ns();
}
