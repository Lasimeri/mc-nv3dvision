/* nv3d_dav2.cu: Zero-header-dependency CUDA + TensorRT 10.13 FP16 Depth Anything V2 (ViT-S 518x294)
 * optional native plugin for mc-nv3dvision.
 *
 * Dynamically dlopen()s libnvinfer.so.10 at runtime (zero link-time TensorRT dependency),
 * dispatches exact TensorRT 10.13 pImpl vtable slots (deserializeCudaEngine=0x18,
 * createExecutionContext=0x28, setTensorAddress=0xC0, enqueueV3=0x128), runs fused CUDA
 * GL-bottom-up RGBA8 -> NCHW ImageNet-normalized FP32 input prep, TensorRT FP16 enqueueV3,
 * and fused warp-reduced min/max normalized GL-bottom-up R32F inverse-depth output.
 */
#include <cuda_runtime.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DAV2_W 518
#define DAV2_H 294
#define DAV2_N (DAV2_W * DAV2_H)

/* Minimal Itanium C++ ABI ILogger stub for nvinfer1::ILogger */
typedef struct {
    const void *const *vtable;
} trt_logger_t;

static void trt_log_dtor(void *self) { (void)self; }
static void trt_log_msg(void *self, int32_t severity, const char *msg) {
    (void)self;
    if (severity <= 1 && msg) { /* kINTERNAL_ERROR=0, kERROR=1 */
        fprintf(stderr, "[nv3d_dav2/TRT] sev=%d: %s\n", severity, msg);
    }
}
static const void *const TRT_LOGGER_VTBL[3] = {
    (const void *)trt_log_dtor,
    (const void *)trt_log_dtor,
    (const void *)trt_log_msg
};
static trt_logger_t g_trt_logger = { TRT_LOGGER_VTBL };

/* Exact TensorRT 10.13 pImpl vtable helpers (verified via libvstrt.so disassembly) */
static inline void *trt_impl(void *obj) {
    return *(void *const *)((const char *)obj + 8);
}
static inline const void *const *trt_vtable(void *impl) {
    return *(const void *const *const *)impl;
}
static void trt_destroy(void *obj) {
    if (!obj) return;
    const void *const *vt = *(const void *const *const *)obj;
    typedef void (*dtor_fn)(void *);
    ((dtor_fn)vt[1])(obj); /* Itanium deleting destructor at vtable[1] */
}

/* Fused CUDA kernel: GL bottom-up RGBA8 (518x294) -> top-down NCHW FP32 ImageNet normalized */
__global__ static void k_rgba_gl_to_nchw(const uint8_t *__restrict__ src_rgba,
                                         float *__restrict__ dst_nchw) {
    int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= DAV2_N) return;
    int x = idx % DAV2_W;
    int y_top = idx / DAV2_W;
    int y_gl = (DAV2_H - 1) - y_top; /* Flip GL bottom-up -> ViT top-down */
    int soff = (y_gl * DAV2_W + x) * 4;
    const float inv255 = 1.0f / 255.0f;
    float r = ((float)src_rgba[soff + 0] * inv255 - 0.485f) * (1.0f / 0.229f);
    float g = ((float)src_rgba[soff + 1] * inv255 - 0.456f) * (1.0f / 0.224f);
    float b = ((float)src_rgba[soff + 2] * inv255 - 0.406f) * (1.0f / 0.225f);
    dst_nchw[idx]                = r;
    dst_nchw[idx + DAV2_N]       = g;
    dst_nchw[idx + DAV2_N * 2]   = b;
}

/* Block-level atomic min/max (ordered float-as-int trick) for zero-stall GPU range reduction */
__device__ static inline int float_to_ordered_int(float f) {
    int i = __float_as_int(f);
    return (i >= 0) ? i : (i ^ 0x7FFFFFFF);
}
__device__ static inline float ordered_int_to_float(int i) {
    return __int_as_float((i >= 0) ? i : (i ^ 0x7FFFFFFF));
}

__global__ static void k_depth_minmax(const float *__restrict__ raw_depth, int *__restrict__ out_mm) {
    __shared__ int s_min[256];
    __shared__ int s_max[256];
    int tid = threadIdx.x;
    int lo = 0x7F800000;
    int hi = (int)0xFF800000;
    for (int idx = blockIdx.x * blockDim.x + tid; idx < DAV2_N; idx += blockDim.x * gridDim.x) {
        float v = raw_depth[idx];
        if (isfinite(v)) {
            int oi = float_to_ordered_int(v);
            if (oi < lo) lo = oi;
            if (oi > hi) hi = oi;
        }
    }
    s_min[tid] = lo;
    s_max[tid] = hi;
    __syncthreads();
    for (int s = 128; s > 0; s >>= 1) {
        if (tid < s) {
            if (s_min[tid + s] < s_min[tid]) s_min[tid] = s_min[tid + s];
            if (s_max[tid + s] > s_max[tid]) s_max[tid] = s_max[tid + s];
        }
        __syncthreads();
    }
    if (tid == 0) {
        atomicMin(&out_mm[0], s_min[0]);
        atomicMax(&out_mm[1], s_max[0]);
    }
}

/* Normalize Depth Anything V2 output -> [0, 1] GL bottom-up inverse depth (0=far, 1=near) */
__global__ static void k_depth_norm_to_gl(const float *__restrict__ raw_depth,
                                          const int *__restrict__ mm,
                                          float *__restrict__ out_gl,
                                          float ema_lo, float ema_hi) {
    int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= DAV2_N) return;
    float d_min = ordered_int_to_float(mm[0]);
    float d_max = ordered_int_to_float(mm[1]);
    if (ema_hi > ema_lo + 1e-4f) {
        /* Soft temporal range anchor prevents global brightness/scale pumping on scene cuts */
        d_min = 0.25f * d_min + 0.75f * ema_lo;
        d_max = 0.25f * d_max + 0.75f * ema_hi;
    }
    float span = fmaxf(d_max - d_min, 1e-4f);
    int x = idx % DAV2_W;
    int y_top = idx / DAV2_W;
    int y_gl = (DAV2_H - 1) - y_top;
    float v = raw_depth[idx];
    float norm = isfinite(v) ? fminf(1.0f, fmaxf(0.0f, (v - d_min) / span)) : 0.0f;
    out_gl[y_gl * DAV2_W + x] = norm;
}

typedef struct nv3d_dav2 {
    void *trt_dl;
    void *trt_runtime;
    void *trt_engine;
    void *trt_ctx;
    cudaStream_t stream;
    uint8_t *d_rgba;
    float *d_in_nchw;
    float *d_out_raw;
    float *d_out_gl;
    int *d_mm;
    int h_mm[2];
    float ema_lo;
    float ema_hi;
    int has_ema;
} nv3d_dav2;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

extern "C" {

nv3d_dav2 *nv3d_dav2_open(const char *engine_path, const char *trt_lib_path) {
    if (!engine_path || !*engine_path) return NULL;
    FILE *f = fopen(engine_path, "rb");
    if (!f) {
        fprintf(stderr, "[nv3d_dav2] engine not found: %s\n", engine_path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 1024 || sz > (512L * 1024L * 1024L)) {
        fclose(f);
        return NULL;
    }
    void *blob = malloc((size_t)sz);
    if (!blob || fread(blob, 1, (size_t)sz, f) != (size_t)sz) {
        free(blob);
        fclose(f);
        return NULL;
    }
    fclose(f);

    char home_cand[512] = {0};
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(home_cand, sizeof home_cand, "%s/SVP4/rife/vsmlrt-cuda/libnvinfer.so.10", home);
    }
    const char *env_trt = getenv("NV3D_TRT_LIB");
    const char *cands[5] = {
        (trt_lib_path && *trt_lib_path) ? trt_lib_path : NULL,
        (env_trt && *env_trt) ? env_trt : NULL,
        "libnvinfer.so.10",
        "/usr/lib/libnvinfer.so.10",
        home_cand[0] ? home_cand : NULL
    };
    void *dl = NULL;
    for (int i = 0; i < 5 && !dl; i++) {
        if (!cands[i]) continue;
        dl = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (!dl) {
        fprintf(stderr, "[nv3d_dav2] libnvinfer.so.10 not available (%s)\n", dlerror());
        free(blob);
        return NULL;
    }

    typedef int32_t (*p_get_ver)(void);
    typedef void *(*p_create_rt)(void *, int32_t);
    p_get_ver fn_ver = (p_get_ver)dlsym(dl, "getInferLibVersion");
    p_create_rt fn_rt = (p_create_rt)dlsym(dl, "createInferRuntime_INTERNAL");
    if (!fn_ver || !fn_rt) {
        fprintf(stderr, "[nv3d_dav2] missing TensorRT entrypoints\n");
        dlclose(dl);
        free(blob);
        return NULL;
    }
    int32_t trt_ver = fn_ver();
    void *rt = fn_rt(&g_trt_logger, trt_ver);
    if (!rt) {
        fprintf(stderr, "[nv3d_dav2] createInferRuntime_INTERNAL(ver=%d) failed\n", trt_ver);
        dlclose(dl);
        free(blob);
        return NULL;
    }

    typedef void *(*p_deser)(void *, const void *, size_t);
    void *rt_i = trt_impl(rt);
    p_deser fn_deser = (p_deser)trt_vtable(rt_i)[0x18 / 8];
    void *eng = fn_deser(rt_i, blob, (size_t)sz);
    free(blob);
    if (!eng) {
        fprintf(stderr, "[nv3d_dav2] deserializeCudaEngine failed for %s\n", engine_path);
        trt_destroy(rt);
        dlclose(dl);
        return NULL;
    }

    typedef void *(*p_create_ctx)(void *, int32_t);
    void *eng_i = trt_impl(eng);
    p_create_ctx fn_ctx = (p_create_ctx)trt_vtable(eng_i)[0x28 / 8];
    void *ectx = fn_ctx(eng_i, 0); /* kSTATIC = 0 */
    if (!ectx) {
        fprintf(stderr, "[nv3d_dav2] createExecutionContext failed\n");
        trt_destroy(eng);
        trt_destroy(rt);
        dlclose(dl);
        return NULL;
    }

    nv3d_dav2 *ctx = (nv3d_dav2 *)calloc(1, sizeof *ctx);
    if (!ctx) {
        trt_destroy(ectx);
        trt_destroy(eng);
        trt_destroy(rt);
        dlclose(dl);
        return NULL;
    }
    ctx->trt_dl = dl;
    ctx->trt_runtime = rt;
    ctx->trt_engine = eng;
    ctx->trt_ctx = ectx;

    if (cudaStreamCreateWithFlags(&ctx->stream, cudaStreamNonBlocking) != cudaSuccess ||
        cudaMalloc(&ctx->d_rgba, (size_t)DAV2_N * 4) != cudaSuccess ||
        cudaMalloc(&ctx->d_in_nchw, (size_t)DAV2_N * 3 * sizeof(float)) != cudaSuccess ||
        cudaMalloc(&ctx->d_out_raw, (size_t)DAV2_N * sizeof(float)) != cudaSuccess ||
        cudaMalloc(&ctx->d_out_gl, (size_t)DAV2_N * sizeof(float)) != cudaSuccess ||
        cudaMalloc(&ctx->d_mm, 2 * sizeof(int)) != cudaSuccess) {
        fprintf(stderr, "[nv3d_dav2] CUDA allocation failed\n");
        if (ctx->d_mm) cudaFree(ctx->d_mm);
        if (ctx->d_out_gl) cudaFree(ctx->d_out_gl);
        if (ctx->d_out_raw) cudaFree(ctx->d_out_raw);
        if (ctx->d_in_nchw) cudaFree(ctx->d_in_nchw);
        if (ctx->d_rgba) cudaFree(ctx->d_rgba);
        if (ctx->stream) cudaStreamDestroy(ctx->stream);
        trt_destroy(ectx);
        trt_destroy(eng);
        trt_destroy(rt);
        dlclose(dl);
        free(ctx);
        return NULL;
    }

    typedef bool (*p_set_addr)(void *, const char *, void *);
    void *ctx_i = trt_impl(ectx);
    p_set_addr fn_set = (p_set_addr)trt_vtable(ctx_i)[0xC0 / 8];
    bool ok_in  = fn_set(ctx_i, "pixel_values", ctx->d_in_nchw);
    bool ok_out = fn_set(ctx_i, "predicted_depth", ctx->d_out_raw);
    if (!ok_in || !ok_out) {
        fprintf(stderr, "[nv3d_dav2] setTensorAddress failed (in=%d out=%d)\n", ok_in, ok_out);
        cudaFree(ctx->d_mm);
        cudaFree(ctx->d_out_gl);
        cudaFree(ctx->d_out_raw);
        cudaFree(ctx->d_in_nchw);
        cudaFree(ctx->d_rgba);
        cudaStreamDestroy(ctx->stream);
        trt_destroy(ectx);
        trt_destroy(eng);
        trt_destroy(rt);
        dlclose(dl);
        free(ctx);
        return NULL;
    }

    fprintf(stderr, "[nv3d_dav2] Depth Anything V2 ViT-S TensorRT %d FP16 engine READY (%dx%d)\n",
            trt_ver, DAV2_W, DAV2_H);
    return ctx;
}

float nv3d_dav2_infer_rgba(nv3d_dav2 *ctx, const uint8_t *rgba_518x294_gl, float *out_depth_518x294_gl) {
    if (!ctx || !rgba_518x294_gl || !out_depth_518x294_gl) return -1.0f;
    double t0 = mono_ms();

    if (cudaMemcpyAsync(ctx->d_rgba, rgba_518x294_gl, (size_t)DAV2_N * 4,
                        cudaMemcpyHostToDevice, ctx->stream) != cudaSuccess) {
        return -2.0f;
    }

    int threads = 256;
    int blocks = (DAV2_N + threads - 1) / threads;
    k_rgba_gl_to_nchw<<<blocks, threads, 0, ctx->stream>>>(ctx->d_rgba, ctx->d_in_nchw);

    typedef bool (*p_enq)(void *, cudaStream_t);
    void *ctx_i = trt_impl(ctx->trt_ctx);
    p_enq fn_enq = (p_enq)trt_vtable(ctx_i)[0x128 / 8];
    if (!fn_enq(ctx_i, ctx->stream)) return -3.0f;

    const int init_mm[2] = { 0x7F800000, (int)0xFF800000 };
    cudaMemcpyAsync(ctx->d_mm, init_mm, sizeof init_mm, cudaMemcpyHostToDevice, ctx->stream);
    k_depth_minmax<<<64, 256, 0, ctx->stream>>>(ctx->d_out_raw, ctx->d_mm);
    k_depth_norm_to_gl<<<blocks, threads, 0, ctx->stream>>>(
        ctx->d_out_raw, ctx->d_mm, ctx->d_out_gl,
        ctx->has_ema ? ctx->ema_lo : 0.0f,
        ctx->has_ema ? ctx->ema_hi : 0.0f);

    cudaMemcpyAsync(ctx->h_mm, ctx->d_mm, sizeof ctx->h_mm, cudaMemcpyDeviceToHost, ctx->stream);
    if (cudaMemcpyAsync(out_depth_518x294_gl, ctx->d_out_gl, (size_t)DAV2_N * sizeof(float),
                        cudaMemcpyDeviceToHost, ctx->stream) != cudaSuccess) {
        return -4.0f;
    }
    if (cudaStreamSynchronize(ctx->stream) != cudaSuccess) return -5.0f;

    /* Update temporal range EMA to suppress global depth pumping across frames */
    auto oi2f = [](int i) -> float {
        int u = (i >= 0) ? i : (i ^ 0x7FFFFFFF);
        float f;
        memcpy(&f, &u, sizeof f);
        return f;
    };
    float lo = oi2f(ctx->h_mm[0]);
    float hi = oi2f(ctx->h_mm[1]);
    if (isfinite(lo) && isfinite(hi) && hi > lo + 1e-4f) {
        if (!ctx->has_ema) {
            ctx->ema_lo = lo;
            ctx->ema_hi = hi;
            ctx->has_ema = 1;
        } else {
            ctx->ema_lo += 0.15f * (lo - ctx->ema_lo);
            ctx->ema_hi += 0.15f * (hi - ctx->ema_hi);
        }
    }
    return (float)(mono_ms() - t0);
}

int nv3d_dav2_width(const nv3d_dav2 *ctx)  { (void)ctx; return DAV2_W; }
int nv3d_dav2_height(const nv3d_dav2 *ctx) { (void)ctx; return DAV2_H; }

void nv3d_dav2_close(nv3d_dav2 *ctx) {
    if (!ctx) return;
    if (ctx->stream) cudaStreamSynchronize(ctx->stream);
    if (ctx->d_mm) cudaFree(ctx->d_mm);
    if (ctx->d_out_gl) cudaFree(ctx->d_out_gl);
    if (ctx->d_out_raw) cudaFree(ctx->d_out_raw);
    if (ctx->d_in_nchw) cudaFree(ctx->d_in_nchw);
    if (ctx->d_rgba) cudaFree(ctx->d_rgba);
    if (ctx->stream) cudaStreamDestroy(ctx->stream);
    if (ctx->trt_ctx) trt_destroy(ctx->trt_ctx);
    if (ctx->trt_engine) trt_destroy(ctx->trt_engine);
    if (ctx->trt_runtime) trt_destroy(ctx->trt_runtime);
    if (ctx->trt_dl) dlclose(ctx->trt_dl);
    free(ctx);
}

} /* extern "C" */
