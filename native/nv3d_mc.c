/* nv3d_mc.c (v4.8.0): 3-thread decoupled EGL presenter + spatial-blanked GLSL 330 Core + libusb-1.0
 * + Pigeonhole 5-slot ownership guard + GPU timeslice preemption + async PBO/SWAR color probe.
 *
 * The master clock is the DISPLAY, observed, never assumed. Every commit carries a
 * wp_presentation feedback request; the compositor answers with the instant that frame reached
 * the panel (kernel page-flip completion). Those instants drive the emitter PLL and define
 * which time slot each eye's image occupies. Measured on KWin 6.8.3 / NVIDIA 620.73 (2026-12-09,
 * tools/swapprobe.c): the instant a client calls eglSwapBuffers says nothing reliable about
 * the display instant (compositing adds 0.7 to 8.0 ms under variable refresh, drifting and
 * different per eye), so a sync derived from swap times goes in and out of phase.
 * NV3D_NO_FEEDBACK=1 disables display feedback, forcing the swap-time path for bisection.
 *
 * Thread 1 (Minecraft Render thread, surfaceless EGL_NO_SURFACE):
 *   Renders Left & Right eyes offscreen into triple-buffered RenderPearl GL textures and calls
 *   nv3d_presenter_publish(), which inserts a GLsync fence + glFlush() and returns immediately.
 *   Chunk loads, shader compiles and GC pauses do not stall the display or the emitter.
 *
 * Thread 2 (nv3d_present_thread, SCHED_RR prio 15, EGL_CONTEXT_PRIORITY_HIGH_IMG):
 *   Presents one frame per compositor cycle (default) with strictly alternating eyes, or paces
 *   commits on the CPU clock when a VRR target is set (the display then shows them at intervals
 *   the compositor chooses). Requests presentation feedback per commit and feeds each answer to
 *   nv3d_display_hint().
 *
 * Thread 3 (nv3d_pacer, SCHED_RR prio 20):
 *   Sends the 0xAA sync packets on the display PLL's timeline, decimated to 30..60 Hz so the
 *   FX2LP Timer 2 free-runs at Z (no period adaptation) and each packet is a phase nudge. The
 *   firmware clamps those nudges to 5.33 us after 66 packets, so every confirmed step of the
 *   display timeline rewrites the timing block (unclamped acquisition, commanded
 *   eye applied) instead of leaving the firmware to slew for seconds.
 */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GL/gl.h>
#include <dlfcn.h>
#include <errno.h>
#include <jni.h>
#include <libusb.h>
#include <link.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

/* Core GL 3.3 function pointers loaded dynamically via eglGetProcAddress */
typedef GLsync (*pfn_glFenceSync)(GLenum, GLbitfield);
typedef GLenum (*pfn_glClientWaitSync)(GLsync, GLbitfield, GLuint64);
typedef void   (*pfn_glDeleteSync)(GLsync);
typedef void   (*pfn_glBindFramebuffer)(GLenum, GLuint);
typedef void   (*pfn_glGenFramebuffers)(GLsizei, GLuint *);
typedef void   (*pfn_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void   (*pfn_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void   (*pfn_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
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
typedef void   (*pfn_glGenBuffers)(GLsizei, GLuint *);
typedef void   (*pfn_glDeleteBuffers)(GLsizei, const GLuint *);
typedef void   (*pfn_glBindBuffer)(GLenum, GLuint);
typedef void   (*pfn_glBufferData)(GLenum, ptrdiff_t, const void *, GLenum);
typedef void  *(*pfn_glMapBufferRange)(GLenum, ptrdiff_t, ptrdiff_t, GLbitfield);
typedef GLboolean (*pfn_glUnmapBuffer)(GLenum);

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER                0x8D40
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER           0x8CA8
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER           0x8CA9
#endif
#ifndef GL_TEXTURE2
#define GL_TEXTURE2                   0x84C2
#endif
#ifndef GL_TEXTURE3
#define GL_TEXTURE3                   0x84C3
#endif
#ifndef GL_RG16F
#define GL_RG16F                      0x822F
#endif
#ifndef GL_RG
#define GL_RG                         0x8227
#endif
#ifndef GL_R32F
#define GL_R32F                       0x822E
#endif
#ifndef GL_RED
#define GL_RED                        0x1903
#endif
#ifndef GL_HALF_FLOAT
#define GL_HALF_FLOAT                 0x140B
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
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE              0x812F
#endif
#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER          0x88EB
#endif
#ifndef GL_STREAM_READ
#define GL_STREAM_READ                0x88E1
#endif
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT               0x0001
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
#ifndef EGL_CONTEXT_PRIORITY_LEVEL_IMG
#define EGL_CONTEXT_PRIORITY_LEVEL_IMG         0x3100
#endif
#ifndef EGL_CONTEXT_PRIORITY_HIGH_IMG
#define EGL_CONTEXT_PRIORITY_HIGH_IMG          0x3101
#endif

static pfn_glFenceSync            p_glFenceSync;
static pfn_glClientWaitSync       p_glClientWaitSync;
static pfn_glDeleteSync           p_glDeleteSync;
static pfn_glBindFramebuffer      p_glBindFramebuffer;
static pfn_glGenFramebuffers      p_glGenFramebuffers;
static pfn_glDeleteFramebuffers   p_glDeleteFramebuffers;
static pfn_glFramebufferTexture2D p_glFramebufferTexture2D;
static pfn_glBlitFramebuffer      p_glBlitFramebuffer;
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
static pfn_glGenBuffers           p_glGenBuffers;
static pfn_glDeleteBuffers        p_glDeleteBuffers;
static pfn_glBindBuffer           p_glBindBuffer;
static pfn_glBufferData           p_glBufferData;
static pfn_glMapBufferRange       p_glMapBufferRange;
static pfn_glUnmapBuffer          p_glUnmapBuffer;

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
	p_glBlitFramebuffer      = (pfn_glBlitFramebuffer)eglGetProcAddress("glBlitFramebuffer");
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
	p_glGenBuffers           = (pfn_glGenBuffers)eglGetProcAddress("glGenBuffers");
	p_glDeleteBuffers        = (pfn_glDeleteBuffers)eglGetProcAddress("glDeleteBuffers");
	p_glBindBuffer           = (pfn_glBindBuffer)eglGetProcAddress("glBindBuffer");
	p_glBufferData           = (pfn_glBufferData)eglGetProcAddress("glBufferData");
	p_glMapBufferRange       = (pfn_glMapBufferRange)eglGetProcAddress("glMapBufferRange");
	p_glUnmapBuffer          = (pfn_glUnmapBuffer)eglGetProcAddress("glUnmapBuffer");
	return p_glFenceSync && p_glClientWaitSync && p_glDeleteSync &&
	       p_glBindFramebuffer && p_glGenFramebuffers && p_glDeleteFramebuffers &&
	       p_glFramebufferTexture2D && p_glBlitFramebuffer &&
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

/* Core 3.3 Col-Shut1px / Col-Shut2px / Full-Shut / Full-SBS (3840x1080) + Linear-Light Crosstalk Cancel */
static const char *STEREO_FS_SRC =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec4 fragColor;\n"
	"uniform sampler2D u_tex_self;\n"
	"uniform sampler2D u_tex_other;\n"
	"uniform int u_seq_eye;\n"
	"uniform int u_disp_eye;\n"
	"uniform int u_col_mode;\n"
	"uniform int u_cal_card;\n"
	"uniform float u_xtalk;\n"
	"uniform int u_win_w;\n"
	"uniform int u_win_h;\n"
	"uniform int u_sbs_1080;\n"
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
	"vec3 draw_cal_card(vec2 uv, int eye) {\n"
	"    vec2 p = vec2(uv.x, 1.0 - uv.y);\n"
	"    vec3 col = vec3(0.03, 0.03, 0.04);\n"
	"    if ((abs(p.x - 0.5) < 0.002 && abs(p.y - 0.5) < 0.05) ||\n"
	"        (abs(p.y - 0.5) < 0.003 && abs(p.x - 0.5) < 0.03)) {\n"
	"        col = vec3(0.0, 0.85, 0.35);\n"
	"    }\n"
	"    if (eye == 0) {\n"
	"        bool stem = (p.x >= 0.22 && p.x <= 0.26 && p.y >= 0.34 && p.y <= 0.66);\n"
	"        bool foot = (p.x >= 0.22 && p.x <= 0.36 && p.y >= 0.60 && p.y <= 0.66);\n"
	"        if (stem || foot) col = vec3(0.95);\n"
	"        if (p.x >= 0.08 && p.x <= 0.19 && p.y >= 0.38 && p.y <= 0.62) {\n"
	"            int bar = int(floor((p.x - 0.08) * 60.0)) & 1;\n"
	"            col = (bar == 0) ? vec3(0.95) : vec3(0.0);\n"
	"        }\n"
	"    } else {\n"
	"        bool stem = (p.x >= 0.64 && p.x <= 0.68 && p.y >= 0.34 && p.y <= 0.66);\n"
	"        bool topb = (p.x >= 0.64 && p.x <= 0.77 && p.y >= 0.34 && p.y <= 0.39);\n"
	"        bool midb = (p.x >= 0.64 && p.x <= 0.77 && p.y >= 0.48 && p.y <= 0.53);\n"
	"        bool rbar = (p.x >= 0.73 && p.x <= 0.77 && p.y >= 0.34 && p.y <= 0.53);\n"
	"        float dx = p.x - 0.68;\n"
	"        float dy = p.y - 0.50;\n"
	"        bool leg = (p.y >= 0.50 && p.y <= 0.66 && abs(dx - 0.55 * dy) < 0.022);\n"
	"        if (stem || topb || midb || rbar || leg) col = vec3(0.95);\n"
	"        if (p.x >= 0.81 && p.x <= 0.92 && p.y >= 0.38 && p.y <= 0.62) {\n"
	"            int bar = int(floor((p.x - 0.81) * 60.0)) & 1;\n"
	"            col = (bar == 0) ? vec3(0.95) : vec3(0.0);\n"
	"        }\n"
	"    }\n"
	"    return col;\n"
	"}\n"
	"\n"
	"void main() {\n"
	"    if (u_col_mode == 3) {\n"
	"        /* Full-SBS (3840x1080 exact 16:9+16:9 letterbox when u_sbs_1080!=0, or full height) */\n"
	"        float y_uv = v_uv.y;\n"
	"        if (u_sbs_1080 != 0 && u_win_w > 0 && u_win_h > 0) {\n"
	"            float target_h = float(u_win_w) * (9.0 / 32.0); /* 1080 px at 3840 wide */\n"
	"            if (float(u_win_h) > target_h + 1.5) {\n"
	"                float frac = target_h / float(u_win_h);\n"
	"                float y0 = 0.5 * (1.0 - frac);\n"
	"                if (v_uv.y < y0 || v_uv.y > (1.0 - y0)) {\n"
	"                    fragColor = vec4(0.0, 0.0, 0.0, 1.0);\n"
	"                    return;\n"
	"                }\n"
	"                y_uv = (v_uv.y - y0) / frac;\n"
	"            }\n"
	"        }\n"
	"        bool is_right_half = (v_uv.x >= 0.5);\n"
	"        vec2 sub_uv = vec2(is_right_half ? (v_uv.x - 0.5) * 2.0 : v_uv.x * 2.0, y_uv);\n"
	"        if (u_cal_card != 0) {\n"
	"            int ce = is_right_half ? (u_disp_eye ^ 1) : u_disp_eye;\n"
	"            fragColor = vec4(draw_cal_card(sub_uv, ce), 1.0);\n"
	"            return;\n"
	"        }\n"
	"        vec3 col = is_right_half ? textureLod(u_tex_other, sub_uv, 0.0).rgb\n"
	"                                 : textureLod(u_tex_self,  sub_uv, 0.0).rgb;\n"
	"        fragColor = vec4(col, 1.0);\n"
	"        return;\n"
	"    }\n"
	"    if (u_col_mode != 2) {\n"
	"        /* Branchless bitwise spatial blanking for modes {0,1,4,5,6,7} (3=Full-SBS returned above):\n"
	"         *   0=Col-Shut1px (x&1), 1=Col-Shut2px ((x>>1)&1),\n"
	"         *   4=Row-Shut1px (y&1), 5=Row-Shut2px ((y>>1)&1),\n"
	"         *   6=Check-1px ((x^y)&1), 7=Check-2px (((x>>1)^(y>>1))&1).\n"
	"         * Row-Shut and Checkerboard modes keep Left/Right on disjoint pixels (zero L<->R VA\n"
	"         * transitions) while balancing horizontal 1-col / 2-col VA polarity inversion 50/50. */\n"
	"        int px = int(gl_FragCoord.x);\n"
	"        int py = int(gl_FragCoord.y);\n"
	"        int sh = u_col_mode & 1;\n"
	"        int useX = (0xC3 >> u_col_mode) & 1;\n"
	"        int useY = (u_col_mode >> 2) & 1;\n"
	"        int maskBit = (((px >> sh) & useX) ^ ((py >> sh) & useY)) & 1;\n"
	"        if (maskBit != u_seq_eye) {\n"
	"            fragColor = vec4(0.0, 0.0, 0.0, 1.0);\n"
	"            return;\n"
	"        }\n"
	"    }\n"
	"    if (u_cal_card != 0) {\n"
	"        fragColor = vec4(draw_cal_card(v_uv, u_disp_eye), 1.0);\n"
	"        return;\n"
	"    }\n"
	"    vec3 cSelf  = textureLod(u_tex_self,  v_uv, 0.0).rgb;\n"
	"    vec3 cOther = textureLod(u_tex_other, v_uv, 0.0).rgb;\n"
	"    fragColor = vec4(cancel_xtalk(cSelf, cOther, u_xtalk), 1.0);\n"
	"}\n";

/* DIBR Pass 1: Depth Linearization (MC D32F GL_ZERO_TO_ONE or DA-V2 R32F) + Variance-Clipped
 * Joint-Bilateral Temporal Depth Stabilization + 1px Foreground Edge Dilation -> RG16F */
static const char *DIBR_STAB_FS_SRC =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec2 outDepth;\n"
	"uniform sampler2D u_color_cur;\n"
	"uniform sampler2D u_color_prev;\n"
	"uniform sampler2D u_depth_src;\n"
	"uniform sampler2D u_depth_prev;\n"
	"uniform int u_depth_mode;   /* 0=MC D32F hardware Z, 1=Depth Anything V2 normalized [0..1] */\n"
	"uniform float u_proj_m22;\n"
	"uniform float u_proj_m32;\n"
	"uniform float u_stab_alpha;\n"
	"uniform int u_has_hist;\n"
	"uniform float u_texel_x;\n"
	"uniform float u_texel_y;\n"
	"\n"
	"float read_inv_z(vec2 uv) {\n"
	"    float raw = textureLod(u_depth_src, uv, 0.0).r;\n"
	"    if (u_depth_mode == 1) {\n"
	"        /* Depth Anything V2 relative inverse depth [0=sky/far .. 1=near] mapped to [0 .. 2.2] */\n"
	"        return clamp(raw * 2.2, 0.0, 2.5);\n"
	"    }\n"
	"    /* Exact GL_ZERO_TO_ONE perspective inverse distance: 1/dist = (z_ndc + m22) / m32 */\n"
	"    float denom = (abs(u_proj_m32) > 1e-6) ? u_proj_m32 : 0.05;\n"
	"    return clamp((raw + u_proj_m22) / denom, 0.0, 6.0);\n"
	"}\n"
	"\n"
	"void main() {\n"
	"    float d_c = read_inv_z(v_uv);\n"
	"    float d_sum = 0.0, d_sq = 0.0, d_max = d_c;\n"
	"    for (int dy = -1; dy <= 1; dy++) {\n"
	"        for (int dx = -1; dx <= 1; dx++) {\n"
	"            vec2 o = vec2(float(dx) * u_texel_x, float(dy) * u_texel_y);\n"
	"            float d = read_inv_z(v_uv + o);\n"
	"            d_sum += d;\n"
	"            d_sq  += d * d;\n"
	"            d_max  = max(d_max, d);\n"
	"        }\n"
	"    }\n"
	"    float d_mean = d_sum * (1.0 / 9.0);\n"
	"    float d_var  = max(0.0, d_sq * (1.0 / 9.0) - d_mean * d_mean);\n"
	"    float d_std  = sqrt(d_var);\n"
	"    float d_stab = d_c;\n"
	"    if (u_has_hist != 0 && u_stab_alpha > 1e-3) {\n"
	"        float d_prev = textureLod(u_depth_prev, v_uv, 0.0).r;\n"
	"        vec3 c_cur   = textureLod(u_color_cur,  v_uv, 0.0).rgb;\n"
	"        vec3 c_prev  = textureLod(u_color_prev, v_uv, 0.0).rgb;\n"
	"        float d_lo   = max(0.0, d_mean - 1.5 * d_std - 0.02);\n"
	"        float d_hi   = d_mean + 1.5 * d_std + 0.02;\n"
	"        float d_clip = clamp(d_prev, d_lo, d_hi);\n"
	"        float cdiff  = length(c_cur - c_prev);\n"
	"        float ddiff  = abs(d_c - d_prev);\n"
	"        float w_hist = clamp(u_stab_alpha, 0.0, 0.95) * exp(-cdiff * 14.0) * exp(-ddiff * 10.0);\n"
	"        d_stab = mix(d_c, d_clip, w_hist);\n"
	"    }\n"
	"    float d_dil = (d_max - d_stab > 0.06) ? d_max : d_stab;\n"
	"    outDepth = vec2(d_stab, d_dil);\n"
	"}\n";

/* DIBR Pass 2: Foreground-Priority 32-Step Inverse Disparity Search + 3-Step Bisection +
 * Disocclusion Hole Mask (alpha=1.0 valid, alpha=0.0 disocclusion hole -> NEVER smears FG!) */
static const char *DIBR_WARP_FS_SRC =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec4 outWarp;\n"
	"uniform sampler2D u_color;\n"
	"uniform sampler2D u_stab_depth;\n"
	"uniform float u_eye_sign;   /* -1.0 = Left, +1.0 = Right */\n"
	"uniform float u_disp_scale; /* m00 * eff_ipd * 0.25 */\n"
	"uniform float u_inv_conv;   /* 1.0 / conv */\n"
	"uniform float u_max_shift;  /* <= 0.0325 UV per eye (6.5% total sep) */\n"
	"\n"
	"float calc_shift(float inv_z) {\n"
	"    float s = -u_eye_sign * u_disp_scale * (inv_z - u_inv_conv);\n"
	"    return clamp(s, -u_max_shift, u_max_shift);\n"
	"}\n"
	"\n"
	"void main() {\n"
	"    const int STEPS = 32;\n"
	"    float span = 2.0 * u_max_shift;\n"
	"    float dx = span / float(STEPS);\n"
	"    float x_start = v_uv.x - u_max_shift;\n"
	"    float best_src = -1.0;\n"
	"    float best_d = -1.0;\n"
	"    float bg_src = clamp(v_uv.x + u_eye_sign * u_disp_scale * u_inv_conv, 0.0, 1.0);\n"
	"    float bg_d = 1e6;\n"
	"\n"
	"    float x0 = clamp(x_start, 0.0, 1.0);\n"
	"    float d0 = textureLod(u_stab_depth, vec2(x0, v_uv.y), 0.0).g;\n"
	"    float f0 = x0 + calc_shift(d0) - v_uv.x;\n"
	"    for (int i = 1; i <= STEPS; i++) {\n"
	"        float x1 = clamp(x_start + float(i) * dx, 0.0, 1.0);\n"
	"        float d1 = textureLod(u_stab_depth, vec2(x1, v_uv.y), 0.0).g;\n"
	"        float f1 = x1 + calc_shift(d1) - v_uv.x;\n"
	"        if (d1 < bg_d) { bg_d = d1; bg_src = x1; }\n"
	"        if ((f0 <= 0.0 && f1 >= 0.0) || (f0 >= 0.0 && f1 <= 0.0)) {\n"
	"            /* Reject stretched depth-cliff bridges (disocclusion gap between FG and BG!) */\n"
	"            float jump = abs(d1 - d0);\n"
	"            float avg_d = 0.5 * (d0 + d1);\n"
	"            if (jump < max(0.18, avg_d * 0.45)) {\n"
	"                float lo = x0, hi = x1, flo = f0;\n"
	"                for (int b = 0; b < 3; b++) {\n"
	"                    float mid = 0.5 * (lo + hi);\n"
	"                    float dm  = textureLod(u_stab_depth, vec2(mid, v_uv.y), 0.0).g;\n"
	"                    float fm  = mid + calc_shift(dm) - v_uv.x;\n"
	"                    if ((flo <= 0.0 && fm <= 0.0) || (flo >= 0.0 && fm >= 0.0)) { lo = mid; flo = fm; }\n"
	"                    else { hi = mid; }\n"
	"                }\n"
	"                float xm = 0.5 * (lo + hi);\n"
	"                float dm = textureLod(u_stab_depth, vec2(xm, v_uv.y), 0.0).g;\n"
	"                if (dm > best_d) { best_d = dm; best_src = xm; }\n"
	"            }\n"
	"        }\n"
	"        x0 = x1; d0 = d1; f0 = f1;\n"
	"    }\n"
	"    if (best_src >= 0.0) {\n"
	"        vec3 col = textureLod(u_color, vec2(best_src, v_uv.y), 0.0).rgb;\n"
	"        outWarp = vec4(col, 1.0);\n"
	"    } else {\n"
	"        vec3 bg = textureLod(u_color, vec2(bg_src, v_uv.y), 0.0).rgb;\n"
	"        outWarp = vec4(bg, 0.0); /* alpha=0 signals occlusion inpainting pass */\n"
	"    }\n"
	"}\n";

/* DIBR Pass 3: Depth-Aware Background-Biased Multi-Scale Occlusion Reconstruction & Inpainting */
static const char *DIBR_INPAINT_FS_SRC =
	"#version 330 core\n"
	"in vec2 v_uv;\n"
	"out vec4 outEye;\n"
	"uniform sampler2D u_warp_tex;\n"
	"uniform sampler2D u_stab_depth;\n"
	"uniform float u_texel_x;\n"
	"uniform float u_texel_y;\n"
	"\n"
	"void main() {\n"
	"    vec4 center = textureLod(u_warp_tex, v_uv, 0.0);\n"
	"    if (center.a >= 0.99) {\n"
	"        outEye = vec4(center.rgb, 1.0);\n"
	"        return;\n"
	"    }\n"
	"    /* Multi-scale directional scan: find valid neighbors & strictly favor BACKGROUND (min inv_z) */\n"
	"    const float RAYS_X[8] = float[8](-1.0, 1.0,  0.0, 0.0, -0.707, 0.707, -0.707, 0.707);\n"
	"    const float RAYS_Y[8] = float[8]( 0.0, 0.0, -1.0, 1.0, -0.707,-0.707,  0.707, 0.707);\n"
	"    const float DISTS[9]  = float[9](1.0, 2.0, 4.0, 7.0, 11.0, 16.0, 24.0, 34.0, 48.0);\n"
	"    vec3  hit_col[8];\n"
	"    float hit_d[8];\n"
	"    float hit_dist[8];\n"
	"    int   hit_ok[8];\n"
	"    float min_bg_d = 1e6;\n"
	"    int   any_hit = 0;\n"
	"\n"
	"    for (int r = 0; r < 8; r++) {\n"
	"        hit_ok[r] = 0;\n"
	"        int max_s = (r < 2) ? 9 : 6; /* Deeper epipolar horizontal reach */\n"
	"        for (int s = 0; s < max_s; s++) {\n"
	"            float dist = DISTS[s];\n"
	"            vec2 suv = clamp(v_uv + vec2(RAYS_X[r] * dist * u_texel_x, RAYS_Y[r] * dist * u_texel_y), 0.0, 1.0);\n"
	"            vec4 smp = textureLod(u_warp_tex, suv, 0.0);\n"
	"            if (smp.a >= 0.99) {\n"
	"                float d = textureLod(u_stab_depth, suv, 0.0).r;\n"
	"                hit_col[r]  = smp.rgb;\n"
	"                hit_d[r]    = d;\n"
	"                hit_dist[r] = dist;\n"
	"                hit_ok[r]   = 1;\n"
	"                min_bg_d    = min(min_bg_d, d);\n"
	"                any_hit     = 1;\n"
	"                break;\n"
	"            }\n"
	"        }\n"
	"    }\n"
	"    if (any_hit == 0) {\n"
	"        outEye = vec4(center.rgb, 1.0);\n"
	"        return;\n"
	"    }\n"
	"    vec3 acc = vec3(0.0);\n"
	"    float wsum = 0.0;\n"
	"    for (int r = 0; r < 8; r++) {\n"
	"        if (hit_ok[r] == 0) continue;\n"
	"        float epipolar_boost = (r < 2) ? 1.6 : 1.0;\n"
	"        float w = epipolar_boost * exp(-(hit_d[r] - min_bg_d) * 24.0) / (hit_dist[r] + 0.75);\n"
	"        acc  += hit_col[r] * w;\n"
	"        wsum += w;\n"
	"    }\n"
	"    vec3 fill = (wsum > 1e-6) ? (acc / wsum) : center.rgb;\n"
	"    outEye = vec4(fill, 1.0);\n"
	"}\n";

typedef struct {
	GLuint prog;
	GLuint vao;
	GLuint samp_nearest;
	GLuint samp_linear;
	GLint loc_tex_self;
	GLint loc_tex_other;
	GLint loc_seq_eye;
	GLint loc_disp_eye;
	GLint loc_col_mode;
	GLint loc_cal_card;
	GLint loc_xtalk;
	GLint loc_win_w;
	GLint loc_win_h;
	GLint loc_sbs_1080;
} stereo_gl_pipe;

typedef struct {
	int ok;
	int w, h;
	int hist_idx;
	int has_hist;
	GLuint fbo;
	GLuint fbo_down;
	GLuint prog_stab;
	GLuint prog_warp;
	GLuint prog_inpaint;
	GLuint stab_tex[2];   /* RG16F ping-pong stabilized depth */
	GLuint prev_col_tex;  /* RGBA8 previous frame color for temporal disocclusion check */
	GLuint warp_tex;      /* RGBA8 warped eye + hole alpha mask */
	GLuint eye_tex[2];    /* RGBA8 inpainted Left/Right output textures */
	GLuint down_tex;      /* RGBA8 518x294 downscale for Depth Anything V2 */
	GLuint dav2_tex;      /* R32F 518x294 Depth Anything V2 inverse depth */
	/* Cached uniform locations */
	GLint s_color_cur, s_color_prev, s_depth_src, s_depth_prev;
	GLint s_depth_mode, s_proj_m22, s_proj_m32, s_stab_alpha, s_has_hist, s_tx, s_ty;
	GLint w_color, w_stab_depth, w_eye_sign, w_disp_scale, w_inv_conv, w_max_shift;
	GLint i_warp_tex, i_stab_depth, i_tx, i_ty;
} dibr_gl_pipe;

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

	gp->prog          = prog;
	gp->loc_tex_self  = p_glGetUniformLocation(prog, "u_tex_self");
	gp->loc_tex_other = p_glGetUniformLocation(prog, "u_tex_other");
	gp->loc_seq_eye   = p_glGetUniformLocation(prog, "u_seq_eye");
	gp->loc_disp_eye  = p_glGetUniformLocation(prog, "u_disp_eye");
	gp->loc_col_mode  = p_glGetUniformLocation(prog, "u_col_mode");
	gp->loc_cal_card  = p_glGetUniformLocation(prog, "u_cal_card");
	gp->loc_xtalk     = p_glGetUniformLocation(prog, "u_xtalk");
	gp->loc_win_w     = p_glGetUniformLocation(prog, "u_win_w");
	gp->loc_win_h     = p_glGetUniformLocation(prog, "u_win_h");
	gp->loc_sbs_1080  = p_glGetUniformLocation(prog, "u_sbs_1080");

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
                                int nearest, int seq_eye, int disp_eye,
                                int col_mode, int cal_card, float xtalk,
                                int win_w, int win_h, int sbs_1080)
{
	p_glUseProgram(gp->prog);
	p_glBindVertexArray(gp->vao);
	p_glUniform1i(gp->loc_seq_eye, seq_eye & 1);
	p_glUniform1i(gp->loc_disp_eye, disp_eye & 1);
	p_glUniform1i(gp->loc_col_mode, col_mode);
	p_glUniform1i(gp->loc_cal_card, cal_card ? 1 : 0);
	p_glUniform1f(gp->loc_xtalk, xtalk);
	p_glUniform1i(gp->loc_win_w, win_w);
	p_glUniform1i(gp->loc_win_h, win_h);
	p_glUniform1i(gp->loc_sbs_1080, sbs_1080 ? 1 : 0);

	GLuint samp = nearest ? gp->samp_nearest : gp->samp_linear;
	p_glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, cal_card ? 0u : tex_self);
	p_glBindSampler(0, samp);
	p_glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, cal_card ? 0u : tex_other);
	p_glBindSampler(1, samp);

	glDrawArrays(GL_TRIANGLES, 0, 3);
}

static GLuint link_fs_program(const char *fs_src)
{
	GLuint vs = compile_shader_stage(GL_VERTEX_SHADER, STEREO_VS_SRC);
	if (!vs) return 0;
	GLuint fs = compile_shader_stage(GL_FRAGMENT_SHADER, fs_src);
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
		fprintf(stderr, "[nv3d_mc] DIBR program link error: %s\n", log);
		p_glDeleteProgram(prog);
		return 0;
	}
	return prog;
}

static int dibr_gl_pipe_init(dibr_gl_pipe *dp)
{
	memset(dp, 0, sizeof *dp);
	dp->prog_stab    = link_fs_program(DIBR_STAB_FS_SRC);
	dp->prog_warp    = link_fs_program(DIBR_WARP_FS_SRC);
	dp->prog_inpaint = link_fs_program(DIBR_INPAINT_FS_SRC);
	if (!dp->prog_stab || !dp->prog_warp || !dp->prog_inpaint) return 0;

	p_glGenFramebuffers(1, &dp->fbo);
	p_glGenFramebuffers(1, &dp->fbo_down);

	dp->s_color_cur  = p_glGetUniformLocation(dp->prog_stab, "u_color_cur");
	dp->s_color_prev = p_glGetUniformLocation(dp->prog_stab, "u_color_prev");
	dp->s_depth_src  = p_glGetUniformLocation(dp->prog_stab, "u_depth_src");
	dp->s_depth_prev = p_glGetUniformLocation(dp->prog_stab, "u_depth_prev");
	dp->s_depth_mode = p_glGetUniformLocation(dp->prog_stab, "u_depth_mode");
	dp->s_proj_m22   = p_glGetUniformLocation(dp->prog_stab, "u_proj_m22");
	dp->s_proj_m32   = p_glGetUniformLocation(dp->prog_stab, "u_proj_m32");
	dp->s_stab_alpha = p_glGetUniformLocation(dp->prog_stab, "u_stab_alpha");
	dp->s_has_hist   = p_glGetUniformLocation(dp->prog_stab, "u_has_hist");
	dp->s_tx         = p_glGetUniformLocation(dp->prog_stab, "u_texel_x");
	dp->s_ty         = p_glGetUniformLocation(dp->prog_stab, "u_texel_y");
	p_glUseProgram(dp->prog_stab);
	p_glUniform1i(dp->s_color_cur, 0);
	p_glUniform1i(dp->s_color_prev, 1);
	p_glUniform1i(dp->s_depth_src, 2);
	p_glUniform1i(dp->s_depth_prev, 3);

	dp->w_color      = p_glGetUniformLocation(dp->prog_warp, "u_color");
	dp->w_stab_depth = p_glGetUniformLocation(dp->prog_warp, "u_stab_depth");
	dp->w_eye_sign   = p_glGetUniformLocation(dp->prog_warp, "u_eye_sign");
	dp->w_disp_scale = p_glGetUniformLocation(dp->prog_warp, "u_disp_scale");
	dp->w_inv_conv   = p_glGetUniformLocation(dp->prog_warp, "u_inv_conv");
	dp->w_max_shift  = p_glGetUniformLocation(dp->prog_warp, "u_max_shift");
	p_glUseProgram(dp->prog_warp);
	p_glUniform1i(dp->w_color, 0);
	p_glUniform1i(dp->w_stab_depth, 1);

	dp->i_warp_tex   = p_glGetUniformLocation(dp->prog_inpaint, "u_warp_tex");
	dp->i_stab_depth = p_glGetUniformLocation(dp->prog_inpaint, "u_stab_depth");
	dp->i_tx         = p_glGetUniformLocation(dp->prog_inpaint, "u_texel_x");
	dp->i_ty         = p_glGetUniformLocation(dp->prog_inpaint, "u_texel_y");
	p_glUseProgram(dp->prog_inpaint);
	p_glUniform1i(dp->i_warp_tex, 0);
	p_glUniform1i(dp->i_stab_depth, 1);
	p_glUseProgram(0);

	/* Fixed 518x294 downscale + R32F Depth Anything V2 texture */
	glGenTextures(1, &dp->down_tex);
	glBindTexture(GL_TEXTURE_2D, dp->down_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 518, 294, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenTextures(1, &dp->dav2_tex);
	glBindTexture(GL_TEXTURE_2D, dp->dav2_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 518, 294, 0, GL_RED, GL_FLOAT, NULL);
	glBindTexture(GL_TEXTURE_2D, 0);

	dp->ok = 1;
	return 1;
}

static void dibr_gl_pipe_ensure_size(dibr_gl_pipe *dp, int w, int h)
{
	if (!dp->ok || w <= 0 || h <= 0) return;
	if (dp->w == w && dp->h == h && dp->eye_tex[0]) return;
	if (dp->stab_tex[0])  glDeleteTextures(2, dp->stab_tex);
	if (dp->prev_col_tex) glDeleteTextures(1, &dp->prev_col_tex);
	if (dp->warp_tex)     glDeleteTextures(1, &dp->warp_tex);
	if (dp->eye_tex[0])   glDeleteTextures(2, dp->eye_tex);

	glGenTextures(2, dp->stab_tex);
	for (int i = 0; i < 2; i++) {
		glBindTexture(GL_TEXTURE_2D, dp->stab_tex[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, w, h, 0, GL_RG, GL_HALF_FLOAT, NULL);
	}
	glGenTextures(1, &dp->prev_col_tex);
	glBindTexture(GL_TEXTURE_2D, dp->prev_col_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

	glGenTextures(1, &dp->warp_tex);
	glBindTexture(GL_TEXTURE_2D, dp->warp_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

	glGenTextures(2, dp->eye_tex);
	for (int i = 0; i < 2; i++) {
		glBindTexture(GL_TEXTURE_2D, dp->eye_tex[i]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	dp->w = w;
	dp->h = h;
	dp->has_hist = 0;
	dp->hist_idx = 0;
}

static void dibr_gl_pipe_destroy(dibr_gl_pipe *dp)
{
	if (dp->stab_tex[0])  glDeleteTextures(2, dp->stab_tex);
	if (dp->prev_col_tex) glDeleteTextures(1, &dp->prev_col_tex);
	if (dp->warp_tex)     glDeleteTextures(1, &dp->warp_tex);
	if (dp->eye_tex[0])   glDeleteTextures(2, dp->eye_tex);
	if (dp->down_tex)     glDeleteTextures(1, &dp->down_tex);
	if (dp->dav2_tex)     glDeleteTextures(1, &dp->dav2_tex);
	if (dp->fbo)          p_glDeleteFramebuffers(1, &dp->fbo);
	if (dp->fbo_down)     p_glDeleteFramebuffers(1, &dp->fbo_down);
	if (dp->prog_stab)    p_glDeleteProgram(dp->prog_stab);
	if (dp->prog_warp)    p_glDeleteProgram(dp->prog_warp);
	if (dp->prog_inpaint) p_glDeleteProgram(dp->prog_inpaint);
	memset(dp, 0, sizeof *dp);
}

static void dibr_gl_pipe_run(dibr_gl_pipe *dp, const stereo_gl_pipe *sp,
                             GLuint color_tex, GLuint depth_tex, int w, int h,
                             int depth_mode, float m00, float m22, float m32,
                             float ipd, float conv, float stab_alpha)
{
	dibr_gl_pipe_ensure_size(dp, w, h);
	if (!dp->ok || !dp->eye_tex[0]) return;

	int cur = dp->hist_idx;
	int prev = cur ^ 1;
	float tx = 1.0f / (float)w;
	float ty = 1.0f / (float)h;

	p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dp->fbo);
	p_glBindVertexArray(sp->vao);
	glViewport(0, 0, w, h);

	/* Pass 1: Linearize depth + Temporal Depth Stabilization -> stab_tex[cur] */
	p_glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dp->stab_tex[cur], 0);
	p_glUseProgram(dp->prog_stab);
	p_glUniform1i(dp->s_depth_mode, depth_mode ? 1 : 0);
	p_glUniform1f(dp->s_proj_m22, m22);
	p_glUniform1f(dp->s_proj_m32, m32);
	p_glUniform1f(dp->s_stab_alpha, stab_alpha);
	p_glUniform1i(dp->s_has_hist, dp->has_hist ? 1 : 0);
	p_glUniform1f(dp->s_tx, tx);
	p_glUniform1f(dp->s_ty, ty);

	p_glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, color_tex);          p_glBindSampler(0, sp->samp_nearest);
	p_glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, dp->prev_col_tex);   p_glBindSampler(1, sp->samp_nearest);
	p_glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, depth_tex);          p_glBindSampler(2, depth_mode ? sp->samp_linear : sp->samp_nearest);
	p_glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, dp->stab_tex[prev]); p_glBindSampler(3, sp->samp_nearest);
	glDrawArrays(GL_TRIANGLES, 0, 3);

	/* Compute safe GDC 2011 stereo disparity scale (<= 6.5% total screen width = 0.0325 UV/eye) */
	float abs_m00 = fabsf(m00) > 0.20f ? fabsf(m00) : 0.803f;
	float safe_conv = conv > 0.50f ? conv : 2.0f;
	float inv_conv = (depth_mode == 1) ? 0.45f : (1.0f / safe_conv);
	float disp_scale = (depth_mode == 1)
	                   ? fminf(0.028f, fabsf(ipd) * 0.14f)
	                   : (abs_m00 * fabsf(ipd) * 0.25f);
	float max_shift = 0.0325f;

	/* Pass 2 & Pass 3 for Left (eye=0, sign=-1) and Right (eye=1, sign=+1) */
	for (int e = 0; e < 2; e++) {
		float esign = (e == 0) ? -1.0f : 1.0f;
		p_glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dp->warp_tex, 0);
		p_glUseProgram(dp->prog_warp);
		p_glUniform1f(dp->w_eye_sign, esign);
		p_glUniform1f(dp->w_disp_scale, disp_scale);
		p_glUniform1f(dp->w_inv_conv, inv_conv);
		p_glUniform1f(dp->w_max_shift, max_shift);
		p_glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, color_tex);         p_glBindSampler(0, sp->samp_linear);
		p_glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, dp->stab_tex[cur]); p_glBindSampler(1, sp->samp_linear);
		glDrawArrays(GL_TRIANGLES, 0, 3);

		p_glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dp->eye_tex[e], 0);
		p_glUseProgram(dp->prog_inpaint);
		p_glUniform1f(dp->i_tx, tx);
		p_glUniform1f(dp->i_ty, ty);
		p_glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, dp->warp_tex);      p_glBindSampler(0, sp->samp_nearest);
		p_glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, dp->stab_tex[cur]); p_glBindSampler(1, sp->samp_nearest);
		glDrawArrays(GL_TRIANGLES, 0, 3);
	}

	/* Snapshot current color into prev_col_tex for next frame's temporal disocclusion check */
	p_glBindFramebuffer(GL_READ_FRAMEBUFFER, dp->fbo_down);
	p_glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex, 0);
	p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dp->fbo);
	p_glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dp->prev_col_tex, 0);
	p_glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

	dp->hist_idx = prev;
	dp->has_hist = 1;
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

	NV3D_COL_1PX      = 0,
	NV3D_COL_2PX      = 1,
	NV3D_COL_FULL     = 2,
	NV3D_COL_SBS      = 3,
	NV3D_COL_ROW_1PX  = 4,
	NV3D_COL_ROW_2PX  = 5,
	NV3D_COL_CHK_1PX  = 6,
	NV3D_COL_CHK_2PX  = 7,

	NV3D_RENDER_DUAL      = 0,
	NV3D_RENDER_DIBR_Z    = 1,
	NV3D_RENDER_DIBR_DAV2 = 2,

	NV3D_VRR_VSYNC     = 0,
	NV3D_VRR_LOCKED    = 1,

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

/* Display PLL (input: wp_presentation instants, kernel flip timestamps with about +/-40 us of
 * noise at the native rate, so the phase gain can be 2.7x the swap-time loop's). At the native
 * rate the period is not tracked by an integral term: under variable refresh every late flip
 * shifts all later flips (deviations are only positive), which drags an integrator up to
 * 1227 ppm off the true period (measured in game, 93 s, 16 steps). The period is the mode's
 * minimum frame time, measured from clean runs only (DPER_*), and the loop corrects phase only.
 * Under variable refresh flips cannot land closer than one period, so a late flip is never
 * undone; timestamp noise is about +/-40 us, far below 400 us, so one native frame above
 * 400 us is a confirmed timeline move: the PLL re-anchors on the measured instant and wakes
 * the USB pacer immediately for a 2-packet re-lock burst. The firmware slews phase at most
 * 5.33 us per sync packet (about 256 us/s), so a shift above 400 us would take it more than
 * about 1.5 s; an immediate reacquire lands in 2 to 15 ms. CPU-paced commits scatter by
 * milliseconds around their grid, so that mode keeps 2200 us, 400 us agreement and 4 frames.
 * The native rate follower requires 36 consecutive intervals within 200 us before adopting a
 * new mode period, preventing loading-stall jitter from hijacking disp_period_us. */
static const double DPLL_ALPHA           = 0.08;
static const double DPLL_STEP_NATIVE_US  = 400.0;
static const double DPLL_MATCH_NATIVE_US = 150.0;
static const double DPLL_MATCH_PACED_US  = 400.0;
static const int    DPLL_CONFIRM_NATIVE  = 1;
static const int    DPLL_CONFIRM_PACED   = 4;
static const int    DPLL_RATE_CONFIRM    = 36;
static const double DPLL_RATE_MATCH_US   = 200.0;

/* Native period estimator. The period is the mode's minimum frame time, and only frames that
 * are not late show it; instants carry about +/-40 us of noise.
 * - A clean run is consecutive slots whose interval is within 150 us of the reference (the
 *   estimate, else the nominal period); any other frame closes it, as do 63 intervals.
 * - Lateness that passes that test (tens of us, under the noise of one interval) still shifts
 *   every later frame. When a run closes, it is cut at its most likely level step (least squares
 *   with a common slope and one step, against no step) while the F ratio exceeds 12, recursively:
 *   a 50 us step in the middle of 64 frames scores about 25. A false cut only shortens a piece.
 * - A piece of at least 24 intervals yields its least-squares slope (noise 12 sigma^2 / n^3)
 *   weighted by its information sum (x - mean)^2.
 * - The estimate is the weighted lower median of the last 255 samples: a step left inside a
 *   piece only biases its sample upward, and the median discards the minority it leaves. */
static const double DPER_CLEAN_US = 150.0;
static const double DPER_SPLIT_F  = 12.0;
enum { DPER_MIN_N = 24, DPER_RING = 64, DPER_MAX_N = DPER_RING - 1, DPER_KEEP = 255 };
/* crystal_n published with an estimate: passes the pacer's validity test (>= 180). */
static const uint64_t DPER_VALID_N = 256u;

/* ---- wp_presentation (stable presentation-time protocol), declared by hand so the build
 *      needs libwayland-client only (no wayland-protocols, no wayland-scanner) ---- */

static const struct wl_interface nv3d_wp_feedback_interface;

static const struct wl_interface *nv3d_wp_types[] = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	&wl_surface_interface, &nv3d_wp_feedback_interface,
	&wl_output_interface,
};

static const struct wl_message nv3d_wp_presentation_requests[] = {
	{ "destroy", "", nv3d_wp_types + 0 },
	{ "feedback", "on", nv3d_wp_types + 7 },
};

static const struct wl_message nv3d_wp_presentation_events[] = {
	{ "clock_id", "u", nv3d_wp_types + 0 },
};

static const struct wl_interface nv3d_wp_presentation_interface = {
	"wp_presentation", 1, 2, nv3d_wp_presentation_requests, 1, nv3d_wp_presentation_events,
};

static const struct wl_message nv3d_wp_feedback_events[] = {
	{ "sync_output", "o", nv3d_wp_types + 9 },
	{ "presented", "uuuuuuu", nv3d_wp_types + 0 },
	{ "discarded", "", nv3d_wp_types + 0 },
};

static const struct wl_interface nv3d_wp_feedback_interface = {
	"wp_presentation_feedback", 1, 0, NULL, 3, nv3d_wp_feedback_events,
};

enum { NV3D_WP_PRESENTATION_FEEDBACK = 1, NV3D_FB_RING = 64 };

/* Display timeline events that reacquire the emitter, kept in a ring for nv3d_display_steps(). */
enum {
	NV3D_STEP_FIRST_LOCK    = 1,
	NV3D_STEP_SLOT_RESTART  = 2,
	NV3D_STEP_RATE_ADOPTED  = 3,
	NV3D_STEP_CONFIRMED     = 4,
	NV3D_STEP_RING          = 16,
	NV3D_STEP_PRINT_GAP_US  = 250000,
};

typedef struct {
	double t_us;     /* display instant that decided the event (CLOCK_MONOTONIC us) */
	int64_t slot;
	double err_us;   /* deviation that triggered it: 0, period change, or step error */
	int kind;        /* NV3D_STEP_* */
} nv3d_step_ev;

struct nv3d_ctx;

/* One commit awaiting its presentation feedback (presenter thread only). */
typedef struct {
	struct nv3d_ctx *nv;
	struct wl_proxy *fb;
	int64_t slot_k;
	double t_commit_us;
} nv3d_fb_slot;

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
	double reacq_disp_us;    /* hardware display instant that triggered reacquire_req (0 if manual) */
	double reacq_req_us;     /* CLOCK_MONOTONIC when reacquire_req was raised */
	double relock_print_us;  /* CLOCK_MONOTONIC of the last printed emitter relock telemetry line */
	int req_seq;
	double req_disp_hz;
	double req_emit_override_hz;
	double req_phase_us;
	double req_shutter_us;

	/* Active hardware emitter state */
	int hw_initialized;
	int hw_enabled;
	int hw_seq;
	int hw_poll_div;
	double hw_emit_hz;
	double eff_shutter_us;
	double boundary_us;
	int parity_flip;
	int harmonic_lock;
	int p1431_in_spec;
	int hw_poll_ok;
	int want_hw_poll;
	double vrr_locked_hz; /* > 0 when Thread 2 holds VRR lock (host CLOCK_MONOTONIC is display master) */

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

	/* Native-rate display period estimator (mtx, nv3d_period_*): clean runs of presented frames,
	 * weighted median of the last DPER_KEEP piece slopes. Cleared only on a new feedback epoch. */
	int64_t per_k0, per_kl;      /* first and last slot of the open clean run */
	double per_tl;               /* display instant of per_kl */
	double per_ref;              /* reference period of the open run */
	double per_rt[DPER_RING];    /* instants of the open run, indexed by slot & (DPER_RING - 1) */
	int per_open;                /* a run is open */
	int per_cnt, per_head;       /* stored samples, ring write index */
	double per_s[DPER_KEEP], per_w[DPER_KEEP]; /* piece slopes (us) and their weights */
	double per_est;              /* weighted median of the stored samples, valid when per_cnt > 0 */
	int fb_native;               /* display feedback drives the PLL at the native rate */

	int64_t ov_k;
	double ov_t0_us;

	/* Display truth: wp_presentation feedback. The Wayland objects and the ring belong to the
	 * presenter thread (set up and torn down on the render thread while no presenter runs). */
	struct wl_display *wl_dpy;
	struct wl_surface *wl_surf;
	struct wl_event_queue *wl_queue;
	struct wl_proxy *wp_pres;
	uint32_t pres_clock_id;
	uint32_t fb_refresh_ns;  /* last wp_presentation_feedback.presented refresh (ns) */
	uint32_t fb_flags;       /* last wp_presentation_feedback.presented flags */
	int fb_ok;               /* feedback usable: wp_presentation bound, clock is CLOCK_MONOTONIC */
	double fb_paced_hz;      /* > 0 while the presenter paces commits on the CPU clock */
	uint32_t fb_head;
	nv3d_fb_slot fb_ring[NV3D_FB_RING];

	/* Display PLL state and telemetry (protected by mtx) */
	int fb_locked;           /* k_ref / t_ref_us were anchored by a display instant */
	int64_t fb_prev_k;       /* slot of the previous presented frame */
	uint64_t fb_presented;
	uint64_t fb_discarded;
	uint64_t fb_unanswered;
	uint64_t fb_steps;       /* confirmed display timeline steps (each one reacquires the emitter) */
	double fb_err_sq_ema;    /* squared deviation of display instants from the PLL, us^2 */
	double fb_latency_us;    /* commit to display, EMA */
	nv3d_step_ev fb_ev[NV3D_STEP_RING];
	uint64_t fb_ev_total;    /* events ever recorded; fb_ev[(total - 1) % RING] is the newest */
	double fb_ev_print_us;   /* CLOCK_MONOTONIC of the last printed event line */
	uint64_t fb_ev_unprinted; /* events suppressed by the print rate limit since that line */

	/* Left-eye VBlank pair boundary mailbox (locks Thread 1 60/30 FPS stereo pairs to Thread 2) */
	pthread_mutex_t pair_mtx;
	pthread_cond_t pair_cv;
	uint64_t pair_epoch;
	uint64_t pair_last_seen;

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
	int pres_no_err;
	EGLDisplay egl_dpy;
	EGLSurface egl_win_surf;
	EGLSurface egl_dummy_surf;
	EGLContext egl_game_ctx;
	EGLContext egl_pres_ctx;

	/* Explicit presentation mode control (protected by pres_mtx; never auto-switched) */
	double req_vrr_hz;     /* 0 = display-locked (one frame per compositor cycle), 30..180 = explicit CPU-paced Hz */
	int req_vrr_force;     /* retained for ABI compatibility; CPU pacing never probes or falls back */
	int vrr_state;         /* NV3D_VRR_VSYNC (0) or NV3D_VRR_LOCKED (1) */
	int is_fullscreen;

	/* Published triple-buffered stereo pair / DIBR payload (written by Thread 1, latched by Thread 2) */
	GLuint pub_tex[2];
	GLuint pub_depth_tex;
	int pub_is_dibr;
	float pub_m00, pub_m22, pub_m32, pub_ipd, pub_conv;
	int pub_w, pub_h;
	GLsync pub_fence;
	uint64_t pub_gen;

	/* Ready pair (fence signaled, awaiting Eye-0 boundary latch) */
	GLuint ready_tex[2];
	int ready_w, ready_h;
	int ready_valid;

	/* Active front pair currently presented at VRR / panel Hz */
	GLuint front_tex[2];
	int front_w, front_h;
	int front_valid;

	/* Lock-free atomic L-eye GL texture ownership snapshot for Pigeonhole 5-slot zero-aliasing ring */
	uint32_t own_front_l;
	uint32_t own_ready_l;
	uint32_t own_pend_l;
	uint32_t own_pub_l;

	/* Presentation render options */
	int pres_swap_eyes;
	int pres_cal_card;
	int pres_col_mode;
	float pres_xtalk;
	int pres_sbs_1080;

	/* DIBR + Temporal Depth Stabilization + Optional Async Depth Anything V2 (Thread 4) */
	int req_render_mode;
	float req_stab_alpha;
	char dav2_dir[512];
	uint64_t dibr_frames;

	pthread_mutex_t dav2_mtx;
	pthread_cond_t dav2_cv;
	pthread_t dav2_thr;
	int dav2_thr_started;
	int dav2_stop;
	int dav2_ready;
	int dav2_in_pending;
	int dav2_out_ready;
	uint8_t *dav2_in_rgba;   /* 518*294*4 */
	float *dav2_out_depth;   /* 518*294 */
	double dav2_last_ms;

	/* Decoupled presenter telemetry */
	double pres_meas_hz;
	double pres_max_dt_ms;
	uint64_t pres_swaps;
	uint64_t pres_gl_errs;

	/* Async PBO + SWAR live GPU RGB color probe (zero-cost when cprobe_enabled == 0) */
	int cprobe_enabled;
	uint64_t cprobe_samples;
	double cprobe_l_rgb[3];
	double cprobe_r_rgb[3];
	double cprobe_l_gex;
	double cprobe_r_gex;
	double cprobe_prev_l_gex;
	double cprobe_prev_r_gex;
	double cprobe_max_step_dgex;
	double cprobe_max_lr_dg;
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
	return (m >= NV3D_COL_1PX && m <= NV3D_COL_CHK_2PX) ? m : NV3D_COL_1PX;
}

static inline int clamp_render_mode(int m)
{
	return (m >= NV3D_RENDER_DUAL && m <= NV3D_RENDER_DIBR_DAV2) ? m : NV3D_RENDER_DUAL;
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

static inline int compute_poll_div(double emit_hz)
{
	/* FX2LP 266.21 0x04E1..0x0570 adapts Timer-2 RCAP2L/H iff |interval - Z| < |Z|/32 (3.125%).
	 * Decimating 0xAA USB sync to [30, 60] Hz (poll_div >= 2 for emit_hz > 60.3 Hz, e.g.
	 * 48.00 Hz sync on 96.00 Hz switching) locks RCAP2L/H out of USB 125 us microframe &
	 * Wayland jitter permanently while 0x03A8..0x03AE toggles eye bit 0xB2 cleanly and
	 * 0x0591..0x0676 phase-locks (+/-5.33 us) + resets the 40-period watchdog! */
	int d = (int)ceil(emit_hz / (60.0 * 1.005));
	if (d < 1) d = 1;
	if (d > 8) d = 8;
	return d;
}

static inline struct timespec us_to_timespec(double us)
{
	if (us < 0.0) us = 0.0;
	time_t sec = (time_t)(us * 1e-6);
	long nsec = (long)((us - (double)sec * 1e6) * 1e3);
	if (nsec < 0L) nsec = 0L;
	if (nsec >= 1000000000L) { sec++; nsec -= 1000000000L; }
	return (struct timespec){ sec, nsec };
}

static inline int nv3d_pacer_urgent(const nv3d_ctx *nv)
{
	return __atomic_load_n(&nv->die, __ATOMIC_ACQUIRE) ||
	       !__atomic_load_n(&nv->want_enabled, __ATOMIC_ACQUIRE) ||
	       __atomic_load_n(&nv->pres_col_mode, __ATOMIC_ACQUIRE) == NV3D_COL_SBS ||
	       __atomic_load_n(&nv->cfg_dirty, __ATOMIC_ACQUIRE) ||
	       __atomic_load_n(&nv->reacquire_req, __ATOMIC_ACQUIRE);
}

/* Interruptible CLOCK_MONOTONIC sleep for Thread 3: wakes immediately on nv->cv when a
 * reacquire, config change, disable or shutdown arrives; otherwise holds < 1 us RMS via
 * stepped 80 us nanosleep + 380 us x86 pause spin. Returns 1 if interrupted, 0 at target_us. */
static int nv3d_pacer_sleep_until(nv3d_ctx *nv, double target_us, double reserve_us)
{
	double rem = target_us - now_us();
	if (rem > reserve_us + 250.0) {
		double wake = target_us - reserve_us;
		struct timespec ts = us_to_timespec(wake);
		pthread_mutex_lock(&nv->mtx);
		while (!nv->die && nv->want_enabled && nv->pres_col_mode != NV3D_COL_SBS &&
		       !nv->cfg_dirty && !nv->reacquire_req) {
			if (now_us() >= wake) break;
			int rc = pthread_cond_timedwait(&nv->cv, &nv->mtx, &ts);
			if (rc == ETIMEDOUT) break;
		}
		int urgent = nv->die || !nv->want_enabled || nv->pres_col_mode == NV3D_COL_SBS ||
		             nv->cfg_dirty || nv->reacquire_req;
		pthread_mutex_unlock(&nv->mtx);
		if (urgent) return 1;
	}
	while ((rem = target_us - now_us()) > 380.0) {
		if (nv3d_pacer_urgent(nv)) return 1;
		struct timespec sl = { 0, 80000L };
		nanosleep(&sl, NULL);
	}
	while (now_us() < target_us) {
		if (nv3d_pacer_urgent(nv)) return 1;
#if defined(__x86_64__) || defined(__i386__)
		__asm__ volatile("pause" ::: "memory");
#else
		sched_yield();
#endif
	}
	return nv3d_pacer_urgent(nv);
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
	/* Step down cleanly to final 380 us without busy-burning 1.5 ms of CPU per frame */
	while ((rem = target_us - now_us()) > 380.0) {
		struct timespec sl = { 0, 80000L };
		nanosleep(&sl, NULL);
	}
	while (now_us() < target_us) {
#if defined(__x86_64__) || defined(__i386__)
		__asm__ volatile("pause" ::: "memory");
#else
		sched_yield();
#endif
	}
}

/* A timing-block write succeeded (caller does not hold mtx): record the emitter state it set
 * and reload the freshest (k_ref, t_ref, disp_p) anchor in case display feedback arrived during USB write. */
static void nv3d_pacer_cfg_done(nv3d_ctx *nv, int seq, int pdiv, int z_trim, int retimed, int mode_changed,
                                int64_t *io_k_ref, double *io_t_ref, double *io_disp_p)
{
	pthread_mutex_lock(&nv->mtx);
	nv->hw_initialized = 1;
	nv->hw_enabled = 1;
	nv->hw_seq = seq;
	nv->hw_poll_div = pdiv;
	if (z_trim) nv->last_z_trim_us = now_us();
	if (retimed) nv->reacquires++;
	if (mode_changed) {
		nv->ov_k = 0;
		nv->ov_t0_us = now_us();
	}
	if (io_k_ref) *io_k_ref = nv->k_ref;
	if (io_t_ref) *io_t_ref = nv->t_ref_us;
	if (io_disp_p && nv->disp_period_us > 100.0) *io_disp_p = nv->disp_period_us;
	pthread_mutex_unlock(&nv->mtx);
}

static void *nv3d_pacer(void *arg)
{
	nv3d_ctx *nv = (nv3d_ctx *)arg;
	int64_t next_k = 0;
	int pacing = 0;
	int relock_burst = 0;
	double burst_disp_us = 0.0;
	double burst_req_us = 0.0;
	double burst_write_us = 0.0;
	int prev_seq = -1;
	int prev_pdiv = -1;
	double prev_ov = -1.0;
	double last_hw_poll_us = 0.0;

	/* Best-effort real-time priority for USB pacer thread */
	struct sched_param sp;
	memset(&sp, 0, sizeof sp);
	sp.sched_priority = 20;
	(void)pthread_setschedparam(pthread_self(), SCHED_RR, &sp);

	while (1) {
		pthread_mutex_lock(&nv->mtx);
		while (!nv->die && (!nv->want_enabled || nv->pres_col_mode == NV3D_COL_SBS)) {
			if (nv->hw_enabled) {
				pthread_mutex_unlock(&nv->mtx);
				uint8_t cmd_dis[5] = {NVST_CMD_WR, 0x1B, 0x01, 0x00, 0x00};
				bulk_out(nv->dev, NVST_EP_CMD, cmd_dis, sizeof cmd_dis, 40);
				pthread_mutex_lock(&nv->mtx);
				nv->hw_enabled = 0;
				nv->hw_initialized = 0;
				pacing = 0;
				relock_burst = 0;
			}
			if (nv->die) break;
			struct timespec wt;
			clock_gettime(CLOCK_MONOTONIC, &wt);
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

		double vrr_hz_lock = nv->vrr_locked_hz;
		double disp_hz = (vrr_hz_lock >= 30.0) ? vrr_hz_lock : nv->req_disp_hz;
		double ov_hz = nv->req_emit_override_hz;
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
		uint64_t crys_min_n = (vrr_hz_lock >= 30.0) ? 180u : 90u;
		double crys_p = (nv->crystal_n >= crys_min_n && nv->crystal_period_us > 100.0)
		                ? nv->crystal_period_us : disp_p;
		double crys_emit_hz = 1e6 / (crys_p * (double)sd->div);

		int use_override = (ov_hz >= 30.0 && ov_hz <= 180.0);
		double eff_emit_hz;
		if (use_override) {
			eff_emit_hz = ov_hz;
		} else if (vrr_hz_lock >= 30.0) {
			double nom_vrr_emit = vrr_hz_lock / (double)sd->div;
			eff_emit_hz = (nv->crystal_n >= crys_min_n) ? crys_emit_hz : nom_vrr_emit;
			if (fabs(eff_emit_hz - nom_vrr_emit) > 0.25) eff_emit_hz = nom_vrr_emit;
		} else {
			eff_emit_hz = (nv->crystal_n >= crys_min_n) ? crys_emit_hz : pll_emit_hz;
		}
		if (eff_emit_hz < 30.0) eff_emit_hz = 30.0;
		if (eff_emit_hz > 240.0) eff_emit_hz = 240.0;

		int pdiv = use_override ? 1 : compute_poll_div(eff_emit_hz);
		double ratio = pll_disp_hz / eff_emit_hz;
		double r_int = round(ratio);
		int is_harmonic = (!use_override) || (r_int >= 1.0 && fabs(ratio - r_int) < 0.008);
		int in_spec = (eff_emit_hz >= NV_P1431_MIN_HZ);

		int mode_changed = (seq != prev_seq) || (fabs(ov_hz - prev_ov) > 0.05) || (prev_pdiv > 0 && pdiv != prev_pdiv);
		/* With one sync packet every 2nd or 3rd period the firmware never adapts its period: it
		 * runs at exactly Z and absorbs a Z error only through the phase nudges, at most 64 ticks
		 * (5.33 us) per packet, which is 256 ppm at 48 packets/s. Z follows the native-rate
		 * estimate when it is more than 60 ppm off (above twice the estimator's worst error of
		 * 27.5 ppm, so its noise alone rewrites nothing; under a quarter of the 256 ppm), at
		 * most once per 3 s. Every rewrite restarts the firmware's acquisition. */
		int fb_native = nv->fb_ok && nv->fb_native;
		double z_tol = fb_native ? 60e-6 * nv->hw_emit_hz : ((pdiv > 1) ? 0.010 : 0.015);
		double z_cooldown = fb_native ? 3e6 : ((vrr_hz_lock >= 30.0) ? 30e6 : 12e6);
		int z_trim = !use_override && nv->hw_initialized && (nv->crystal_n >= crys_min_n) &&
		             (fabs(crys_emit_hz - nv->hw_emit_hz) > z_tol) &&
		             ((t_now - nv->last_z_trim_us) > z_cooldown);
		int hz_jump = nv->hw_initialized && (fabs(eff_emit_hz - nv->hw_emit_hz) > 0.50);
		int reacq = nv->hw_initialized && nv->reacquire_req;
		int need_cfg = nv->cfg_dirty || !nv->hw_initialized || mode_changed || z_trim || hz_jump || reacq;
		int full_init = !nv->hw_initialized || (seq != prev_seq);
		double req_disp_us = 0.0, req_ts_us = 0.0;
		if (need_cfg) {
			req_disp_us = nv->reacq_disp_us;
			req_ts_us = nv->reacq_req_us;
			__atomic_store_n(&nv->cfg_dirty, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&nv->reacquire_req, 0, __ATOMIC_RELEASE);
			nv->reacq_disp_us = 0.0;
			nv->reacq_req_us = 0.0;
		}
		nv->hw_poll_div = pdiv;
		nv->harmonic_lock = is_harmonic;
		nv->p1431_in_spec = in_spec;
		pthread_mutex_unlock(&nv->mtx);

		/* The firmware's timing-block routine sets its period to Z and restarts acquisition (the
		 * next 66 sync packets are applied unclamped and the commanded eye is forced) without
		 * touching Timer 2, so the write needs no placement against the next sync packet. It
		 * also corrects the stored X in place on every register write, so the full block, which
		 * carries X, is always the last write. */
		if (need_cfg) {
			if (hw_apply_timing(nv, eff_emit_hz, ph, sh, full_init) == 0) {
				double t_wr_done = now_us();
				nv3d_pacer_cfg_done(nv, seq, pdiv, z_trim, reacq || z_trim || hz_jump, mode_changed,
				                    &k_ref, &t_ref, &disp_p);
				prev_seq = seq;
				prev_pdiv = pdiv;
				prev_ov = ov_hz;
				if (mode_changed) { pacing = 0; relock_burst = 0; }
				/* On a non-initial reacquire (or Z trim / rate jump), fire a 2-packet
				 * off-grid burst: packet A at the very next refresh, packet B one period
				 * later, then return to the steady step_k (48 Hz) grid with >= 2 periods
				 * gap so FX2LP 0x04E1..0x0570 never sees a third 1-period packet and
				 * leaves RCAP2L/H locked at crystal-trimmed Z. */
				if (!use_override && (reacq || z_trim || hz_jump)) {
					relock_burst = 2;
					pacing = 0;
					burst_disp_us = reacq ? req_disp_us : 0.0;
					burst_req_us = reacq ? req_ts_us : 0.0;
					burst_write_us = t_wr_done;
				}
			} else {
				pthread_mutex_lock(&nv->mtx);
				nv->errs++;
				__atomic_store_n(&nv->cfg_dirty, 1, __ATOMIC_RELEASE);
				pthread_mutex_unlock(&nv->mtx);
				usleep(4000);
				continue;
			}
		}

		/* Critically-damped Type-II PLL monotonic crystal pacing (ZERO raw KWin/Wayland jitter
		 * injected into EP 0x01; poll_div >= 2 guarantees FX2LP RCAP2L/H period immunity!) */
		double deadline;
		int logical_right;
		int64_t div = (int64_t)sd->div;
		int64_t step_k = div * (int64_t)pdiv;
		if (!use_override) {
			t_now = now_us();
			int64_t toff = (int64_t)sd->trig_off;
			int64_t grid_step = (relock_burst > 0) ? div : step_k;
			if (!pacing || ((next_k - toff) % grid_step) != 0) {
				int64_t cur_k = k_ref + (int64_t)floor((t_now - t_ref) / disp_p);
				next_k = (floor_div_i64(cur_k - toff, grid_step) + 1) * grid_step + toff;
				pacing = 1;
			}
			deadline = t_ref + (double)(next_k - k_ref) * disp_p;
			if (deadline < t_now - 1.5 * disp_p || deadline > t_now + 3.0 * (double)grid_step * disp_p) {
				int64_t cur_k = k_ref + (int64_t)floor((t_now - t_ref) / disp_p);
				next_k = (floor_div_i64(cur_k - toff, grid_step) + 1) * grid_step + toff;
				deadline = t_ref + (double)(next_k - k_ref) * disp_p;
			}
			unsigned slot = (unsigned)next_k & (unsigned)(sd->cycle - 1u);
			logical_right = (int)((sd->eye_mask >> slot) & 1u);
		} else {
			relock_burst = 0;
			double ep = 1e6 / eff_emit_hz;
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
			logical_right = (int)(ok & 1LL);
		}

		t_now = now_us();
		if (relock_burst == 0 && nv->hw_poll_ok && nv->want_hw_poll &&
		    (t_now - last_hw_poll_us) >= 100000.0 && (deadline - t_now) > 4500.0) {
			last_hw_poll_us = t_now;
			poll_hardware_controls(nv);
		}
		if (nv3d_pacer_sleep_until(nv, deadline, 1400.0)) continue;

		pthread_mutex_lock(&nv->mtx);
		int go = !nv->die && nv->want_enabled && nv->hw_enabled && !nv->cfg_dirty && !nv->reacquire_req &&
		         (nv->hw_seq == seq) && (nv->hw_poll_div == pdiv) && (nv->pres_col_mode != NV3D_COL_SBS);
		double bound = nv->boundary_us;
		int pflip = nv->parity_flip;
		pthread_mutex_unlock(&nv->mtx);
		if (!go) continue;

		double t_fire = now_us();
		double jitter = t_fire - deadline;
		int64_t sent_k = next_k;
		int was_burst_a = (!use_override && relock_burst == 2);
		/* If a kernel stall delayed wake by > 600 us, skip ONLY this single 0xAA packet:
		 * FX2LP coasts cleanly on 12 MHz crystal for up to 40 periods with ZERO eye swap
		 * and ZERO 0x140D reacquire cascade! */
		if (jitter > 600.0) {
			if (!use_override) {
				if (relock_burst > 0) {
					relock_burst--;
					if (relock_burst > 0) {
						next_k += div;
					} else {
						int64_t toff = (int64_t)sd->trig_off;
						int64_t g = (floor_div_i64(next_k - toff, step_k) + 1) * step_k + toff;
						if (pdiv >= 2 && (g - next_k) < 2 * div) g += step_k;
						next_k = g;
					}
				} else {
					next_k += step_k;
				}
			}
			continue;
		}

		int phys_right = (logical_right ^ pflip) & 1;
		_Static_assert((0xFFu - 0u) == 0xFFu && (0xFFu - 1u) == 0xFEu, "branchless eye byte invariant");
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

		int log_relock = 0;
		pthread_mutex_lock(&nv->mtx);
		if (rc == 0) {
			nv->sent++;
			nv->send_us_acc += dt;
			nv->send_us_n++;
			nv->jitter_sq_ema = nv->jitter_sq_ema > 0.0
			                    ? 0.96 * nv->jitter_sq_ema + 0.04 * jitter * jitter
			                    : jitter * jitter;
			if (was_burst_a && burst_disp_us > 0.0) {
				if (nv->relock_print_us <= 0.0 ||
				    t_fire - nv->relock_print_us >= (double)NV3D_STEP_PRINT_GAP_US) {
					nv->relock_print_us = t_fire;
					log_relock = 1;
				}
			}
		} else {
			nv->errs++;
		}
		pthread_mutex_unlock(&nv->mtx);
		if (log_relock) {
			fprintf(stderr, "[nv3d_mc] emitter relock: slot %lld, wake->write %.2f ms, write->pktA %.2f ms, flip->pktA %.2f ms\n",
			        (long long)sent_k,
			        (burst_write_us - burst_req_us) * 1e-3,
			        (t_fire - burst_write_us) * 1e-3,
			        (t_fire - burst_disp_us) * 1e-3);
		}
		if (!use_override) {
			if (relock_burst > 0) {
				relock_burst--;
				if (relock_burst > 0) {
					next_k += div;
				} else {
					int64_t toff = (int64_t)sd->trig_off;
					int64_t g = (floor_div_i64(next_k - toff, step_k) + 1) * step_k + toff;
					if (pdiv >= 2 && (g - next_k) < 2 * div) g += step_k;
					next_k = g;
				}
			} else {
				next_k += step_k;
			}
		}
	}

	if (nv->hw_enabled) {
		uint8_t cmd_dis[5] = {NVST_CMD_WR, 0x1B, 0x01, 0x00, 0x00};
		bulk_out(nv->dev, NVST_EP_CMD, cmd_dis, sizeof cmd_dis, 50);
		nv->hw_enabled = 0;
	}
	return NULL;
}

/* ---- Thread 4: Optional Async Depth Anything V2 TensorRT FP16 Worker (never blocks VRR!) ---- */

typedef void *(*pfn_dav2_open)(const char *, const char *);
typedef float (*pfn_dav2_infer)(void *, const uint8_t *, float *);
typedef void  (*pfn_dav2_close)(void *);

static void *nv3d_dav2_thread(void *arg)
{
	nv3d_ctx *nv = (nv3d_ctx *)arg;
	char so_path[640], eng_path[640];
	pthread_mutex_lock(&nv->dav2_mtx);
	snprintf(so_path, sizeof so_path, "%s/libnv3d_dav2.so", nv->dav2_dir[0] ? nv->dav2_dir : ".");
	snprintf(eng_path, sizeof eng_path, "%s/models/dav2_vits_518x294_fp16.engine", nv->dav2_dir[0] ? nv->dav2_dir : ".");
	pthread_mutex_unlock(&nv->dav2_mtx);

	void *dl = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
	if (!dl) {
		fprintf(stderr, "[nv3d_mc] Depth Anything V2 plugin not found at %s (%s); falling back to exact GPU Z-buffer DIBR\n",
		        so_path, dlerror());
		return NULL;
	}
	pfn_dav2_open  fn_open  = (pfn_dav2_open)dlsym(dl, "nv3d_dav2_open");
	pfn_dav2_infer fn_infer = (pfn_dav2_infer)dlsym(dl, "nv3d_dav2_infer_rgba");
	pfn_dav2_close fn_close = (pfn_dav2_close)dlsym(dl, "nv3d_dav2_close");
	if (!fn_open || !fn_infer || !fn_close) {
		fprintf(stderr, "[nv3d_mc] libnv3d_dav2.so missing expected symbols\n");
		dlclose(dl);
		return NULL;
	}

	void *dctx = fn_open(eng_path, NULL);
	if (!dctx) {
		fprintf(stderr, "[nv3d_mc] Depth Anything V2 engine open failed (%s); falling back to exact GPU Z-buffer DIBR\n", eng_path);
		dlclose(dl);
		return NULL;
	}

	uint8_t *local_in = malloc(518u * 294u * 4u);
	float *local_out = malloc(518u * 294u * sizeof(float));
	if (!local_in || !local_out) {
		free(local_in);
		free(local_out);
		fn_close(dctx);
		dlclose(dl);
		return NULL;
	}

	pthread_mutex_lock(&nv->dav2_mtx);
	nv->dav2_ready = 1;
	pthread_mutex_unlock(&nv->dav2_mtx);

	while (1) {
		pthread_mutex_lock(&nv->dav2_mtx);
		while (!nv->dav2_stop && !nv->dav2_in_pending) {
			pthread_cond_wait(&nv->dav2_cv, &nv->dav2_mtx);
		}
		if (nv->dav2_stop) {
			pthread_mutex_unlock(&nv->dav2_mtx);
			break;
		}
		memcpy(local_in, nv->dav2_in_rgba, 518u * 294u * 4u);
		nv->dav2_in_pending = 0;
		pthread_mutex_unlock(&nv->dav2_mtx);

		float ms = fn_infer(dctx, local_in, local_out);
		if (ms >= 0.0f) {
			pthread_mutex_lock(&nv->dav2_mtx);
			memcpy(nv->dav2_out_depth, local_out, 518u * 294u * sizeof(float));
			nv->dav2_out_ready = 1;
			nv->dav2_last_ms = (double)ms;
			pthread_mutex_unlock(&nv->dav2_mtx);
		}
	}

	pthread_mutex_lock(&nv->dav2_mtx);
	nv->dav2_ready = 0;
	pthread_mutex_unlock(&nv->dav2_mtx);
	free(local_in);
	free(local_out);
	fn_close(dctx);
	dlclose(dl);
	return NULL;
}

static void nv3d_ensure_dav2_started(nv3d_ctx *nv)
{
	pthread_mutex_lock(&nv->dav2_mtx);
	if (!nv->dav2_thr_started && !nv->dav2_stop) {
		if (!nv->dav2_in_rgba)   nv->dav2_in_rgba   = calloc(518u * 294u, 4u);
		if (!nv->dav2_out_depth) nv->dav2_out_depth = calloc(518u * 294u, sizeof(float));
		if (nv->dav2_in_rgba && nv->dav2_out_depth) {
			if (pthread_create(&nv->dav2_thr, NULL, nv3d_dav2_thread, nv) == 0) {
				nv->dav2_thr_started = 1;
			}
		}
	}
	pthread_mutex_unlock(&nv->dav2_mtx);
}

/* Forward declarations for presenter thread */
int64_t nv3d_predict_slot_packed(nv3d_ctx *nv, int64_t t_now_ns);
static int64_t nv3d_next_slot_packed(nv3d_ctx *nv);
void nv3d_vblank_hint(nv3d_ctx *nv, int64_t t_swap_ns, int64_t slot_k);

/* ---- Display clock: wp_presentation feedback -> PLL ---- */

/* Long-baseline period estimate: time from an anchor divided by the whole periods since
 * (mtx held). It feeds the FX2LP Z trim, so it must never be taken from a short span. */
static void nv3d_crystal_sample(nv3d_ctx *nv, double ts, double p_nom, double tol)
{
	if (nv->crystal_n == 0u) {
		nv->crystal_t0_us = ts;
		nv->crystal_k0 = nv->k_ref;
		nv->crystal_n = 1u;
		return;
	}
	int64_t span_k = nv->k_ref - nv->crystal_k0;
	if (span_k < 1) return;
	double span_p = (ts - nv->crystal_t0_us) / (double)span_k;
	if (span_p > p_nom * (1.0 - tol) && span_p < p_nom * (1.0 + tol)) {
		nv->crystal_n++;
		if (nv->crystal_n <= 240u) nv->crystal_period_us = span_p;
		else nv->crystal_period_us += 0.005 * (span_p - nv->crystal_period_us);
	}
}

/* The timeline stepped at (ts, k): the old baseline no longer measures the period (mtx held).
 * A converged estimate (slow EMA stage) survives with a new anchor; a young one restarts. */
static void nv3d_crystal_reanchor(nv3d_ctx *nv, double ts, int64_t k)
{
	if (nv->crystal_n > 240u) {
		nv->crystal_t0_us = ts;
		nv->crystal_k0 = k;
	} else {
		nv->crystal_n = 0u;
	}
}

/* Least-squares sums of y over x = a..b-1 (x is the frame index within the run). */
typedef struct { double n, x, y, xx, xy, yy; } nv3d_lsq;

static nv3d_lsq nv3d_lsq_sum(const double *y, int a, int b)
{
	nv3d_lsq s = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
	for (int i = a; i < b; i++) {
		double x = (double)i;
		s.n += 1.0;
		s.x += x;
		s.y += y[i];
		s.xx += x * x;
		s.xy += x * y[i];
		s.yy += y[i] * y[i];
	}
	return s;
}

/* Centred sums of one group into cxx, cxy, cyy. */
static void nv3d_lsq_centre(const nv3d_lsq *s, double *cxx, double *cxy, double *cyy)
{
	*cxx += s->xx - s->x * s->x / s->n;
	*cxy += s->xy - s->x * s->y / s->n;
	*cyy += s->yy - s->y * s->y / s->n;
}

/* Frames a..b-1 of a closed run (y = residual against the run's reference period): cut at the
 * best single level step while it is significant, else store the piece's slope (mtx held). */
static void nv3d_period_piece(nv3d_ctx *nv, const double *y, int a, int b)
{
	if (b - a < DPER_MIN_N + 1) return;
	nv3d_lsq t = nv3d_lsq_sum(y, a, b);
	double txx = 0.0, txy = 0.0, tyy = 0.0;
	nv3d_lsq_centre(&t, &txx, &txy, &tyy);
	double rss0 = tyy - txy * txy / txx;
	double best = rss0;
	int cut = -1;
	nv3d_lsq l = nv3d_lsq_sum(y, a, a + 2);
	for (int s = a + 2; s <= b - 2; s++) {
		nv3d_lsq r = { t.n - l.n, t.x - l.x, t.y - l.y, t.xx - l.xx, t.xy - l.xy, t.yy - l.yy };
		double cxx = 0.0, cxy = 0.0, cyy = 0.0;
		nv3d_lsq_centre(&l, &cxx, &cxy, &cyy);
		nv3d_lsq_centre(&r, &cxx, &cxy, &cyy);
		double rss1 = cyy - cxy * cxy / cxx;
		if (rss1 < best) { best = rss1; cut = s; }
		double x = (double)s;
		l.n += 1.0; l.x += x; l.y += y[s]; l.xx += x * x; l.xy += x * y[s]; l.yy += y[s] * y[s];
	}
	if (cut > 0 && best > 0.0 && (rss0 - best) * (double)(b - a - 3) > DPER_SPLIT_F * best) {
		nv3d_period_piece(nv, y, a, cut);
		nv3d_period_piece(nv, y, cut, b);
		return;
	}
	nv->per_s[nv->per_head] = nv->per_ref + txy / txx;
	nv->per_w[nv->per_head] = txx;
	nv->per_head = (nv->per_head + 1) % DPER_KEEP;
	if (nv->per_cnt < DPER_KEEP) nv->per_cnt++;
}

/* Close the open run (mtx held): cut it into pieces, store their slopes, and set the estimate
 * to the weighted lower median of the stored samples. */
static void nv3d_period_close(nv3d_ctx *nv)
{
	int n = (int)(nv->per_kl - nv->per_k0) + 1;
	nv->per_open = 0;
	if (n < DPER_MIN_N + 1) return;
	double y[DPER_RING];
	double t0 = nv->per_rt[nv->per_k0 & (DPER_RING - 1)];
	for (int i = 0; i < n; i++)
		y[i] = nv->per_rt[(nv->per_k0 + i) & (DPER_RING - 1)] - t0 - (double)i * nv->per_ref;
	nv3d_period_piece(nv, y, 0, n);
	if (nv->per_cnt == 0) return;
	double s[DPER_KEEP], w[DPER_KEEP];
	double total = 0.0;
	for (int i = 0; i < nv->per_cnt; i++) {
		double v = nv->per_s[i], wv = nv->per_w[i];
		int j = i;
		for (; j > 0 && s[j - 1] > v; j--) { s[j] = s[j - 1]; w[j] = w[j - 1]; }
		s[j] = v;
		w[j] = wv;
		total += wv;
	}
	double cum = 0.0;
	int m = 0;
	while (m < nv->per_cnt - 1 && (cum += w[m]) < 0.5 * total) m++;
	nv->per_est = s[m];
}

/* Forget the period estimate: a new feedback epoch (first lock, or a newly adopted rate). */
static void nv3d_period_clear(nv3d_ctx *nv)
{
	nv->per_open = 0;
	nv->per_cnt = 0;
	nv->per_head = 0;
	nv->per_est = 0.0;
}

/* Feed one presented native-rate frame to the estimator and publish the period (mtx held).
 * The PLL period and the pacer's long-baseline period (crystal_period_us, crystal_n) are the
 * estimate while one exists, else the nominal period: never a value derived from phase error. */
static void nv3d_period_feed(nv3d_ctx *nv, int64_t k, double t)
{
	double ref = nv->per_cnt > 0 ? nv->per_est : nv->track_nom_period_us;
	int clean = nv->per_open && k == nv->per_kl + 1 && fabs((t - nv->per_tl) - ref) <= DPER_CLEAN_US;
	if (!clean || k - nv->per_k0 > (int64_t)DPER_MAX_N) {
		if (nv->per_open) nv3d_period_close(nv);
		nv->per_k0 = k;
		nv->per_ref = ref;
		nv->per_open = 1;
	}
	nv->per_kl = k;
	nv->per_tl = t;
	nv->per_rt[k & (DPER_RING - 1)] = t;
	if (nv->per_cnt > 0) {
		nv->disp_period_us = nv->per_est;
		nv->crystal_period_us = nv->per_est;
		nv->crystal_n = DPER_VALID_N;
	} else {
		nv->disp_period_us = nv->track_nom_period_us;
		nv->crystal_period_us = nv->track_nom_period_us;
		nv->crystal_n = 0u;
	}
}

static const char *const nv3d_step_names[5] = { "none", "first lock", "slot count restart", "rate adopted", "confirmed step" };

/* Record one timeline event in the ring (caller holds mtx). Returns 1 when the caller must print
 * it after releasing mtx, with *unprinted = events the rate limit suppressed before it. */
static int nv3d_step_record(nv3d_ctx *nv, int kind, double t_us, int64_t slot, double err_us, uint64_t *unprinted)
{
	nv->fb_ev[nv->fb_ev_total++ & (uint64_t)(NV3D_STEP_RING - 1)] = (nv3d_step_ev){ t_us, slot, err_us, kind };
	if (kind == NV3D_STEP_FIRST_LOCK) return 0;
	double now = now_us();
	if (nv->fb_ev_print_us > 0.0 && now - nv->fb_ev_print_us < (double)NV3D_STEP_PRINT_GAP_US) {
		nv->fb_ev_unprinted++;
		return 0;
	}
	nv->fb_ev_print_us = now;
	*unprinted = nv->fb_ev_unprinted;
	nv->fb_ev_unprinted = 0;
	return 1;
}

/* The frame committed for slot_k reached the display at t_disp_us (CLOCK_MONOTONIC).
 * Slots count commits, and eyes alternate per commit, so slot parity is content parity: anchoring
 * (k_ref, t_ref_us) on a measured display instant keeps the emitter's eye tied to the image
 * that is on the panel through any late flip, missed vblank or discarded commit.
 * Native rate: the loop corrects phase only and the period comes from nv3d_period_feed.
 * CPU-paced: Type-II loop with the long-baseline crystal estimate.
 * Runs on the presenter thread (from the feedback dispatch). */
static void nv3d_display_hint(nv3d_ctx *nv, int64_t slot_k, double t_disp_us, double t_commit_us)
{
	int paced = nv->fb_paced_hz >= 30.0;
	int ev_print = 0, ev_kind = 0, ev_first_lock = 0;
	double ev_err = 0.0, ev_period = 0.0;
	double t_detect = now_us();
	uint64_t ev_skip = 0;
	uint32_t ev_refresh = 0, ev_flags = 0;
	pthread_mutex_lock(&nv->mtx);
	nv->fb_native = !paced;
	nv->fb_presented++;
	double lat = t_disp_us - t_commit_us;
	nv->fb_latency_us = nv->fb_latency_us > 0.0 ? nv->fb_latency_us + 0.05 * (lat - nv->fb_latency_us) : lat;

	int64_t dk = slot_k - nv->k_ref;
	if (!nv->pll_locked || !nv->fb_locked || dk < 1 || dk > 64) {
		/* First display instant of this epoch, or the slot count restarted: anchor on it. */
		if (!nv->fb_locked) {
			double p0 = paced ? (1e6 / nv->fb_paced_hz) : (1e6 / nv->req_disp_hz);
			nv->disp_period_us = p0;
			nv->track_nom_period_us = p0;
			nv->crystal_period_us = p0;
			nv->crystal_n = 0u;
			nv->vrr_dt_ema_us = 0.0;
			nv->vrr_rate_cnt = 0;
			nv3d_period_clear(nv);
			ev_kind = NV3D_STEP_FIRST_LOCK;
			ev_first_lock = nv->fb_ok;
			ev_refresh = nv->fb_refresh_ns;
			ev_flags = nv->fb_flags;
		} else {
			if (paced) nv3d_crystal_reanchor(nv, t_disp_us, slot_k);
			nv->fb_steps++;
			ev_kind = NV3D_STEP_SLOT_RESTART;
		}
		nv->t_ref_us = t_disp_us;
		nv->k_ref = slot_k;
		nv->prev_raw_swap_us = t_disp_us;
		nv->fb_prev_k = slot_k;
		nv->step_cnt = 0;
		nv->pll_locked = 1;
		nv->fb_locked = 1;
		nv->reacq_disp_us = t_disp_us;
		nv->reacq_req_us = t_detect;
		__atomic_store_n(&nv->reacquire_req, 1, __ATOMIC_RELEASE);
		pthread_cond_signal(&nv->cv);
		ev_print = nv3d_step_record(nv, ev_kind, t_disp_us, slot_k, 0.0, &ev_skip);
		goto out;
	}

	/* Native rate follower: the mode's real refresh rate is whatever the panel does (measured
	 * 119.944 Hz on a mode reported as 119.88 Hz), and a mode change arrives without notice.
	 * Thirty-six consecutive intervals within 200 us and more than 3% off the PLL period
	 * replace it; loading-stall jitter cannot satisfy 36 tight intervals. */
	if (!paced && slot_k == nv->fb_prev_k + 1 && nv->prev_raw_swap_us > 0.0) {
		double d = t_disp_us - nv->prev_raw_swap_us;
		if (d >= 4000.0 && d <= 35000.0) {
			if (nv->vrr_dt_ema_us <= 0.0 || fabs(d - nv->vrr_dt_ema_us) > DPLL_RATE_MATCH_US) {
				nv->vrr_dt_ema_us = d;
				nv->vrr_rate_cnt = 1;
			} else {
				nv->vrr_dt_ema_us += 0.25 * (d - nv->vrr_dt_ema_us);
				nv->vrr_rate_cnt++;
			}
			if (nv->vrr_rate_cnt >= DPLL_RATE_CONFIRM &&
			    fabs(nv->vrr_dt_ema_us - nv->disp_period_us) > 0.03 * nv->disp_period_us) {
				ev_err = nv->vrr_dt_ema_us - nv->disp_period_us;
				nv->disp_period_us = nv->vrr_dt_ema_us;
				nv->track_nom_period_us = nv->vrr_dt_ema_us;
				nv3d_period_clear(nv);
				nv->last_z_trim_us = 0.0;
				nv->t_ref_us = t_disp_us;
				nv->k_ref = slot_k;
				nv->prev_raw_swap_us = t_disp_us;
				nv->fb_prev_k = slot_k;
				nv->step_cnt = 0;
				nv->vrr_rate_cnt = 0;
				nv->reacq_disp_us = t_disp_us;
				nv->reacq_req_us = t_detect;
				__atomic_store_n(&nv->reacquire_req, 1, __ATOMIC_RELEASE);
				pthread_cond_signal(&nv->cv);
				nv->fb_steps++;
				ev_kind = NV3D_STEP_RATE_ADOPTED;
				ev_print = nv3d_step_record(nv, ev_kind, t_disp_us, slot_k, ev_err, &ev_skip);
				goto out;
			}
		} else {
			nv->vrr_rate_cnt = 0;
		}
	}
	nv->prev_raw_swap_us = t_disp_us;
	nv->fb_prev_k = slot_k;

	double p = nv->disp_period_us;
	double t_pred = nv->t_ref_us + (double)dk * p;
	double err = t_disp_us - t_pred;
	double step_thr = paced ? PLL_OUTLIER_US : DPLL_STEP_NATIVE_US;
	if (fabs(err) < step_thr) {
		nv->step_cnt = 0;
		nv->t_ref_us = t_pred + (paced ? PLL_ALPHA : DPLL_ALPHA) * err;
		nv->k_ref = slot_k;
		nv->fb_err_sq_ema = nv->fb_err_sq_ema > 0.0 ? 0.98 * nv->fb_err_sq_ema + 0.02 * err * err : err * err;
		if (paced && dk == 1) {
			double p_nom = 1e6 / nv->fb_paced_hz;
			double np = p + PLL_BETA * err;
			if (np < p_nom * 0.9950) np = p_nom * 0.9950;
			if (np > p_nom * 1.0050) np = p_nom * 1.0050;
			nv->disp_period_us = np;
			if (fabs(err) < 1200.0) nv3d_crystal_sample(nv, t_disp_us, p_nom, 0.0060);
		}
	} else {
		double match = paced ? DPLL_MATCH_PACED_US : DPLL_MATCH_NATIVE_US;
		if (nv->step_cnt > 0 && fabs(err - nv->step_err_us) < match) nv->step_cnt++;
		else { nv->step_cnt = 1; nv->step_err_us = err; }
		if (nv->step_cnt >= (paced ? DPLL_CONFIRM_PACED : DPLL_CONFIRM_NATIVE)) {
			nv->t_ref_us = t_disp_us;
			nv->k_ref = slot_k;
			nv->step_cnt = 0;
			if (paced) nv3d_crystal_reanchor(nv, t_disp_us, slot_k);
			nv->reacq_disp_us = t_disp_us;
			nv->reacq_req_us = t_detect;
			__atomic_store_n(&nv->reacquire_req, 1, __ATOMIC_RELEASE);
			pthread_cond_signal(&nv->cv);
			nv->fb_steps++;
			ev_kind = NV3D_STEP_CONFIRMED;
			ev_err = err;
			ev_print = nv3d_step_record(nv, ev_kind, t_disp_us, slot_k, ev_err, &ev_skip);
		}
	}
out:
	if (!paced) nv3d_period_feed(nv, slot_k, t_disp_us);
	ev_period = nv->disp_period_us;
	pthread_mutex_unlock(&nv->mtx);
	if (ev_first_lock) {
		fprintf(stderr, "[nv3d_mc] display first lock: slot %lld, period %.3f us, detect %+.2f ms, wp_refresh %u ns, wp_flags 0x%x\n",
		        (long long)slot_k, ev_period, (t_detect - t_disp_us) * 1e-3, ev_refresh, ev_flags);
	}
	if (ev_print) {
		char tail[48] = "";
		if (ev_skip) snprintf(tail, sizeof tail, " (+%llu not printed)", (unsigned long long)ev_skip);
		fprintf(stderr, "[nv3d_mc] display step: %s, deviation %+.1f us, slot %lld, period %.3f us, detect %+.2f ms%s\n",
		        nv3d_step_names[ev_kind], ev_err, (long long)slot_k, ev_period, (t_detect - t_disp_us) * 1e-3, tail);
	}
}

static void nv3d_fb_sync_output(void *data, struct wl_proxy *fb, struct wl_output *out)
{
	(void)data; (void)fb; (void)out;
}

static void nv3d_fb_presented(void *data, struct wl_proxy *fb, uint32_t sec_hi, uint32_t sec_lo,
                              uint32_t nsec, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags)
{
	(void)seq_hi; (void)seq_lo;
	nv3d_fb_slot *s = (nv3d_fb_slot *)data;
	double t_us = (double)(((uint64_t)sec_hi << 32) | sec_lo) * 1e6 + (double)nsec * 1e-3;
	s->nv->fb_refresh_ns = refresh;
	s->nv->fb_flags = flags;
	s->fb = NULL;
	wl_proxy_destroy(fb);
	nv3d_display_hint(s->nv, s->slot_k, t_us, s->t_commit_us);
}

static void nv3d_fb_discarded(void *data, struct wl_proxy *fb)
{
	nv3d_fb_slot *s = (nv3d_fb_slot *)data;
	s->fb = NULL;
	wl_proxy_destroy(fb);
	pthread_mutex_lock(&s->nv->mtx);
	s->nv->fb_discarded++;
	pthread_mutex_unlock(&s->nv->mtx);
}

static const struct {
	void (*sync_output)(void *, struct wl_proxy *, struct wl_output *);
	void (*presented)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
	void (*discarded)(void *, struct wl_proxy *);
} nv3d_fb_listener = { nv3d_fb_sync_output, nv3d_fb_presented, nv3d_fb_discarded };

static void nv3d_wp_clock_id(void *data, struct wl_proxy *pres, uint32_t clk)
{
	(void)pres;
	((nv3d_ctx *)data)->pres_clock_id = clk;
}

static const struct {
	void (*clock_id)(void *, struct wl_proxy *, uint32_t);
} nv3d_wp_listener = { nv3d_wp_clock_id };

static void nv3d_reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
	(void)version;
	nv3d_ctx *nv = (nv3d_ctx *)data;
	if (!nv->wp_pres && strcmp(iface, "wp_presentation") == 0) {
		nv->wp_pres = (struct wl_proxy *)wl_registry_bind(reg, name, &nv3d_wp_presentation_interface, 1);
		if (nv->wp_pres) wl_proxy_add_listener(nv->wp_pres, (void (**)(void))&nv3d_wp_listener, nv);
	}
}

static void nv3d_reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener nv3d_reg_listener = { nv3d_reg_global, nv3d_reg_global_remove };

static int nv3d_find_sdl3(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	char *path = (char *)data;
	if (info->dlpi_name && strstr(info->dlpi_name, "libSDL3")) {
		snprintf(path, 512, "%s", info->dlpi_name);
		return 1;
	}
	return 0;
}

/* Resolve the wl_display and wl_surface of the window whose GL context is current on this
 * thread (through the already loaded SDL3, whatever copy the launcher uses), bind
 * wp_presentation on a private event queue and require its clock to be CLOCK_MONOTONIC.
 * Returns 1 when display feedback is usable. Render thread, before the presenter starts.
 * NV3D_NO_FEEDBACK=1 returns 0 at once, before SDL or Wayland is touched. */
static int nv3d_fb_setup(nv3d_ctx *nv)
{
	const char *no_fb = getenv("NV3D_NO_FEEDBACK");
	if (no_fb && no_fb[0] == '1') {
		fprintf(stderr, "[nv3d_mc] display feedback: disabled by NV3D_NO_FEEDBACK=1\n");
		return 0;
	}
	char sdl_path[512] = "";
	dl_iterate_phdr(nv3d_find_sdl3, sdl_path);
	if (!sdl_path[0]) {
		fprintf(stderr, "[nv3d_mc] display feedback: no SDL3 library is loaded in this process\n");
		return 0;
	}
	void *sdl = dlopen(sdl_path, RTLD_NOLOAD | RTLD_LAZY);
	if (!sdl) {
		fprintf(stderr, "[nv3d_mc] display feedback: cannot reopen %s: %s\n", sdl_path, dlerror());
		return 0;
	}
	void *(*get_window)(void) = (void *(*)(void))dlsym(sdl, "SDL_GL_GetCurrentWindow");
	uint32_t (*get_props)(void *) = (uint32_t (*)(void *))dlsym(sdl, "SDL_GetWindowProperties");
	void *(*get_ptr)(uint32_t, const char *, void *) =
		(void *(*)(uint32_t, const char *, void *))dlsym(sdl, "SDL_GetPointerProperty");
	void *win = (get_window && get_props && get_ptr) ? get_window() : NULL;
	uint32_t props = win ? get_props(win) : 0u;
	struct wl_display *dpy = props ? (struct wl_display *)get_ptr(props, "SDL.window.wayland.display", NULL) : NULL;
	struct wl_surface *surf = props ? (struct wl_surface *)get_ptr(props, "SDL.window.wayland.surface", NULL) : NULL;
	dlclose(sdl);
	if (!dpy || !surf) {
		fprintf(stderr, "[nv3d_mc] display feedback: no Wayland surface behind the current GL window (%s)\n", sdl_path);
		return 0;
	}

	nv->wl_dpy = dpy;
	nv->wl_surf = surf;
	nv->wl_queue = wl_display_create_queue(dpy);
	nv->wp_pres = NULL;
	nv->pres_clock_id = 0xFFFFFFFFu;
	struct wl_display *wrapped = (struct wl_display *)wl_proxy_create_wrapper(dpy);
	wl_proxy_set_queue((struct wl_proxy *)wrapped, nv->wl_queue);
	struct wl_registry *reg = wl_display_get_registry(wrapped);
	wl_proxy_wrapper_destroy(wrapped);
	wl_registry_add_listener(reg, &nv3d_reg_listener, nv);
	wl_display_roundtrip_queue(dpy, nv->wl_queue);
	wl_display_roundtrip_queue(dpy, nv->wl_queue);
	wl_registry_destroy(reg);
	if (!nv->wp_pres || nv->pres_clock_id != (uint32_t)CLOCK_MONOTONIC) {
		fprintf(stderr, "[nv3d_mc] display feedback: wp_presentation %s (clock id %u, need %d)\n",
		        nv->wp_pres ? "uses another clock" : "is not offered by the compositor",
		        nv->pres_clock_id, (int)CLOCK_MONOTONIC);
		if (nv->wp_pres) wl_proxy_destroy(nv->wp_pres);
		wl_event_queue_destroy(nv->wl_queue);
		nv->wp_pres = NULL;
		nv->wl_queue = NULL;
		return 0;
	}
	memset(nv->fb_ring, 0, sizeof nv->fb_ring);
	nv->fb_head = 0u;
	return 1;
}

/* Render thread, after the presenter thread has been joined. */
static void nv3d_fb_teardown(nv3d_ctx *nv)
{
	if (!nv->wl_queue) return;
	for (int i = 0; i < NV3D_FB_RING; i++) {
		if (nv->fb_ring[i].fb) {
			wl_proxy_destroy(nv->fb_ring[i].fb);
			nv->fb_ring[i].fb = NULL;
		}
	}
	if (nv->wp_pres) {
		wl_proxy_marshal_flags(nv->wp_pres, 0, NULL, wl_proxy_get_version(nv->wp_pres), WL_MARSHAL_FLAG_DESTROY);
		nv->wp_pres = NULL;
	}
	wl_display_flush(nv->wl_dpy);
	wl_event_queue_destroy(nv->wl_queue);
	nv->wl_queue = NULL;
	nv->fb_ok = 0;
}

/* Ask the compositor when the commit of the coming eglSwapBuffers reaches the display. */
static void nv3d_fb_request(nv3d_ctx *nv, int64_t slot_k)
{
	nv3d_fb_slot *s = &nv->fb_ring[nv->fb_head++ & (uint32_t)(NV3D_FB_RING - 1)];
	if (s->fb) {
		wl_proxy_destroy(s->fb);
		pthread_mutex_lock(&nv->mtx);
		nv->fb_unanswered++;
		pthread_mutex_unlock(&nv->mtx);
	}
	s->nv = nv;
	s->slot_k = slot_k;
	s->t_commit_us = now_us();
	s->fb = wl_proxy_marshal_flags(nv->wp_pres, NV3D_WP_PRESENTATION_FEEDBACK, &nv3d_wp_feedback_interface,
	                               wl_proxy_get_version(nv->wp_pres), 0, nv->wl_surf, NULL);
	if (s->fb) wl_proxy_add_listener(s->fb, (void (**)(void))&nv3d_fb_listener, s);
}

/* Non-blocking: take what the socket holds and dispatch this driver's own queue. */
static void nv3d_fb_pump(nv3d_ctx *nv)
{
	while (wl_display_prepare_read_queue(nv->wl_dpy, nv->wl_queue) != 0) {
		wl_display_dispatch_queue_pending(nv->wl_dpy, nv->wl_queue);
	}
	wl_display_flush(nv->wl_dpy);
	struct pollfd pfd = { wl_display_get_fd(nv->wl_dpy), POLLIN, 0 };
	if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) wl_display_read_events(nv->wl_dpy);
	else wl_display_cancel_read(nv->wl_dpy);
	wl_display_dispatch_queue_pending(nv->wl_dpy, nv->wl_queue);
}

/* ---- Async Double-Buffered PBO + 4-Way Unrolled uint64_t SWAR GPU RGB Color Probe ----
 * Zero GPU pipeline stall: enqueues 16x16 GL_LINEAR blit + async PBO pack on trigger slot,
 * maps the prior slot's PBO (queued 16 refreshes / ~111 ms earlier -> guaranteed completed).
 * 4-way SWAR accumulator: 128 x 255 = 32640 <= 65535 per u16 lane (zero carry overflow),
 * measured 18.86 ns/256px on Ryzen 7 5800X (4.61x faster than scalar, 4100/4100 exact). */

static inline void cprobe_sum_rgba256_swar(const uint8_t *rgba, uint32_t out[3])
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	const uint64_t mask = 0x00FF00FF00FF00FFULL;
	uint64_t rb0 = 0, ga0 = 0, rb1 = 0, ga1 = 0;
	uint64_t rb2 = 0, ga2 = 0, rb3 = 0, ga3 = 0;
	for (int i = 0; i < 128; i += 4) {
		uint64_t w0, w1, w2, w3;
		memcpy(&w0, rgba + (i + 0) * 8, 8);
		memcpy(&w1, rgba + (i + 1) * 8, 8);
		memcpy(&w2, rgba + (i + 2) * 8, 8);
		memcpy(&w3, rgba + (i + 3) * 8, 8);
		rb0 += w0 & mask; ga0 += (w0 >> 8) & mask;
		rb1 += w1 & mask; ga1 += (w1 >> 8) & mask;
		rb2 += w2 & mask; ga2 += (w2 >> 8) & mask;
		rb3 += w3 & mask; ga3 += (w3 >> 8) & mask;
	}
	uint64_t rb = (rb0 + rb1) + (rb2 + rb3);
	uint64_t ga = (ga0 + ga1) + (ga2 + ga3);
	out[0] = (uint32_t)(rb & 0xFFFFu) + (uint32_t)((rb >> 32) & 0xFFFFu);
	out[1] = (uint32_t)(ga & 0xFFFFu) + (uint32_t)((ga >> 32) & 0xFFFFu);
	out[2] = (uint32_t)((rb >> 16) & 0xFFFFu) + (uint32_t)((rb >> 48) & 0xFFFFu);
#else
	uint32_t r = 0, g = 0, b = 0;
	for (int i = 0; i < 256; i++) {
		r += rgba[i * 4 + 0];
		g += rgba[i * 4 + 1];
		b += rgba[i * 4 + 2];
	}
	out[0] = r; out[1] = g; out[2] = b;
#endif
}

typedef struct {
	int ok;
	GLuint fbo_src;
	GLuint fbo_dst;
	GLuint down_tex;
	GLuint pbo[2][2];       /* [ring 0..1][eye 0..1], 16*16*4 = 1024 B each */
	int pbo_armed[2];
	int pbo_cur;
	int64_t pbo_slot_k[2];
	int pbo_col_mode[2];
	uint64_t pbo_steps[2];
	int pbo_same_tex[2];
} cprobe_gl_pipe;

static int cprobe_gl_pipe_init(cprobe_gl_pipe *cp)
{
	memset(cp, 0, sizeof *cp);
	if (!p_glGenBuffers || !p_glDeleteBuffers || !p_glBindBuffer ||
	    !p_glBufferData || !p_glMapBufferRange || !p_glUnmapBuffer) {
		return 0;
	}
	p_glGenFramebuffers(1, &cp->fbo_src);
	p_glGenFramebuffers(1, &cp->fbo_dst);
	glGenTextures(1, &cp->down_tex);
	glBindTexture(GL_TEXTURE_2D, cp->down_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glBindTexture(GL_TEXTURE_2D, 0);

	p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, cp->fbo_dst);
	p_glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, cp->down_tex, 0);
	p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

	p_glGenBuffers(4, &cp->pbo[0][0]);
	for (int s = 0; s < 2; s++) {
		for (int e = 0; e < 2; e++) {
			p_glBindBuffer(GL_PIXEL_PACK_BUFFER, cp->pbo[s][e]);
			p_glBufferData(GL_PIXEL_PACK_BUFFER, 16 * 16 * 4, NULL, GL_STREAM_READ);
		}
	}
	p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	cp->ok = 1;
	return 1;
}

static void cprobe_gl_pipe_destroy(cprobe_gl_pipe *cp)
{
	if (cp->pbo[0][0]) p_glDeleteBuffers(4, &cp->pbo[0][0]);
	if (cp->down_tex)  glDeleteTextures(1, &cp->down_tex);
	if (cp->fbo_src)   p_glDeleteFramebuffers(1, &cp->fbo_src);
	if (cp->fbo_dst)   p_glDeleteFramebuffers(1, &cp->fbo_dst);
	memset(cp, 0, sizeof *cp);
}

static void cprobe_gl_pipe_step(cprobe_gl_pipe *cp, nv3d_ctx *nv,
                                GLuint tex_l, GLuint tex_r, int w, int h,
                                int64_t slot_k, int col_mode, uint64_t fb_steps)
{
	if (!cp->ok || !tex_l || !tex_r || w <= 0 || h <= 0) return;

	int cur = cp->pbo_cur;
	int prev = cur ^ 1;
	if (cp->pbo_armed[prev]) {
		uint32_t sum_l[3] = {0, 0, 0}, sum_r[3] = {0, 0, 0};
		int ok_l = 0, ok_r = 0;

		p_glBindBuffer(GL_PIXEL_PACK_BUFFER, cp->pbo[prev][0]);
		const uint8_t *pl = (const uint8_t *)p_glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, 1024, GL_MAP_READ_BIT);
		if (pl) {
			cprobe_sum_rgba256_swar(pl, sum_l);
			p_glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
			ok_l = 1;
		}
		p_glBindBuffer(GL_PIXEL_PACK_BUFFER, cp->pbo[prev][1]);
		const uint8_t *pr = (const uint8_t *)p_glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, 1024, GL_MAP_READ_BIT);
		if (pr) {
			cprobe_sum_rgba256_swar(pr, sum_r);
			p_glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
			ok_r = 1;
		}
		p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		cp->pbo_armed[prev] = 0;

		if (ok_l && ok_r) {
			const double inv = 1.0 / 256.0;
			double lr = (double)sum_l[0] * inv, lg = (double)sum_l[1] * inv, lb = (double)sum_l[2] * inv;
			double rr = (double)sum_r[0] * inv, rg = (double)sum_r[1] * inv, rb = (double)sum_r[2] * inv;
			double lgex = lg - 0.5 * (lr + lb);
			double rgex = rg - 0.5 * (rr + rb);
			double step_dgex = 0.0;
			double lr_dg = fabs(lg - rg);

			pthread_mutex_lock(&nv->pres_mtx);
			if (nv->cprobe_samples > 0) {
				double dl = fabs(lgex - nv->cprobe_prev_l_gex);
				double dr = fabs(rgex - nv->cprobe_prev_r_gex);
				step_dgex = (dl > dr) ? dl : dr;
				if (step_dgex > nv->cprobe_max_step_dgex) nv->cprobe_max_step_dgex = step_dgex;
			}
			if (lr_dg > nv->cprobe_max_lr_dg) nv->cprobe_max_lr_dg = lr_dg;
			nv->cprobe_l_rgb[0] = lr; nv->cprobe_l_rgb[1] = lg; nv->cprobe_l_rgb[2] = lb;
			nv->cprobe_r_rgb[0] = rr; nv->cprobe_r_rgb[1] = rg; nv->cprobe_r_rgb[2] = rb;
			nv->cprobe_l_gex = lgex;
			nv->cprobe_r_gex = rgex;
			nv->cprobe_prev_l_gex = lgex;
			nv->cprobe_prev_r_gex = rgex;
			nv->cprobe_samples++;
			pthread_mutex_unlock(&nv->pres_mtx);

			fprintf(stderr,
			        "[nv3d_mc] colorprobe: slot=%lld mode=%d steps=%llu sameTex=%d "
			        "L=(%.1f,%.1f,%.1f gex=%+.1f) R=(%.1f,%.1f,%.1f gex=%+.1f) "
			        "L-R=(%+.1f,%+.1f,%+.1f) step_dgex=%.1f\n",
			        (long long)cp->pbo_slot_k[prev], cp->pbo_col_mode[prev],
			        (unsigned long long)cp->pbo_steps[prev], cp->pbo_same_tex[prev],
			        lr, lg, lb, lgex, rr, rg, rb, rgex,
			        lr - rr, lg - rg, lb - rb, step_dgex);
		}
	}

	/* Enqueue async 16x16 GL_LINEAR downscale + PBO pack for L and R (zero pipeline stall) */
	GLuint eyes[2] = { tex_l, tex_r };
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	for (int e = 0; e < 2; e++) {
		p_glBindFramebuffer(GL_READ_FRAMEBUFFER, cp->fbo_src);
		p_glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, eyes[e], 0);
		p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, cp->fbo_dst);
		p_glBlitFramebuffer(0, 0, w, h, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_LINEAR);
		p_glBindFramebuffer(GL_READ_FRAMEBUFFER, cp->fbo_dst);
		p_glBindBuffer(GL_PIXEL_PACK_BUFFER, cp->pbo[cur][e]);
		glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	}
	p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

	cp->pbo_slot_k[cur] = slot_k;
	cp->pbo_col_mode[cur] = col_mode;
	cp->pbo_steps[cur] = fb_steps;
	cp->pbo_same_tex[cur] = (tex_l == tex_r) ? 1 : 0;
	cp->pbo_armed[cur] = 1;
	cp->pbo_cur = prev;
}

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
	dibr_gl_pipe dibr;
	int dibr_ok = pipe_ok ? dibr_gl_pipe_init(&dibr) : 0;
	cprobe_gl_pipe cprobe;
	int cprobe_ok = pipe_ok ? cprobe_gl_pipe_init(&cprobe) : 0;
	int prev_cprobe_on = 0;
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
	GLuint pend_depth_tex = 0;
	int pend_is_dibr = 0;
	float pend_m00 = 0.803f, pend_m22 = 0.0f, pend_m32 = 0.05f, pend_ipd = 0.16f, pend_conv = 2.0f;
	int pend_w = 0, pend_h = 0;
	GLsync pend_fence = NULL;
	int have_pend = 0;
	int dav2_has_tex = 0;
	uint8_t *dav2_stage_rgba = malloc(518u * 294u * 4u);
	float *dav2_stage_depth = malloc(518u * 294u * sizeof(float));

	int64_t win_start_ns = now_ns();
	int64_t prev_swap_ns = 0;
	int swaps_win = 0;
	double max_dt_win = 0.0;

	/* Explicit CPU-pacer state (no probing, no automatic fallback) */
	double next_pace_us = 0.0;
	double prev_vrr_hz = -1.0;

	while (1) {
		pthread_mutex_lock(&nv->pres_mtx);
		if (nv->pres_stop) {
			pthread_mutex_unlock(&nv->pres_mtx);
			break;
		}
		if (nv->pub_gen != seen_gen && nv->pub_tex[0] && (nv->pub_is_dibr || nv->pub_tex[1])) {
			if (pend_fence) {
				p_glDeleteSync(pend_fence);
				pend_fence = NULL;
			}
			pend_tex[0]    = nv->pub_tex[0];
			pend_tex[1]    = nv->pub_tex[1];
			pend_depth_tex = nv->pub_depth_tex;
			pend_is_dibr   = nv->pub_is_dibr;
			pend_m00       = nv->pub_m00;
			pend_m22       = nv->pub_m22;
			pend_m32       = nv->pub_m32;
			pend_ipd       = nv->pub_ipd;
			pend_conv      = nv->pub_conv;
			pend_w = nv->pub_w;
			pend_h = nv->pub_h;
			pend_fence = nv->pub_fence;
			nv->pub_fence = NULL;
			seen_gen = nv->pub_gen;
			have_pend = 1;
			__atomic_store_n(&nv->own_pend_l, (uint32_t)pend_tex[0], __ATOMIC_SEQ_CST);
			__atomic_store_n(&nv->own_pub_l, 0u, __ATOMIC_SEQ_CST);
		}
		int swap_eyes     = nv->pres_swap_eyes;
		int cal_card      = nv->pres_cal_card;
		int col_mode      = nv->pres_col_mode;
		float xtalk       = nv->pres_xtalk;
		int sbs_1080      = nv->pres_sbs_1080;
		int render_mode   = nv->req_render_mode;
		float stab_alpha  = nv->req_stab_alpha;
		double vrr_hz     = nv->req_vrr_hz;
		pthread_mutex_unlock(&nv->pres_mtx);

		if (render_mode == NV3D_RENDER_DIBR_DAV2) {
			nv3d_ensure_dav2_started(nv);
		}

		EGLint win_w = 0, win_h = 0;
		eglQuerySurface(nv->egl_dpy, nv->egl_win_surf, EGL_WIDTH, &win_w);
		eglQuerySurface(nv->egl_dpy, nv->egl_win_surf, EGL_HEIGHT, &win_h);
		if (win_w < 1) win_w = 1;
		if (win_h < 1) win_h = 1;

		/* Only explicit user changes to req_vrr_hz alter presentation pacing; window resizes
		 * and fullscreen transitions never probe, reset, or fall back automatically. */
		if (fabs(vrr_hz - prev_vrr_hz) > 0.1) {
			prev_vrr_hz = vrr_hz;
			next_pace_us = 0.0;
			int new_st = (vrr_hz >= 30.0) ? NV3D_VRR_LOCKED : NV3D_VRR_VSYNC;
			pthread_mutex_lock(&nv->pres_mtx);
			nv->vrr_state = new_st;
			pthread_mutex_unlock(&nv->pres_mtx);

			pthread_mutex_lock(&nv->mtx);
			nv->vrr_locked_hz = (!nv->fb_ok && new_st == NV3D_VRR_LOCKED) ? vrr_hz : 0.0;
			if (vrr_hz >= 30.0) {
				nv->disp_period_us = 1e6 / vrr_hz;
				nv->track_nom_period_us = nv->disp_period_us;
				nv->crystal_n = 0;
				nv->crystal_period_us = nv->disp_period_us;
			}
			pthread_mutex_unlock(&nv->mtx);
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
				if (pend_is_dibr && dibr_ok) {
					/* Optionally submit 518x294 downscale to async Thread 4 (Depth Anything V2) */
					int use_dav2 = 0;
					if (render_mode == NV3D_RENDER_DIBR_DAV2 && dav2_stage_rgba && dav2_stage_depth) {
						int d_ready = 0, d_busy = 1, d_out = 0;
						pthread_mutex_lock(&nv->dav2_mtx);
						d_ready = nv->dav2_ready;
						d_busy  = nv->dav2_in_pending;
						if (nv->dav2_out_ready) {
							memcpy(dav2_stage_depth, nv->dav2_out_depth, 518u * 294u * sizeof(float));
							nv->dav2_out_ready = 0;
							d_out = 1;
						}
						pthread_mutex_unlock(&nv->dav2_mtx);

						if (d_out) {
							glBindTexture(GL_TEXTURE_2D, dibr.dav2_tex);
							glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
							glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 518, 294, GL_RED, GL_FLOAT, dav2_stage_depth);
							glBindTexture(GL_TEXTURE_2D, 0);
							dav2_has_tex = 1;
						}
						if (d_ready && !d_busy) {
							p_glBindFramebuffer(GL_READ_FRAMEBUFFER, dibr.fbo);
							p_glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pend_tex[0], 0);
							p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dibr.fbo_down);
							p_glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dibr.down_tex, 0);
							p_glBlitFramebuffer(0, 0, pend_w, pend_h, 0, 0, 518, 294, GL_COLOR_BUFFER_BIT, GL_LINEAR);
							p_glBindFramebuffer(GL_READ_FRAMEBUFFER, dibr.fbo_down);
							glPixelStorei(GL_PACK_ALIGNMENT, 1);
							glReadPixels(0, 0, 518, 294, GL_RGBA, GL_UNSIGNED_BYTE, dav2_stage_rgba);
							p_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
							p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

							pthread_mutex_lock(&nv->dav2_mtx);
							memcpy(nv->dav2_in_rgba, dav2_stage_rgba, 518u * 294u * 4u);
							nv->dav2_in_pending = 1;
							pthread_cond_signal(&nv->dav2_cv);
							pthread_mutex_unlock(&nv->dav2_mtx);
						}
						use_dav2 = (d_ready && dav2_has_tex) ? 1 : 0;
					}

					GLuint dtex = use_dav2 ? dibr.dav2_tex : pend_depth_tex;
					if (dtex) {
						dibr_gl_pipe_run(&dibr, &pipe, pend_tex[0], dtex, pend_w, pend_h,
						                 use_dav2, pend_m00, pend_m22, pend_m32,
						                 pend_ipd, pend_conv, stab_alpha);
						nv->ready_tex[0] = dibr.eye_tex[0];
						nv->ready_tex[1] = dibr.eye_tex[1];
						pthread_mutex_lock(&nv->pres_mtx);
						nv->dibr_frames++;
						pthread_mutex_unlock(&nv->pres_mtx);
					} else {
						nv->ready_tex[0] = pend_tex[0];
						nv->ready_tex[1] = pend_tex[0];
					}
					nv->ready_w = pend_w;
					nv->ready_h = pend_h;
					nv->ready_valid = 1;
					/* Keep source ring texture pend_tex[0] pinned across this swap while dibr_gl_pipe_run drains on GPU */
					__atomic_store_n(&nv->own_ready_l, (uint32_t)pend_tex[0], __ATOMIC_SEQ_CST);
				} else {
					nv->ready_tex[0] = pend_tex[0];
					nv->ready_tex[1] = pend_tex[1];
					nv->ready_w = pend_w;
					nv->ready_h = pend_h;
					nv->ready_valid = 1;
					__atomic_store_n(&nv->own_ready_l, (uint32_t)nv->ready_tex[0], __ATOMIC_SEQ_CST);
				}
				have_pend = 0;
				__atomic_store_n(&nv->own_pend_l, 0u, __ATOMIC_SEQ_CST);
			}
		}

		int pace_active = (vrr_hz >= 30.0);

		double paced_hz = pace_active ? vrr_hz : 0.0;
		if (nv->fb_ok && paced_hz != nv->fb_paced_hz) {
			nv->fb_paced_hz = paced_hz;
			pthread_mutex_lock(&nv->mtx);
			nv->fb_locked = 0;
			pthread_mutex_unlock(&nv->mtx);
		}

		/* Slots count commits (+1 per frame, eyes strictly alternating) whenever something
		 * reports where each commit landed: the display feedback, or the host pacer. Only the
		 * fallback without feedback and without pacing predicts the slot from the swap-time PLL. */
		int64_t packed = (pace_active || nv->fb_ok) ? nv3d_next_slot_packed(nv)
		                                              : nv3d_predict_slot_packed(nv, now_ns());
		int eye = (int)(packed & 1LL);
		int is_black = (int)((packed >> 1) & 1LL);
		int64_t slot_k = packed >> 2;

		/* Atomic stereo-pair latch on Left-eye boundary (or immediate in Full-SBS) -> zero mid-cycle tear */
		if (nv->ready_valid && (!nv->front_valid || col_mode == NV3D_COL_SBS || (eye == 0 && !is_black))) {
			nv->front_tex[0] = nv->ready_tex[0];
			nv->front_tex[1] = nv->ready_tex[1];
			nv->front_w = nv->ready_w;
			nv->front_h = nv->ready_h;
			nv->front_valid = 1;
			nv->ready_valid = 0;
			__atomic_store_n(&nv->own_front_l, (uint32_t)nv->front_tex[0], __ATOMIC_SEQ_CST);
			__atomic_store_n(&nv->own_ready_l, 0u, __ATOMIC_SEQ_CST);
		}

		int cprobe_on = __atomic_load_n(&nv->cprobe_enabled, __ATOMIC_ACQUIRE);
		if (__builtin_expect(cprobe_on, 0)) {
			if (cprobe_ok && nv->front_valid && ((slot_k & 15LL) == 0)) {
				pthread_mutex_lock(&nv->mtx);
				uint64_t cur_steps = nv->fb_steps;
				pthread_mutex_unlock(&nv->mtx);
				cprobe_gl_pipe_step(&cprobe, nv, nv->front_tex[0], nv->front_tex[1],
				                    nv->front_w, nv->front_h, slot_k, col_mode, cur_steps);
			}
			prev_cprobe_on = 1;
		} else if (__builtin_expect(prev_cprobe_on, 0)) {
			cprobe.pbo_armed[0] = 0;
			cprobe.pbo_armed[1] = 0;
			prev_cprobe_on = 0;
		}

		p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		glViewport(0, 0, win_w, win_h);

		int disp_eye = (col_mode == NV3D_COL_SBS) ? (swap_eyes ? 1 : 0) : (swap_eyes ? (eye ^ 1) : eye);
		if (!is_black && cal_card) {
			stereo_gl_pipe_draw(&pipe, 0u, 0u, 1, eye, disp_eye, col_mode, 1, 0.0f, win_w, win_h, sbs_1080);
		} else if (!is_black && nv->front_valid && nv->front_tex[0] && nv->front_tex[1]) {
			GLuint t_self  = nv->front_tex[disp_eye];
			GLuint t_other = nv->front_tex[disp_eye ^ 1];
			int nearest = (col_mode != NV3D_COL_SBS && nv->front_w == win_w && nv->front_h == win_h);
			stereo_gl_pipe_draw(&pipe, t_self, t_other, nearest, eye, disp_eye, col_mode, 0, xtalk, win_w, win_h, sbs_1080);
		} else {
			glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT);
		}

		if (!nv->pres_no_err && ((slot_k & 63LL) == 0) && glGetError() != GL_NO_ERROR) {
			pthread_mutex_lock(&nv->pres_mtx);
			nv->pres_gl_errs++;
			pthread_mutex_unlock(&nv->pres_mtx);
		}

		/* Zero-Whiplash Master CLOCK_MONOTONIC VRR Pacer (0.1 us RMS stepped sleep + slew cap):
		 * Completes tiny HIGH-priority Col-Shut1px GPU draw BEFORE sleeping to exact VRR boundary;
		 * never compresses a subsequent frame into a short whiplash interval after a late frame. */
		if (pace_active) {
			glFinish();
			double step_us = 1e6 / vrr_hz;
			double tn = now_us();
			if (next_pace_us <= 0.0) {
				next_pace_us = tn + step_us;
				sleep_until_us(next_pace_us, 1400.0);
				next_pace_us += step_us;
			} else if (tn > next_pace_us + 300.0) {
				next_pace_us = tn + step_us;
			} else if (tn > next_pace_us) {
				double over = tn - next_pace_us;
				double recover = over < 40.0 ? over : 40.0;
				next_pace_us = tn + step_us - recover;
			} else {
				sleep_until_us(next_pace_us, 1400.0);
				next_pace_us += step_us;
			}
		}

		if (nv->fb_ok) nv3d_fb_request(nv, slot_k);
		eglSwapBuffers(nv->egl_dpy, nv->egl_win_surf);
		int64_t t_swap = now_ns();
		if (nv->fb_ok) nv3d_fb_pump(nv);
		else nv3d_vblank_hint(nv, t_swap, slot_k);

		/* Broadcast Left-eye pair boundary to Thread 1 (when integer lockDiv applies) */
		if (eye == 0 && !is_black) {
			pthread_mutex_lock(&nv->pair_mtx);
			nv->pair_epoch++;
			pthread_cond_broadcast(&nv->pair_cv);
			pthread_mutex_unlock(&nv->pair_mtx);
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
	free(dav2_stage_rgba);
	free(dav2_stage_depth);
	cprobe_gl_pipe_destroy(&cprobe);
	dibr_gl_pipe_destroy(&dibr);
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
	pthread_condattr_t cv_attr;
	pthread_condattr_init(&cv_attr);
	pthread_condattr_setclock(&cv_attr, CLOCK_MONOTONIC);
	pthread_cond_init(&nv->cv, &cv_attr);
	pthread_condattr_destroy(&cv_attr);
	pthread_mutex_init(&nv->pres_mtx, NULL);
	pthread_mutex_init(&nv->pair_mtx, NULL);
	pthread_condattr_t pair_attr;
	pthread_condattr_init(&pair_attr);
	pthread_condattr_setclock(&pair_attr, CLOCK_MONOTONIC);
	pthread_cond_init(&nv->pair_cv, &pair_attr);
	pthread_condattr_destroy(&pair_attr);
	pthread_mutex_init(&nv->dav2_mtx, NULL);
	pthread_cond_init(&nv->dav2_cv, NULL);
	nv->req_seq = NV3D_SEQ_ALT;
	nv->req_disp_hz = 120.0;
	nv->req_emit_override_hz = 0.0;
	nv->req_phase_us = 5600.0;
	nv->req_shutter_us = 1200.0;
	nv->disp_period_us = 1e6 / 120.0;
	nv->track_nom_period_us = nv->disp_period_us;
	nv->crystal_period_us = nv->disp_period_us;
	nv->last_drawn_k = -1;
	nv->hw_poll_div = 2;
	nv->harmonic_lock = 1;
	nv->p1431_in_spec = 1;
	nv->pres_swap_eyes = 1;
	nv->pres_col_mode = NV3D_COL_1PX;
	nv->pres_xtalk = 0.0f;
	nv->pres_sbs_1080 = 1;
	nv->req_render_mode = NV3D_RENDER_DUAL;
	nv->req_stab_alpha = 0.72f;
	nv->req_vrr_hz = 0.0;
	nv->req_vrr_force = 0;
	nv->vrr_state = NV3D_VRR_VSYNC;
	const char *env_cp = getenv("NV3D_COLOR_PROBE");
	if (env_cp && env_cp[0] == '1') nv->cprobe_enabled = 1;

	libusb_context *ctx = NULL;
	libusb_device_handle *h = NULL;
	/* NV3D_NO_USB=1: software-only context (tools/dplltest.c), the emitter is left untouched. */
	const char *no_usb = getenv("NV3D_NO_USB");
	if (!(no_usb && no_usb[0] == '1') && libusb_init(&ctx) == 0) {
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
	stereo_gl_pipe_draw(&pipe, t_self, t_other, 1, seq_eye & 1, disp_eye,
	                    clamp_col_mode(col_mode), cal_card ? 1 : 0, clamp_xtalk(xtalk), w, h, 1);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out_rgba);
	GLenum err = glGetError();

	p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
	p_glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &dst_tex);
	stereo_gl_pipe_destroy(&pipe);
	return (err == GL_NO_ERROR) ? 0 : -4;
}

/* Live GPU verification of the exact async double-buffered PBO + 4-way SWAR color probe path.
 * Runs 2 probe steps (step 0 enqueues PBO slot 0; step 1 drains slot 0 via SWAR + enqueues slot 1)
 * and writes [L_r, L_g, L_b, R_r, R_g, R_b, L_gex, R_gex] into out8. Returns 0 on zero GL errors. */
int nv3d_test_color_probe_verify(uint32_t tex_l, uint32_t tex_r, int w, int h, double out8[8])
{
	if (!out8 || !tex_l || !tex_r || w <= 0 || h <= 0) return -1;
	if (!load_gl_procs()) return -2;

	cprobe_gl_pipe cp;
	if (!cprobe_gl_pipe_init(&cp)) return -3;

	nv3d_ctx tmp;
	memset(&tmp, 0, sizeof tmp);
	pthread_mutex_init(&tmp.pres_mtx, NULL);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	/* Step 0 arms PBO[0]; glFinish ensures DMA completes; Step 1 drains PBO[0] via SWAR */
	cprobe_gl_pipe_step(&cp, &tmp, tex_l, tex_r, w, h, 0, NV3D_COL_2PX, 0);
	glFinish();
	cprobe_gl_pipe_step(&cp, &tmp, tex_l, tex_r, w, h, 16, NV3D_COL_2PX, 0);
	GLenum err = glGetError();

	out8[0] = tmp.cprobe_l_rgb[0];
	out8[1] = tmp.cprobe_l_rgb[1];
	out8[2] = tmp.cprobe_l_rgb[2];
	out8[3] = tmp.cprobe_r_rgb[0];
	out8[4] = tmp.cprobe_r_rgb[1];
	out8[5] = tmp.cprobe_r_rgb[2];
	out8[6] = tmp.cprobe_l_gex;
	out8[7] = tmp.cprobe_r_gex;
	uint64_t nsamp = tmp.cprobe_samples;

	cprobe_gl_pipe_destroy(&cp);
	pthread_mutex_destroy(&tmp.pres_mtx);
	if (err != GL_NO_ERROR) return -4;
	return (nsamp == 1) ? 0 : -5;
}

void nv3d_set_color_probe(nv3d_ctx *nv, int on)
{
	if (!nv) return;
	int v = on ? 1 : 0;
	pthread_mutex_lock(&nv->pres_mtx);
	if (v) {
		nv->cprobe_samples = 0;
		nv->cprobe_max_step_dgex = 0.0;
		nv->cprobe_max_lr_dg = 0.0;
	}
	__atomic_store_n(&nv->cprobe_enabled, v, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&nv->pres_mtx);
	fprintf(stderr, "[nv3d_mc] colorprobe %s\n", v ? "ENABLED (async 16x16 PBO + 4-way SWAR @ 1/16 refresh)" : "DISABLED");
}

/* Fill out[12]:
 * [0]=enabled, [1]=samples, [2..4]=L(R,G,B), [5..7]=R(R,G,B),
 * [8]=L_gex, [9]=R_gex, [10]=max_step_dgex, [11]=max_lr_dg */
void nv3d_color_probe_stats(nv3d_ctx *nv, double out[12])
{
	memset(out, 0, 12 * sizeof(double));
	if (!nv) return;
	pthread_mutex_lock(&nv->pres_mtx);
	out[0]  = (double)__atomic_load_n(&nv->cprobe_enabled, __ATOMIC_ACQUIRE);
	out[1]  = (double)nv->cprobe_samples;
	out[2]  = nv->cprobe_l_rgb[0];
	out[3]  = nv->cprobe_l_rgb[1];
	out[4]  = nv->cprobe_l_rgb[2];
	out[5]  = nv->cprobe_r_rgb[0];
	out[6]  = nv->cprobe_r_rgb[1];
	out[7]  = nv->cprobe_r_rgb[2];
	out[8]  = nv->cprobe_l_gex;
	out[9]  = nv->cprobe_r_gex;
	out[10] = nv->cprobe_max_step_dgex;
	out[11] = nv->cprobe_max_lr_dg;
	pthread_mutex_unlock(&nv->pres_mtx);
}

int nv3d_test_dibr_verify(uint32_t color_tex, uint32_t depth_tex, int w, int h,
                          int depth_mode, float m00, float m22, float m32,
                          float ipd, float conv, float stab_alpha,
                          int col_mode, int sbs_1080, uint8_t *out_rgba)
{
	if (!out_rgba || w <= 0 || h <= 0) return -1;
	if (!load_gl_procs()) return -2;

	stereo_gl_pipe sp;
	dibr_gl_pipe dp;
	if (!stereo_gl_pipe_init(&sp)) return -3;
	if (!dibr_gl_pipe_init(&dp)) { stereo_gl_pipe_destroy(&sp); return -4; }

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	/* Run 2 iterations to exercise both cold-start and temporal depth stabilization history! */
	for (int iter = 0; iter < 2; iter++) {
		dibr_gl_pipe_run(&dp, &sp, color_tex, depth_tex, w, h,
		                 depth_mode, m00, m22, m32, ipd, conv, stab_alpha);
	}

	GLuint fbo = 0, dst_tex = 0;
	p_glGenFramebuffers(1, &fbo);
	glGenTextures(1, &dst_tex);
	glBindTexture(GL_TEXTURE_2D, dst_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
	glViewport(0, 0, w, h);

	stereo_gl_pipe_draw(&sp, dp.eye_tex[0], dp.eye_tex[1], 0, 0, 0,
	                    clamp_col_mode(col_mode), 0, 0.0f, w, h, sbs_1080);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out_rgba);
	GLenum err = glGetError();

	p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
	p_glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &dst_tex);
	dibr_gl_pipe_destroy(&dp);
	stereo_gl_pipe_destroy(&sp);
	return (err == GL_NO_ERROR) ? 0 : -5;
}

void nv3d_set_vrr(nv3d_ctx *nv, double vrr_hz, int vrr_force)
{
	if (!nv) return;
	if (vrr_hz < 0.0 || !isfinite(vrr_hz)) vrr_hz = 0.0;
	if (vrr_hz > 0.0 && vrr_hz < 30.0) vrr_hz = 30.0;
	if (vrr_hz > 240.0) vrr_hz = 240.0;
	int vf = vrr_force ? 1 : 0;

	pthread_mutex_lock(&nv->pres_mtx);
	if (fabs(nv->req_vrr_hz - vrr_hz) > 0.05 || nv->req_vrr_force != vf) {
		nv->req_vrr_hz = vrr_hz;
		nv->req_vrr_force = vf;
		nv->vrr_state = (vrr_hz >= 30.0) ? NV3D_VRR_LOCKED : NV3D_VRR_VSYNC;
	}
	pthread_mutex_unlock(&nv->pres_mtx);

	pthread_mutex_lock(&nv->mtx);
	nv->vrr_locked_hz = (vrr_hz >= 30.0 && !nv->fb_ok) ? vrr_hz : 0.0;
	pthread_mutex_unlock(&nv->mtx);
}

void nv3d_notify_fullscreen(nv3d_ctx *nv, int is_fullscreen)
{
	if (!nv) return;
	pthread_mutex_lock(&nv->pres_mtx);
	nv->is_fullscreen = is_fullscreen ? 1 : 0;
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
	const char *egl_exts = eglQueryString(dpy, EGL_EXTENSIONS);
	int want_high_prio = (egl_exts && strstr(egl_exts, "EGL_IMG_context_priority")) ? 1 : 0;
	EGLContext pres_ctx = EGL_NO_CONTEXT;
	int winning_cand = -1;
	EGLint last_err = EGL_SUCCESS;

	/* Candidate 0: exact match of game_ctx flags + EGL_CONTEXT_PRIORITY_HIGH_IMG (preempts 4K game shaders!) */
	if (want_high_prio) {
		EGLint attr[18];
		int n = 0;
		attr[n++] = EGL_CONTEXT_MAJOR_VERSION; attr[n++] = maj;
		attr[n++] = EGL_CONTEXT_MINOR_VERSION; attr[n++] = min;
		attr[n++] = EGL_CONTEXT_OPENGL_PROFILE_MASK; attr[n++] = EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT;
		attr[n++] = EGL_CONTEXT_PRIORITY_LEVEL_IMG; attr[n++] = EGL_CONTEXT_PRIORITY_HIGH_IMG;
		if (want_fwd)    { attr[n++] = EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE; attr[n++] = EGL_TRUE; }
		if (want_no_err) { attr[n++] = EGL_CONTEXT_OPENGL_NO_ERROR_KHR;       attr[n++] = EGL_TRUE; }
		if (want_dbg)    { attr[n++] = EGL_CONTEXT_OPENGL_DEBUG;              attr[n++] = EGL_TRUE; }
		attr[n++] = EGL_NONE;
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 0; else last_err = eglGetError();
	}
	/* Candidate 1: exact match of game_ctx flags (standard priority fallback) */
	if (pres_ctx == EGL_NO_CONTEXT) {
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
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 1; else last_err = eglGetError();
	}
	/* Candidate 2: 3.3 Core + NO_ERROR_KHR (in case GL_CONTEXT_FLAGS hid bit 3) */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = {
			EGL_CONTEXT_MAJOR_VERSION, maj, EGL_CONTEXT_MINOR_VERSION, min,
			EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
			EGL_CONTEXT_OPENGL_NO_ERROR_KHR, EGL_TRUE, EGL_NONE
		};
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 2; else last_err = eglGetError();
	}
	/* Candidate 3: 3.3 Core + FORWARD_COMPATIBLE (standard non-NO_ERROR) */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = {
			EGL_CONTEXT_MAJOR_VERSION, maj, EGL_CONTEXT_MINOR_VERSION, min,
			EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
			EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE, EGL_TRUE, EGL_NONE
		};
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 3; else last_err = eglGetError();
	}
	/* Candidate 4: 3.3 Core minimal */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = {
			EGL_CONTEXT_MAJOR_VERSION, maj, EGL_CONTEXT_MINOR_VERSION, min,
			EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE
		};
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 4; else last_err = eglGetError();
	}
	/* Candidate 5: default + NO_ERROR_KHR */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = { EGL_CONTEXT_OPENGL_NO_ERROR_KHR, EGL_TRUE, EGL_NONE };
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 5; else last_err = eglGetError();
	}
	/* Candidate 6: default empty attr list */
	if (pres_ctx == EGL_NO_CONTEXT) {
		EGLint attr[] = { EGL_NONE };
		pres_ctx = eglCreateContext(dpy, ecfg, game_ctx, attr);
		if (pres_ctx != EGL_NO_CONTEXT) winning_cand = 6; else last_err = eglGetError();
	}
	if (pres_ctx == EGL_NO_CONTEXT) {
		fprintf(stderr, "[nv3d_mc] presenter_attach: all 7 shared eglCreateContext candidates failed (gl_flags=0x%x, cfg=%d, last_err=0x%x)\n",
		        (unsigned)gl_flags, cfg_id, last_err);
		return -5;
	}
	EGLint granted_prio = 0;
	if (want_high_prio) eglQueryContext(dpy, pres_ctx, EGL_CONTEXT_PRIORITY_LEVEL_IMG, &granted_prio);
	fprintf(stderr, "[nv3d_mc] shared pres_ctx created (cand=%d, GL %d.%d, gl_flags=0x%x, no_err=%d, prio=0x%x)\n",
	        winning_cand, maj, min, (unsigned)gl_flags, want_no_err, (unsigned)granted_prio);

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
	nv->pres_no_err = want_no_err;
	nv->pres_stop = 0;
	nv->pres_shader_ok = 0;
	nv->front_valid = 0;
	nv->ready_valid = 0;
	nv->pub_gen = 0;
	nv->pub_fence = NULL;
	__atomic_store_n(&nv->own_front_l, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&nv->own_ready_l, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&nv->own_pend_l,  0u, __ATOMIC_RELEASE);
	__atomic_store_n(&nv->own_pub_l,   0u, __ATOMIC_RELEASE);
	nv->fb_paced_hz = 0.0;
	nv->fb_ok = nv3d_fb_setup(nv);
	pthread_mutex_lock(&nv->mtx);
	nv->fb_locked = 0;
	if (nv->fb_ok) nv->vrr_locked_hz = 0.0;
	pthread_mutex_unlock(&nv->mtx);

	if (pthread_create(&nv->pres_thr, NULL, nv3d_present_thread, nv) != 0) {
		nv3d_fb_teardown(nv);
		eglMakeCurrent(dpy, win_surf, win_surf, game_ctx);
		if (dummy != EGL_NO_SURFACE) eglDestroySurface(dpy, dummy);
		eglDestroyContext(dpy, pres_ctx);
		return -7;
	}
	nv->pres_attached = 1;
	fprintf(stderr, "[nv3d_mc] PRESENT THREAD ATTACHED (GL %d.%d, surfaceless=%d, display feedback=%s)\n",
	        maj, min, dummy == EGL_NO_SURFACE ? 1 : 0,
	        nv->fb_ok ? "wp_presentation" : "NONE: falling back to swap-time sync");
	return 0;
}

void nv3d_presenter_publish(nv3d_ctx *nv, uint32_t tex_l, uint32_t tex_r, int w, int h,
                            int swap_eyes, int cal_card, int col_mode, float xtalk)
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
	__atomic_store_n(&nv->own_pub_l, tex_l, __ATOMIC_SEQ_CST);
	nv->pub_depth_tex = 0;
	nv->pub_is_dibr = 0;
	nv->pub_w = w;
	nv->pub_h = h;
	nv->pub_fence = fence;
	nv->pub_gen++;
	nv->pres_swap_eyes = swap_eyes ? 1 : 0;
	nv->pres_cal_card  = cal_card ? 1 : 0;
	__atomic_store_n(&nv->pres_col_mode, clamp_col_mode(col_mode), __ATOMIC_RELEASE);
	nv->pres_xtalk     = clamp_xtalk(xtalk);
	pthread_mutex_unlock(&nv->pres_mtx);
}

void nv3d_presenter_publish_dibr(nv3d_ctx *nv, uint32_t tex_color, uint32_t tex_depth,
                                 int w, int h, float m00, float m22, float m32,
                                 float ipd, float conv,
                                 int swap_eyes, int cal_card, int col_mode, float xtalk)
{
	if (!nv || !nv->pres_attached) return;
	GLsync fence = p_glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	glFlush();

	pthread_mutex_lock(&nv->pres_mtx);
	if (nv->pub_fence) {
		p_glDeleteSync(nv->pub_fence);
	}
	nv->pub_tex[0]    = tex_color;
	nv->pub_tex[1]    = tex_color;
	__atomic_store_n(&nv->own_pub_l, tex_color, __ATOMIC_SEQ_CST);
	nv->pub_depth_tex = tex_depth;
	nv->pub_is_dibr   = 1;
	nv->pub_m00       = m00;
	nv->pub_m22       = m22;
	nv->pub_m32       = m32;
	nv->pub_ipd       = ipd;
	nv->pub_conv      = conv;
	nv->pub_w = w;
	nv->pub_h = h;
	nv->pub_fence = fence;
	nv->pub_gen++;
	nv->pres_swap_eyes = swap_eyes ? 1 : 0;
	nv->pres_cal_card  = cal_card ? 1 : 0;
	__atomic_store_n(&nv->pres_col_mode, clamp_col_mode(col_mode), __ATOMIC_RELEASE);
	nv->pres_xtalk     = clamp_xtalk(xtalk);
	pthread_mutex_unlock(&nv->pres_mtx);
}

void nv3d_set_dibr_options(nv3d_ctx *nv, int render_mode, float stab_alpha, int sbs_1080, const char *dav2_dir)
{
	if (!nv) return;
	if (!isfinite(stab_alpha)) stab_alpha = 0.72f;
	if (stab_alpha < 0.0f) stab_alpha = 0.0f;
	if (stab_alpha > 0.95f) stab_alpha = 0.95f;

	pthread_mutex_lock(&nv->pres_mtx);
	nv->req_render_mode = clamp_render_mode(render_mode);
	nv->req_stab_alpha  = stab_alpha;
	nv->pres_sbs_1080   = sbs_1080 ? 1 : 0;
	pthread_mutex_unlock(&nv->pres_mtx);

	if (dav2_dir && *dav2_dir) {
		pthread_mutex_lock(&nv->dav2_mtx);
		snprintf(nv->dav2_dir, sizeof nv->dav2_dir, "%s", dav2_dir);
		pthread_mutex_unlock(&nv->dav2_mtx);
	}
}

void nv3d_dibr_stats(nv3d_ctx *nv, double out[6])
{
	memset(out, 0, 6 * sizeof(double));
	if (!nv) return;
	pthread_mutex_lock(&nv->pres_mtx);
	out[0] = (double)nv->req_render_mode;
	out[3] = (double)nv->dibr_frames;
	out[4] = (double)nv->req_stab_alpha;
	out[5] = (double)nv->pres_sbs_1080;
	pthread_mutex_unlock(&nv->pres_mtx);

	pthread_mutex_lock(&nv->dav2_mtx);
	out[1] = (double)nv->dav2_ready;
	out[2] = nv->dav2_last_ms;
	pthread_mutex_unlock(&nv->dav2_mtx);
}

void nv3d_presenter_set_flags(nv3d_ctx *nv, int swap_eyes, int cal_card, int col_mode, float xtalk)
{
	if (!nv) return;
	pthread_mutex_lock(&nv->pres_mtx);
	nv->pres_swap_eyes = swap_eyes ? 1 : 0;
	nv->pres_cal_card  = cal_card ? 1 : 0;
	__atomic_store_n(&nv->pres_col_mode, clamp_col_mode(col_mode), __ATOMIC_RELEASE);
	nv->pres_xtalk     = clamp_xtalk(xtalk);
	pthread_mutex_unlock(&nv->pres_mtx);

	pthread_mutex_lock(&nv->mtx);
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);
}

void nv3d_presenter_detach(nv3d_ctx *nv)
{
	if (!nv || !nv->pres_attached) return;
	pthread_mutex_lock(&nv->pres_mtx);
	nv->pres_stop = 1;
	pthread_mutex_unlock(&nv->pres_mtx);
	pthread_join(nv->pres_thr, NULL);
	nv3d_fb_teardown(nv);

	pthread_mutex_lock(&nv->pair_mtx);
	nv->pair_epoch++;
	pthread_cond_broadcast(&nv->pair_cv);
	pthread_mutex_unlock(&nv->pair_mtx);

	pthread_mutex_lock(&nv->mtx);
	nv->fb_locked = 0;
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);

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
	__atomic_store_n(&nv->own_front_l, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&nv->own_ready_l, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&nv->own_pend_l,  0u, __ATOMIC_RELEASE);
	__atomic_store_n(&nv->own_pub_l,   0u, __ATOMIC_RELEASE);
	fprintf(stderr, "[nv3d_mc] DECOUPLED EGL PRESENT THREAD DETACHED (winSurf restored to gameCtx)\n");
}

/* Lock-free Pigeonhole 5-slot zero-aliasing ring allocator:
 * pres_ctx owns at most 4 distinct L-tex IDs (front, ready, pend, pub), so with nslots >= 5
 * at least one slot is mathematically guaranteed unowned with zero locks and zero stalls. */
int nv3d_presenter_pick_free_slot(nv3d_ctx *nv, const int32_t *gl_l, int nslots, int start_slot)
{
	if (!gl_l || nslots <= 0) return 0;
	int base = ((start_slot % nslots) + nslots) % nslots;
	if (!nv || !nv->pres_attached) return base;
	/* Forward pipeline order (pub -> pend -> ready -> front) paired with SEQ_CST
	 * destination-before-source handoff stores makes every active stage strictly
	 * linearizable without locks: a texture advancing u->p->r->f can never slip past. */
	uint32_t u = __atomic_load_n(&nv->own_pub_l,   __ATOMIC_SEQ_CST);
	uint32_t p = __atomic_load_n(&nv->own_pend_l,  __ATOMIC_SEQ_CST);
	uint32_t r = __atomic_load_n(&nv->own_ready_l, __ATOMIC_SEQ_CST);
	uint32_t f = __atomic_load_n(&nv->own_front_l, __ATOMIC_SEQ_CST);
	for (int i = 0; i < nslots; i++) {
		int s = (base + i) % nslots;
		uint32_t t = (uint32_t)gl_l[s];
		if (!t) continue;
		int busy = ((t == f) | (t == r) | (t == p) | (t == u));
		if (!busy) return s;
	}
	return base;
}

int nv3d_configure(nv3d_ctx *nv, double disp_hz, int seq, double emit_override_hz,
                   double phase_us, double shutter_us)
{
	if (!nv) return -1;
	if (disp_hz < 30.0) disp_hz = 30.0;
	if (disp_hz > 240.0) disp_hz = 240.0;
	if (seq < NV3D_SEQ_HOLD2 || seq > NV3D_SEQ_AUTO) seq = NV3D_SEQ_AUTO;
	if (emit_override_hz < 0.0) emit_override_hz = 0.0;
	if (emit_override_hz > 0.0 && emit_override_hz < 30.0) emit_override_hz = 30.0;
	if (emit_override_hz > 180.0) emit_override_hz = 180.0;

	pthread_mutex_lock(&nv->mtx);
	if (fabs(disp_hz - nv->req_disp_hz) > 0.5) {
		nv->disp_period_us = 1e6 / disp_hz;
		nv->track_nom_period_us = nv->disp_period_us;
		nv->pll_locked = 0;
		nv->fb_locked = 0;
		nv->crystal_n = 0;
		nv->crystal_period_us = nv->disp_period_us;
		nv->last_z_trim_us = 0.0;
		nv->step_cnt = 0;
		nv->vrr_rate_cnt = 0;
	}
	nv->req_disp_hz = disp_hz;
	nv->req_seq = seq;
	nv->req_emit_override_hz = emit_override_hz;
	nv->req_phase_us = phase_us;
	nv->req_shutter_us = shutter_us;
	__atomic_store_n(&nv->cfg_dirty, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&nv->want_enabled, 1, __ATOMIC_RELEASE);
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);
	return 0;
}

void nv3d_reacquire(nv3d_ctx *nv)
{
	if (!nv) return;
	double t_req = now_us();
	pthread_mutex_lock(&nv->mtx);
	nv->reacq_disp_us = 0.0;
	nv->reacq_req_us = t_req;
	__atomic_store_n(&nv->reacquire_req, 1, __ATOMIC_RELEASE);
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);
}

int nv3d_set_enabled(nv3d_ctx *nv, int on)
{
	if (!nv) return -1;
	pthread_mutex_lock(&nv->mtx);
	__atomic_store_n(&nv->want_enabled, on ? 1 : 0, __ATOMIC_RELEASE);
	if (on) __atomic_store_n(&nv->cfg_dirty, 1, __ATOMIC_RELEASE);
	pthread_cond_signal(&nv->cv);
	pthread_mutex_unlock(&nv->mtx);
	return 0;
}

static int64_t nv3d_next_slot_packed(nv3d_ctx *nv)
{
	pthread_mutex_lock(&nv->mtx);
	double cur_hz = nv->vrr_locked_hz >= 30.0 ? nv->vrr_locked_hz
	                : (nv->disp_period_us > 100.0 ? (1e6 / nv->disp_period_us) : nv->req_disp_hz);
	int seq = resolve_seq(nv->req_seq, cur_hz);
	const seq_desc *sd = &SEQ_TAB[seq];
	int64_t k_next = nv->last_drawn_k + 1;
	nv->last_drawn_k = k_next;
	unsigned slot = (unsigned)k_next & (unsigned)(sd->cycle - 1u);
	int eye = (int)((sd->eye_mask >> slot) & 1u);
	int blk = (int)((sd->blk_mask >> slot) & 1u);
	pthread_mutex_unlock(&nv->mtx);
	return (k_next << 2) | ((int64_t)blk << 1) | (int64_t)eye;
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

	int vrr_master = (nv->vrr_locked_hz >= 30.0);

	/* Dynamic VRR Frequency Follower runs ONLY when not under host VRR master lock */
	if (!vrr_master && nv->prev_raw_swap_us > 0.0) {
		double dt_raw = ts - nv->prev_raw_swap_us;
		if (dt_raw >= 4166.0 && dt_raw <= 35000.0) {
			if (nv->vrr_dt_ema_us <= 0.0 || fabs(dt_raw - nv->vrr_dt_ema_us) > 650.0) {
				nv->vrr_dt_ema_us = dt_raw;
				nv->vrr_rate_cnt = 1;
			} else {
				nv->vrr_dt_ema_us += 0.25 * (dt_raw - nv->vrr_dt_ema_us);
				nv->vrr_rate_cnt++;
			}
			if (nv->pll_locked && nv->vrr_rate_cnt >= DPLL_RATE_CONFIRM &&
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
				nv->reacq_disp_us = 0.0;
				nv->reacq_req_us = now_us();
				__atomic_store_n(&nv->reacquire_req, 1, __ATOMIC_RELEASE);
				pthread_cond_signal(&nv->cv);
				nv->prev_raw_swap_us = ts;
				pthread_mutex_unlock(&nv->mtx);
				return;
			}
		} else {
			nv->vrr_rate_cnt = 0;
		}
	}
	nv->prev_raw_swap_us = ts;

	double p_nom = vrr_master ? (1e6 / nv->vrr_locked_hz)
	               : (nv->track_nom_period_us > 100.0 ? nv->track_nom_period_us : (1e6 / nv->req_disp_hz));
	if (!nv->pll_locked) {
		nv->disp_period_us = p_nom;
		nv->track_nom_period_us = p_nom;
		nv->t_ref_us = ts;
		nv->k_ref = slot_k >= 0 ? slot_k : 0;
		nv->last_drawn_k = nv->k_ref;
		nv->pll_locked = 1;
	} else {
		double p = nv->disp_period_us;
		int64_t dk = (vrr_master && slot_k >= 0) ? (slot_k - nv->k_ref) : llround((ts - nv->t_ref_us) / p);
		if (dk >= 1 && dk <= 8) {
			double t_pred = nv->t_ref_us + (double)dk * p;
			double err = ts - t_pred;
			if (fabs(err) < PLL_OUTLIER_US) {
				nv->step_cnt = 0;
				nv->t_ref_us = t_pred + PLL_ALPHA * err;
				nv->k_ref += dk;
				if (dk == 1) {
					double np = p + PLL_BETA * err;
					double tol = vrr_master ? 0.0010 : 0.0050;
					if (np < p_nom * (1.0 - tol)) np = p_nom * (1.0 - tol);
					if (np > p_nom * (1.0 + tol)) np = p_nom * (1.0 + tol);
					nv->disp_period_us = np;
					if (fabs(err) < 1200.0) nv3d_crystal_sample(nv, ts, p_nom, vrr_master ? 0.0020 : 0.0060);
				}
			} else {
				/* Genuine VRR phase step (>= 2.2 ms): require 4 consistent frames before snapping,
				 * preserving exact slot_k parity with ZERO spurious 0x140D reacq cascade! */
				double wrap_err = err;
				while (wrap_err > 0.5 * p) wrap_err -= p;
				while (wrap_err < -0.5 * p) wrap_err += p;
				if (nv->step_cnt > 0 && fabs(wrap_err - nv->step_err_us) < 400.0) nv->step_cnt++;
				else { nv->step_cnt = 1; nv->step_err_us = wrap_err; }
				if (nv->step_cnt >= 4) {
					int64_t new_k = slot_k >= 0 ? slot_k : (nv->k_ref + dk);
					nv->t_ref_us = ts;
					nv->k_ref = new_k;
					if (!vrr_master) nv->last_drawn_k = new_k;
					nv->reacq_disp_us = 0.0;
					nv->reacq_req_us = now_us();
					__atomic_store_n(&nv->reacquire_req, 1, __ATOMIC_RELEASE);
					pthread_cond_signal(&nv->cv);
					nv->step_cnt = 0;
				}
			}
		} else if (dk > 8 || dk < -4) {
			double cur_hz = nv->disp_period_us > 100.0 ? (1e6 / nv->disp_period_us) : nv->req_disp_hz;
			int seq = resolve_seq(nv->req_seq, cur_hz);
			const seq_desc *sd = &SEQ_TAB[seq];
			int64_t base_k = slot_k >= 0 ? slot_k : (nv->k_ref + (int64_t)sd->cycle);
			nv->t_ref_us = ts;
			nv->k_ref = base_k;
			if (!vrr_master) nv->last_drawn_k = base_k;
			nv->reacq_disp_us = 0.0;
			nv->reacq_req_us = now_us();
			__atomic_store_n(&nv->reacquire_req, 1, __ATOMIC_RELEASE);
			pthread_cond_signal(&nv->cv);
			nv->step_cnt = 0;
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

/* Fill out[20]:
 * [0]=sent, [1]=errs, [2]=avg_usb_us, [3]=jitter_rms_us, [4]=eff_shutter_us,
 * [5]=disp_pll_hz, [6]=emit_hz, [7]=resolved_seq, [8]=hw_enabled, [9]=harmonic_lock,
 * [10]=p1431_in_spec, [11]=reacquires,
 * [12]=pres_attached, [13]=pres_meas_hz, [14]=pres_max_dt_ms, [15]=pres_gl_errs,
 * [16]=vrr_state (0=VSYNC, 1=VRR_LOCKED),
 * [17]=req_vrr_hz, [18]=crystal_hz, [19]=crystal_n */
void nv3d_stats(nv3d_ctx *nv, double out[20])
{
	memset(out, 0, 20 * sizeof(double));
	if (!nv) return;
	pthread_mutex_lock(&nv->mtx);
	double dp = nv->disp_period_us > 1.0 ? nv->disp_period_us : (1e6 / nv->req_disp_hz);
	double dhz = 1e6 / dp;
	int seq = resolve_seq(nv->req_seq, dhz);
	double ehz = (nv->req_emit_override_hz >= 30.0)
	             ? nv->req_emit_override_hz
	             : (dhz / (double)SEQ_TAB[seq].div);
	out[0]  = (double)nv->sent;
	out[1]  = (double)nv->errs;
	out[2]  = nv->send_us_n ? nv->send_us_acc / (double)nv->send_us_n : 0.0;
	out[3]  = sqrt(nv->jitter_sq_ema);
	out[4]  = nv->eff_shutter_us;
	out[5]  = dhz;
	out[6]  = nv->hw_emit_hz > 1.0 ? nv->hw_emit_hz : ehz;
	out[7]  = (double)seq;
	out[8]  = (double)nv->hw_enabled;
	out[9]  = (double)nv->harmonic_lock;
	out[10] = (double)nv->p1431_in_spec;
	out[11] = (double)nv->reacquires;
	out[18] = nv->crystal_period_us > 100.0 ? (1e6 / nv->crystal_period_us) : dhz;
	out[19] = (double)nv->crystal_n;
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

/* Fill out[8] with the display clock as measured through wp_presentation:
 * [0]=feedback usable, [1]=frames presented, [2]=commits discarded (never shown),
 * [3]=confirmed timeline steps (each reacquires the emitter), [4]=rms deviation of display
 * instants from the PLL (us), [5]=commit to display latency (us, EMA), [6]=PLL period (us),
 * [7]=feedback requests the compositor never answered. */
void nv3d_display_stats(nv3d_ctx *nv, double out[8])
{
	memset(out, 0, 8 * sizeof(double));
	if (!nv) return;
	pthread_mutex_lock(&nv->mtx);
	out[0] = (double)nv->fb_ok;
	out[1] = (double)nv->fb_presented;
	out[2] = (double)nv->fb_discarded;
	out[3] = (double)nv->fb_steps;
	out[4] = sqrt(nv->fb_err_sq_ema);
	out[5] = nv->fb_latency_us;
	out[6] = nv->disp_period_us;
	out[7] = (double)nv->fb_unanswered;
	pthread_mutex_unlock(&nv->mtx);
}

/* Fill out with the last display timeline events (up to 16, newest first), 4 doubles each:
 * [0]=display instant (us, CLOCK_MONOTONIC), [1]=slot, [2]=deviation that triggered it (us:
 * 0 for kinds 1 and 2, new minus old period for kind 3, step error for kind 4), [3]=kind
 * (1=first lock, 2=slot count restart, 3=rate adopted, 4=confirmed step). Returns the number
 * of events written (0 for a NULL nv or out). */
int nv3d_display_steps(nv3d_ctx *nv, double *out, int max_events)
{
	if (!nv || !out || max_events <= 0) return 0;
	pthread_mutex_lock(&nv->mtx);
	uint64_t total = nv->fb_ev_total;
	int n = total < (uint64_t)NV3D_STEP_RING ? (int)total : NV3D_STEP_RING;
	if (n > max_events) n = max_events;
	for (int i = 0; i < n; i++) {
		const nv3d_step_ev *e = &nv->fb_ev[(total - 1u - (uint64_t)i) & (uint64_t)(NV3D_STEP_RING - 1)];
		out[4 * i + 0] = e->t_us;
		out[4 * i + 1] = (double)e->slot;
		out[4 * i + 2] = e->err_us;
		out[4 * i + 3] = (double)e->kind;
	}
	pthread_mutex_unlock(&nv->mtx);
	return n;
}

/* Test hooks (tools/dplltest.c): drive the display PLL with a synthetic display timeline and
 * read its state, without a window, a compositor or an emitter.
 * state[8]: [0]=k_ref, [1]=t_ref_us, [2]=period us, [3]=steps, [4]=crystal period us,
 * [5]=crystal samples, [6]=reacquire requested (cleared by this call), [7]=locked. */
void nv3d_test_display_hint(nv3d_ctx *nv, double paced_hz, int64_t slot_k, double t_disp_us, double t_commit_us)
{
	if (!nv) return;
	nv->fb_paced_hz = paced_hz;
	nv3d_display_hint(nv, slot_k, t_disp_us, t_commit_us);
}

void nv3d_test_pll_state(nv3d_ctx *nv, double state[8])
{
	memset(state, 0, 8 * sizeof(double));
	if (!nv) return;
	pthread_mutex_lock(&nv->mtx);
	state[0] = (double)nv->k_ref;
	state[1] = nv->t_ref_us;
	state[2] = nv->disp_period_us;
	state[3] = (double)nv->fb_steps;
	state[4] = nv->crystal_period_us;
	state[5] = (double)nv->crystal_n;
	state[6] = (double)nv->reacquire_req;
	state[7] = (double)(nv->pll_locked && nv->fb_locked);
	nv->reacquire_req = 0;
	pthread_mutex_unlock(&nv->mtx);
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

void nv3d_wait_pair_boundary(nv3d_ctx *nv, int pair_div)
{
	if (!nv || !nv->pres_attached) return;
	if (pair_div < 1) pair_div = 1;
	if (pair_div > 8) pair_div = 8;

	pthread_mutex_lock(&nv->pair_mtx);
	uint64_t cur = nv->pair_epoch;
	uint64_t target = nv->pair_last_seen + (uint64_t)pair_div;
	if (target <= cur || target > cur + (uint64_t)pair_div + 2u) {
		target = cur + (uint64_t)pair_div;
	}
	struct timespec wt;
	clock_gettime(CLOCK_MONOTONIC, &wt);
	int64_t wait_ns = (int64_t)pair_div * 25000000LL + 25000000LL;
	wt.tv_sec += (time_t)(wait_ns / 1000000000LL);
	wt.tv_nsec += (long)(wait_ns % 1000000000LL);
	if (wt.tv_nsec >= 1000000000L) { wt.tv_sec++; wt.tv_nsec -= 1000000000L; }
	while (nv->pair_epoch < target && nv->pres_attached && !nv->pres_stop) {
		if (pthread_cond_timedwait(&nv->pair_cv, &nv->pair_mtx, &wt) != 0) {
			break;
		}
	}
	nv->pair_last_seen = nv->pair_epoch;
	pthread_mutex_unlock(&nv->pair_mtx);
}

void nv3d_close(nv3d_ctx *nv)
{
	if (!nv) return;
	if (nv->pres_attached) {
		nv3d_presenter_detach(nv);
	}
	if (nv->dav2_thr_started) {
		pthread_mutex_lock(&nv->dav2_mtx);
		nv->dav2_stop = 1;
		pthread_cond_signal(&nv->dav2_cv);
		pthread_mutex_unlock(&nv->dav2_mtx);
		pthread_join(nv->dav2_thr, NULL);
		nv->dav2_thr_started = 0;
	}
	free(nv->dav2_in_rgba);
	free(nv->dav2_out_depth);
	if (nv->thr_started) {
		pthread_mutex_lock(&nv->mtx);
		__atomic_store_n(&nv->die, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&nv->want_enabled, 0, __ATOMIC_RELEASE);
		pthread_cond_signal(&nv->cv);
		pthread_mutex_unlock(&nv->mtx);
		pthread_join(nv->thr, NULL);
	}
	pthread_mutex_destroy(&nv->dav2_mtx);
	pthread_cond_destroy(&nv->dav2_cv);
	pthread_mutex_destroy(&nv->pair_mtx);
	pthread_cond_destroy(&nv->pair_cv);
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
	JNIEnv *env, jclass cls, jlong ptr, jint texL, jint texR, jint w, jint h,
	jboolean swapEyes, jboolean calCard, jint colMode, jfloat xtalk)
{
	(void)env; (void)cls;
	nv3d_presenter_publish((nv3d_ctx *)(intptr_t)ptr, (uint32_t)texL, (uint32_t)texR,
	                       (int)w, (int)h, swapEyes ? 1 : 0, calCard ? 1 : 0,
	                       (int)colMode, (float)xtalk);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPresenterSetFlags(
	JNIEnv *env, jclass cls, jlong ptr, jboolean swapEyes, jboolean calCard,
	jint colMode, jfloat xtalk)
{
	(void)env; (void)cls;
	nv3d_presenter_set_flags((nv3d_ctx *)(intptr_t)ptr, swapEyes ? 1 : 0, calCard ? 1 : 0,
	                         (int)colMode, (float)xtalk);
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
	jdouble emit_override_hz, jdouble phase_us, jdouble shutter_us)
{
	(void)env; (void)cls;
	return (jint)nv3d_configure((nv3d_ctx *)(intptr_t)ptr, disp_hz, seq,
	                            emit_override_hz, phase_us, shutter_us);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nReacquire(
	JNIEnv *env, jclass cls, jlong ptr)
{
	(void)env; (void)cls;
	nv3d_reacquire((nv3d_ctx *)(intptr_t)ptr);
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
	double tmp[20];
	nv3d_stats((nv3d_ctx *)(intptr_t)ptr, tmp);
	if (jout && (*env)->GetArrayLength(env, jout) >= 20) {
		(*env)->SetDoubleArrayRegion(env, jout, 0, 20, tmp);
	}
}

JNIEXPORT jdouble JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nMaxShutterUs(
	JNIEnv *env, jclass cls, jdouble disp_hz, jint seq, jdouble emit_override_hz)
{
	(void)env; (void)cls;
	return (jdouble)nv3d_max_shutter_us(disp_hz, seq, emit_override_hz);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nWaitPairBoundary(
	JNIEnv *env, jclass cls, jlong ptr, jint pairDiv)
{
	(void)env; (void)cls;
	nv3d_wait_pair_boundary((nv3d_ctx *)(intptr_t)ptr, (int)pairDiv);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nClose(
	JNIEnv *env, jclass cls, jlong ptr)
{
	(void)env; (void)cls;
	nv3d_close((nv3d_ctx *)(intptr_t)ptr);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPresenterPublishDibr(
	JNIEnv *env, jclass cls, jlong ptr, jint texColor, jint texDepth, jint w, jint h,
	jfloat m00, jfloat m22, jfloat m32, jfloat ipd, jfloat conv,
	jboolean swapEyes, jboolean calCard, jint colMode, jfloat xtalk)
{
	(void)env; (void)cls;
	nv3d_presenter_publish_dibr((nv3d_ctx *)(intptr_t)ptr, (uint32_t)texColor, (uint32_t)texDepth,
	                            (int)w, (int)h, (float)m00, (float)m22, (float)m32,
	                            (float)ipd, (float)conv,
	                            swapEyes ? 1 : 0, calCard ? 1 : 0, (int)colMode, (float)xtalk);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nSetDibrOptions(
	JNIEnv *env, jclass cls, jlong ptr, jint renderMode, jfloat stabAlpha, jboolean sbs1080, jstring jdir)
{
	(void)cls;
	const char *dir = jdir ? (*env)->GetStringUTFChars(env, jdir, NULL) : NULL;
	nv3d_set_dibr_options((nv3d_ctx *)(intptr_t)ptr, (int)renderMode, (float)stabAlpha,
	                      sbs1080 ? 1 : 0, dir);
	if (jdir && dir) (*env)->ReleaseStringUTFChars(env, jdir, dir);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nDibrStats(
	JNIEnv *env, jclass cls, jlong ptr, jdoubleArray jout)
{
	(void)cls;
	double tmp[6];
	nv3d_dibr_stats((nv3d_ctx *)(intptr_t)ptr, tmp);
	if (jout && (*env)->GetArrayLength(env, jout) >= 6) {
		(*env)->SetDoubleArrayRegion(env, jout, 0, 6, tmp);
	}
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nDisplayStats(
	JNIEnv *env, jclass cls, jlong ptr, jdoubleArray jout)
{
	(void)cls;
	double tmp[8];
	nv3d_display_stats((nv3d_ctx *)(intptr_t)ptr, tmp);
	if (jout && (*env)->GetArrayLength(env, jout) >= 8) {
		(*env)->SetDoubleArrayRegion(env, jout, 0, 8, tmp);
	}
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nSetColorProbe(
	JNIEnv *env, jclass cls, jlong ptr, jboolean on)
{
	(void)env; (void)cls;
	nv3d_set_color_probe((nv3d_ctx *)(intptr_t)ptr, on ? 1 : 0);
}

JNIEXPORT void JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nColorProbeStats(
	JNIEnv *env, jclass cls, jlong ptr, jdoubleArray jout)
{
	(void)cls;
	double tmp[12];
	nv3d_color_probe_stats((nv3d_ctx *)(intptr_t)ptr, tmp);
	if (jout && (*env)->GetArrayLength(env, jout) >= 12) {
		(*env)->SetDoubleArrayRegion(env, jout, 0, 12, tmp);
	}
}

JNIEXPORT jint JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nPickFreeSlot(
	JNIEnv *env, jclass cls, jlong ptr, jintArray jglL, jint startSlot)
{
	(void)cls;
	if (!jglL) return 0;
	jsize n = (*env)->GetArrayLength(env, jglL);
	if (n <= 0) return 0;
	if (n > 16) n = 16;
	jint tmp[16];
	(*env)->GetIntArrayRegion(env, jglL, 0, n, tmp);
	return (jint)nv3d_presenter_pick_free_slot((nv3d_ctx *)(intptr_t)ptr, (const int32_t *)tmp, (int)n, (int)startSlot);
}

JNIEXPORT jlong JNICALL Java_io_github_lasimeri_nv3dvision_NativeEmitter_nMonoNs(
	JNIEnv *env, jclass cls)
{
	(void)env; (void)cls;
	return (jlong)nv3d_mono_ns();
}
