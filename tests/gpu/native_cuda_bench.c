/*
 * native_cuda_bench.c - Native Linux CUDA Driver API baseline benchmark.
 *
 * Dynamically loads libcuda.so.1 via dlopen() so it builds with zero CUDA
 * Toolkit headers or link-time SDK dependencies:
 *   gcc -O2 tests/gpu/native_cuda_bench.c -ldl -lm -o native_cuda_bench
 */

#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef int CUresult;
typedef int CUdevice;
typedef uint64_t CUdeviceptr;
typedef struct CUctx_st *CUcontext;
typedef struct CUmod_st *CUmodule;
typedef struct CUfunc_st *CUfunction;
typedef struct CUstream_st *CUstream;
typedef struct CUevent_st *CUevent;

#define CUDA_SUCCESS 0
#define CU_EVENT_DEFAULT 0
#define CU_STREAM_DEFAULT 0

typedef struct {
    void *lib;
    CUresult (*cuInit)(unsigned int flags);
    CUresult (*cuDriverGetVersion)(int *driverVersion);
    CUresult (*cuDeviceGetCount)(int *count);
    CUresult (*cuDeviceGet)(CUdevice *device, int ordinal);
    CUresult (*cuDeviceGetName)(char *name, int len, CUdevice dev);
    CUresult (*cuDeviceComputeCapability)(int *major, int *minor, CUdevice dev);
    CUresult (*cuDeviceTotalMem)(size_t *bytes, CUdevice dev);
    CUresult (*cuCtxCreate)(CUcontext *pctx, unsigned int flags, CUdevice dev);
    CUresult (*cuCtxDestroy)(CUcontext ctx);
    CUresult (*cuCtxSynchronize)(void);
    CUresult (*cuStreamCreate)(CUstream *phStream, unsigned int flags);
    CUresult (*cuStreamDestroy)(CUstream hStream);
    CUresult (*cuStreamSynchronize)(CUstream hStream);
    CUresult (*cuEventCreate)(CUevent *phEvent, unsigned int flags);
    CUresult (*cuEventDestroy)(CUevent hEvent);
    CUresult (*cuEventRecord)(CUevent hEvent, CUstream hStream);
    CUresult (*cuEventSynchronize)(CUevent hEvent);
    CUresult (*cuEventElapsedTime)(float *pMilliseconds, CUevent hStart, CUevent hEnd);
    CUresult (*cuMemAlloc)(CUdeviceptr *dptr, size_t bytesize);
    CUresult (*cuMemFree)(CUdeviceptr dptr);
    CUresult (*cuMemAllocHost)(void **pp, size_t bytesize);
    CUresult (*cuMemFreeHost)(void *p);
    CUresult (*cuMemsetD32)(CUdeviceptr dstDevice, unsigned int ui, size_t N);
    CUresult (*cuMemcpyHtoDAsync)(CUdeviceptr dstDevice, const void *srcHost,
                                  size_t ByteCount, CUstream hStream);
    CUresult (*cuMemcpyDtoHAsync)(void *dstHost, CUdeviceptr srcDevice,
                                  size_t ByteCount, CUstream hStream);
    CUresult (*cuModuleLoadData)(CUmodule *module, const void *image);
    CUresult (*cuModuleUnload)(CUmodule hmod);
    CUresult (*cuModuleGetFunction)(CUfunction *hfunc, CUmodule hmod, const char *name);
    CUresult (*cuLaunchKernel)(CUfunction f,
                               unsigned int gridDimX, unsigned int gridDimY, unsigned int gridDimZ,
                               unsigned int blockDimX, unsigned int blockDimY, unsigned int blockDimZ,
                               unsigned int sharedMemBytes, CUstream hStream,
                               void **kernelParams, void **extra);
    CUresult (*cuGetErrorName)(CUresult error, const char **pStr);
    CUresult (*cuGetErrorString)(CUresult error, const char **pStr);
} CudaApi;

typedef struct {
    int json;
    int device_idx;
    uint32_t points;
    uint32_t frames;
    uint32_t grid_dim;
    size_t transfer_mb;
    int transfer_runs;
    int launch_iters;
} BenchConfig;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void *load_sym_fallback(void *lib, const char *primary, const char *fallback) {
    void *sym = dlsym(lib, primary);
    if (!sym && fallback) {
        sym = dlsym(lib, fallback);
    }
    return sym;
}

static int load_cuda_api(CudaApi *api) {
    memset(api, 0, sizeof(*api));
    api->lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!api->lib) {
        api->lib = dlopen("libcuda.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (!api->lib) {
        fprintf(stderr, "error: failed to dlopen libcuda.so.1: %s\n", dlerror());
        return -1;
    }

#define LOAD_REQ(field, primary, fallback)                                      \
    do {                                                                        \
        void *s_ = load_sym_fallback(api->lib, primary, fallback);              \
        if (!s_) {                                                              \
            fprintf(stderr, "error: missing CUDA symbol %s\n", primary);        \
            return -1;                                                          \
        }                                                                       \
        memcpy(&api->field, &s_, sizeof(s_));                                   \
    } while (0)

    LOAD_REQ(cuInit, "cuInit", NULL);
    LOAD_REQ(cuDriverGetVersion, "cuDriverGetVersion", NULL);
    LOAD_REQ(cuDeviceGetCount, "cuDeviceGetCount", NULL);
    LOAD_REQ(cuDeviceGet, "cuDeviceGet", NULL);
    LOAD_REQ(cuDeviceGetName, "cuDeviceGetName", NULL);
    LOAD_REQ(cuDeviceComputeCapability, "cuDeviceComputeCapability", NULL);
    LOAD_REQ(cuDeviceTotalMem, "cuDeviceTotalMem_v2", "cuDeviceTotalMem");
    LOAD_REQ(cuCtxCreate, "cuCtxCreate_v2", "cuCtxCreate");
    LOAD_REQ(cuCtxDestroy, "cuCtxDestroy_v2", "cuCtxDestroy");
    LOAD_REQ(cuCtxSynchronize, "cuCtxSynchronize", NULL);
    LOAD_REQ(cuStreamCreate, "cuStreamCreate", NULL);
    LOAD_REQ(cuStreamDestroy, "cuStreamDestroy_v2", "cuStreamDestroy");
    LOAD_REQ(cuStreamSynchronize, "cuStreamSynchronize", NULL);
    LOAD_REQ(cuEventCreate, "cuEventCreate", NULL);
    LOAD_REQ(cuEventDestroy, "cuEventDestroy_v2", "cuEventDestroy");
    LOAD_REQ(cuEventRecord, "cuEventRecord", NULL);
    LOAD_REQ(cuEventSynchronize, "cuEventSynchronize", NULL);
    LOAD_REQ(cuEventElapsedTime, "cuEventElapsedTime", NULL);
    LOAD_REQ(cuMemAlloc, "cuMemAlloc_v2", "cuMemAlloc");
    LOAD_REQ(cuMemFree, "cuMemFree_v2", "cuMemFree");
    LOAD_REQ(cuMemAllocHost, "cuMemAllocHost_v2", "cuMemAllocHost");
    LOAD_REQ(cuMemFreeHost, "cuMemFreeHost", NULL);
    LOAD_REQ(cuMemsetD32, "cuMemsetD32_v2", "cuMemsetD32");
    LOAD_REQ(cuMemcpyHtoDAsync, "cuMemcpyHtoDAsync_v2", "cuMemcpyHtoDAsync");
    LOAD_REQ(cuMemcpyDtoHAsync, "cuMemcpyDtoHAsync_v2", "cuMemcpyDtoHAsync");
    LOAD_REQ(cuModuleLoadData, "cuModuleLoadData", NULL);
    LOAD_REQ(cuModuleUnload, "cuModuleUnload", NULL);
    LOAD_REQ(cuModuleGetFunction, "cuModuleGetFunction", NULL);
    LOAD_REQ(cuLaunchKernel, "cuLaunchKernel", NULL);
#undef LOAD_REQ

    void *err_name = dlsym(api->lib, "cuGetErrorName");
    void *err_str = dlsym(api->lib, "cuGetErrorString");
    if (err_name) memcpy(&api->cuGetErrorName, &err_name, sizeof(err_name));
    if (err_str) memcpy(&api->cuGetErrorString, &err_str, sizeof(err_str));
    return 0;
}

static void die_cuda(const CudaApi *api, CUresult res, const char *what) {
    const char *name = "CUDA_ERROR";
    const char *desc = "";
    if (api->cuGetErrorName) api->cuGetErrorName(res, &name);
    if (api->cuGetErrorString) api->cuGetErrorString(res, &desc);
    fprintf(stderr, "error: %s failed (%d: %s - %s)\n", what, res,
            name ? name : "unknown", desc ? desc : "");
    exit(1);
}

#define CUDA_CHECK(api, call)                                                   \
    do {                                                                        \
        CUresult rc_ = (call);                                                  \
        if (rc_ != CUDA_SUCCESS) {                                              \
            die_cuda((api), rc_, #call);                                        \
        }                                                                       \
    } while (0)

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static double median_double(double *vals, int n) {
    qsort(vals, (size_t)n, sizeof(double), cmp_double);
    if (n % 2 == 1) {
        return vals[n / 2];
    }
    return 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}

/*
 * PTX assembly kernels compiled at runtime by the NVIDIA driver JIT.
 * Targets sm_75 PTX ISA 7.0 for broad forward-compatibility through Blackwell (sm_120).
 */
static const char *kBenchPtx =
    ".version 7.0\n"
    ".target sm_75\n"
    ".address_size 64\n"
    "\n"
    ".visible .entry empty_kernel()\n"
    "{\n"
    "    ret;\n"
    "}\n"
    "\n"
    ".visible .entry tsdf_fusion_kernel(\n"
    "    .param .u64 param_points,\n"
    "    .param .u64 param_tsdf,\n"
    "    .param .u64 param_weight,\n"
    "    .param .u32 param_num_points,\n"
    "    .param .u32 param_grid_dim,\n"
    "    .param .u32 param_frame_idx,\n"
    "    .param .f32 param_trunc\n"
    ")\n"
    "{\n"
    "    .reg .pred %p<4>;\n"
    "    .reg .b32  %r<16>;\n"
    "    .reg .f32  %f<20>;\n"
    "    .reg .b64  %rd<12>;\n"
    "\n"
    "    mov.u32 %r0, %ctaid.x;\n"
    "    mov.u32 %r1, %ntid.x;\n"
    "    mov.u32 %r2, %tid.x;\n"
    "    mad.lo.u32 %r3, %r0, %r1, %r2;\n"
    "\n"
    "    ld.param.u32 %r4, [param_num_points];\n"
    "    setp.ge.u32 %p0, %r3, %r4;\n"
    "    @%p0 bra DONE;\n"
    "\n"
    "    ld.param.u64 %rd0, [param_points];\n"
    "    ld.param.u64 %rd1, [param_tsdf];\n"
    "    ld.param.u64 %rd2, [param_weight];\n"
    "    ld.param.u32 %r5, [param_grid_dim];\n"
    "    ld.param.u32 %r6, [param_frame_idx];\n"
    "    ld.param.f32 %f0, [param_trunc];\n"
    "\n"
    "    mul.wide.u32 %rd3, %r3, 16;\n"
    "    add.u64 %rd4, %rd0, %rd3;\n"
    "    ld.global.v4.f32 {%f1, %f2, %f3, %f4}, [%rd4];\n"
    "\n"
    "    cvt.rn.f32.u32 %f5, %r6;\n"
    "    mul.f32 %f6, %f5, 0f3B23D70A;\n" /* 0.0025f per frame pose drift */
    "    add.f32 %f1, %f1, %f6;\n"
    "    sub.f32 %f2, %f2, %f6;\n"
    "\n"
    "    cvt.rn.f32.u32 %f7, %r5;\n"
    "    mul.f32 %f8, %f1, %f7;\n"
    "    mul.f32 %f9, %f2, %f7;\n"
    "    mul.f32 %f10, %f3, %f7;\n"
    "    cvt.rzi.s32.f32 %r7, %f8;\n"
    "    cvt.rzi.s32.f32 %r8, %f9;\n"
    "    cvt.rzi.s32.f32 %r9, %f10;\n"
    "\n"
    "    sub.s32 %r10, %r5, 1;\n"
    "    max.s32 %r7, %r7, 0;\n"
    "    min.s32 %r7, %r7, %r10;\n"
    "    max.s32 %r8, %r8, 0;\n"
    "    min.s32 %r8, %r8, %r10;\n"
    "    max.s32 %r9, %r9, 0;\n"
    "    min.s32 %r9, %r9, %r10;\n"
    "\n"
    "    /* 5-step truncation band update along Z: k in [-2, +2] */\n"
    "    mov.s32 %r11, -2;\n"
    "LOOP_K:\n"
    "    add.s32 %r12, %r9, %r11;\n"
    "    max.s32 %r12, %r12, 0;\n"
    "    min.s32 %r12, %r12, %r10;\n"
    "\n"
    "    mad.lo.s32 %r13, %r12, %r5, %r8;\n"
    "    mad.lo.s32 %r13, %r13, %r5, %r7;\n"
    "    mul.wide.s32 %rd5, %r13, 4;\n"
    "    add.u64 %rd6, %rd1, %rd5;\n"
    "    add.u64 %rd7, %rd2, %rd5;\n"
    "\n"
    "    ld.global.f32 %f11, [%rd6];\n" /* old_tsdf */
    "    ld.global.f32 %f12, [%rd7];\n" /* old_w */
    "\n"
    "    cvt.rn.f32.s32 %f13, %r11;\n"
    "    mul.f32 %f14, %f13, 0f3E800000;\n" /* k * 0.25f */
    "    mul.f32 %f14, %f14, %f0;\n"       /* sdf = clamp(k*0.25*trunc) */
    "\n"
    "    add.f32 %f15, %f12, %f4;\n"       /* new_w_sum = old_w + pw */
    "    add.f32 %f16, %f15, 0f358637BD;\n" /* + 1e-6f */
    "    mul.f32 %f17, %f11, %f12;\n"
    "    fma.rn.f32 %f17, %f14, %f4, %f17;\n"
    "    div.rn.f32 %f18, %f17, %f16;\n"
    "    min.f32 %f19, %f15, 0f42800000;\n" /* clamp weight <= 64.0f */
    "\n"
    "    st.global.f32 [%rd6], %f18;\n"
    "    st.global.f32 [%rd7], %f19;\n"
    "\n"
    "    add.s32 %r11, %r11, 1;\n"
    "    setp.le.s32 %p1, %r11, 2;\n"
    "    @%p1 bra LOOP_K;\n"
    "\n"
    "DONE:\n"
    "    ret;\n"
    "}\n";

static double bench_memcpy(const CudaApi *api, CUstream stream,
                           CUevent ev_start, CUevent ev_stop,
                           CUdeviceptr d_buf, void *h_buf, size_t bytes,
                           int h2d, int runs, double *out_median_ms) {
    double *samples = (double *)calloc((size_t)runs, sizeof(double));
    if (!samples) {
        fprintf(stderr, "error: out of memory allocating timing array\n");
        exit(1);
    }

    for (int i = 0; i < 2; i++) {
        if (h2d) {
            CUDA_CHECK(api, api->cuMemcpyHtoDAsync(d_buf, h_buf, bytes, stream));
        } else {
            CUDA_CHECK(api, api->cuMemcpyDtoHAsync(h_buf, d_buf, bytes, stream));
        }
    }
    CUDA_CHECK(api, api->cuStreamSynchronize(stream));

    for (int i = 0; i < runs; i++) {
        float elapsed_ms = 0.0f;
        CUDA_CHECK(api, api->cuEventRecord(ev_start, stream));
        if (h2d) {
            CUDA_CHECK(api, api->cuMemcpyHtoDAsync(d_buf, h_buf, bytes, stream));
        } else {
            CUDA_CHECK(api, api->cuMemcpyDtoHAsync(h_buf, d_buf, bytes, stream));
        }
        CUDA_CHECK(api, api->cuEventRecord(ev_stop, stream));
        CUDA_CHECK(api, api->cuEventSynchronize(ev_stop));
        CUDA_CHECK(api, api->cuEventElapsedTime(&elapsed_ms, ev_start, ev_stop));
        samples[i] = (double)elapsed_ms;
    }

    double med_ms = median_double(samples, runs);
    free(samples);
    if (out_median_ms) *out_median_ms = med_ms;
    if (med_ms <= 0.0) return 0.0;
    return ((double)bytes / 1e9) / (med_ms / 1000.0);
}

static void print_json_escaped(const char *s) {
    putchar('"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            printf("\\%c", c);
        } else if (c < 0x20) {
            printf("\\u%04x", c);
        } else {
            putchar(c);
        }
    }
    putchar('"');
}

static void parse_args(int argc, char **argv, BenchConfig *cfg) {
    cfg->json = 0;
    cfg->device_idx = 0;
    cfg->points = 2000000u;
    cfg->frames = 60u;
    cfg->grid_dim = 256u;
    cfg->transfer_mb = 64u;
    cfg->transfer_runs = 10;
    cfg->launch_iters = 1000;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            cfg->json = 1;
        } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            cfg->device_idx = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--points") == 0 && i + 1 < argc) {
            cfg->points = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            cfg->frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--grid-dim") == 0 && i + 1 < argc) {
            cfg->grid_dim = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--transfer-mb") == 0 && i + 1 < argc) {
            cfg->transfer_mb = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--transfer-runs") == 0 && i + 1 < argc) {
            cfg->transfer_runs = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--launch-iters") == 0 && i + 1 < argc) {
            cfg->launch_iters = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [--json] [--device N] [--points 2000000] [--frames 60] "
                   "[--grid-dim 256] [--transfer-mb 64] [--transfer-runs 10] [--launch-iters 1000]\n",
                   argv[0]);
            exit(0);
        } else {
            fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            exit(2);
        }
    }
}

int main(int argc, char **argv) {
    BenchConfig cfg;
    parse_args(argc, argv, &cfg);

    CudaApi api;
    if (load_cuda_api(&api) != 0) {
        return 1;
    }

    double t0 = now_ms();
    CUDA_CHECK(&api, api.cuInit(0));
    int count = 0;
    CUDA_CHECK(&api, api.cuDeviceGetCount(&count));
    if (count <= 0 || cfg.device_idx < 0 || cfg.device_idx >= count) {
        fprintf(stderr, "error: invalid CUDA device index %d (count=%d)\n", cfg.device_idx, count);
        return 1;
    }

    CUdevice dev = 0;
    CUDA_CHECK(&api, api.cuDeviceGet(&dev, cfg.device_idx));
    CUcontext ctx = NULL;
    CUDA_CHECK(&api, api.cuCtxCreate(&ctx, 0, dev));
    double t1 = now_ms();
    double cuda_init_cold_ms = t1 - t0;

    /* Measure warm context creation separately without disturbing primary context. */
    CUcontext warm_ctx = NULL;
    double tw0 = now_ms();
    CUDA_CHECK(&api, api.cuCtxCreate(&warm_ctx, 0, dev));
    double tw1 = now_ms();
    double cuda_init_warm_ms = tw1 - tw0;
    CUDA_CHECK(&api, api.cuCtxDestroy(warm_ctx));

    char dev_name[256] = {0};
    int cc_major = 0, cc_minor = 0, driver_ver = 0;
    size_t vram_bytes = 0;
    CUDA_CHECK(&api, api.cuDeviceGetName(dev_name, (int)sizeof(dev_name), dev));
    CUDA_CHECK(&api, api.cuDeviceComputeCapability(&cc_major, &cc_minor, dev));
    CUDA_CHECK(&api, api.cuDriverGetVersion(&driver_ver));
    CUDA_CHECK(&api, api.cuDeviceTotalMem(&vram_bytes, dev));

    CUstream stream = NULL;
    CUevent ev_start = NULL, ev_stop = NULL;
    CUDA_CHECK(&api, api.cuStreamCreate(&stream, CU_STREAM_DEFAULT));
    CUDA_CHECK(&api, api.cuEventCreate(&ev_start, CU_EVENT_DEFAULT));
    CUDA_CHECK(&api, api.cuEventCreate(&ev_stop, CU_EVENT_DEFAULT));

    /* 1. Pinned H2D and D2H bandwidth */
    size_t xfer_bytes = cfg.transfer_mb * 1024u * 1024u;
    void *h_buf = NULL;
    CUdeviceptr d_buf = 0;
    CUDA_CHECK(&api, api.cuMemAllocHost(&h_buf, xfer_bytes));
    CUDA_CHECK(&api, api.cuMemAlloc(&d_buf, xfer_bytes));
    memset(h_buf, 0xA5, xfer_bytes);
    CUDA_CHECK(&api, api.cuMemsetD32(d_buf, 0x5A5A5A5Au, xfer_bytes / 4));
    CUDA_CHECK(&api, api.cuCtxSynchronize());

    double h2d_median_ms = 0.0;
    double d2h_median_ms = 0.0;
    double h2d_gbps = bench_memcpy(&api, stream, ev_start, ev_stop, d_buf, h_buf,
                                   xfer_bytes, 1, cfg.transfer_runs, &h2d_median_ms);
    double d2h_gbps = bench_memcpy(&api, stream, ev_start, ev_stop, d_buf, h_buf,
                                   xfer_bytes, 0, cfg.transfer_runs, &d2h_median_ms);

    CUDA_CHECK(&api, api.cuMemFree(d_buf));
    CUDA_CHECK(&api, api.cuMemFreeHost(h_buf));

    /* 2. Load PTX module */
    CUmodule mod = NULL;
    CUfunction fn_empty = NULL, fn_tsdf = NULL;
    CUDA_CHECK(&api, api.cuModuleLoadData(&mod, kBenchPtx));
    CUDA_CHECK(&api, api.cuModuleGetFunction(&fn_empty, mod, "empty_kernel"));
    CUDA_CHECK(&api, api.cuModuleGetFunction(&fn_tsdf, mod, "tsdf_fusion_kernel"));

    /* 3. Kernel launch latency (1000 empty PTX launches amortized) */
    for (int i = 0; i < 50; i++) {
        CUDA_CHECK(&api, api.cuLaunchKernel(fn_empty, 1, 1, 1, 1, 1, 1, 0, stream, NULL, NULL));
    }
    CUDA_CHECK(&api, api.cuStreamSynchronize(stream));

    float launch_gpu_ms = 0.0f;
    double lw0 = now_ms();
    CUDA_CHECK(&api, api.cuEventRecord(ev_start, stream));
    for (int i = 0; i < cfg.launch_iters; i++) {
        CUDA_CHECK(&api, api.cuLaunchKernel(fn_empty, 1, 1, 1, 1, 1, 1, 0, stream, NULL, NULL));
    }
    CUDA_CHECK(&api, api.cuEventRecord(ev_stop, stream));
    CUDA_CHECK(&api, api.cuEventSynchronize(ev_stop));
    double lw1 = now_ms();
    CUDA_CHECK(&api, api.cuEventElapsedTime(&launch_gpu_ms, ev_start, ev_stop));
    double kernel_launch_us = ((double)launch_gpu_ms * 1000.0) / (double)cfg.launch_iters;
    double kernel_launch_wall_us = ((lw1 - lw0) * 1000.0) / (double)cfg.launch_iters;

    /* 4. Synthetic TSDF voxel fusion benchmark */
    size_t num_voxels = (size_t)cfg.grid_dim * (size_t)cfg.grid_dim * (size_t)cfg.grid_dim;
    size_t points_bytes = (size_t)cfg.points * 4u * sizeof(float);
    size_t vol_bytes = num_voxels * sizeof(float);

    float *h_points = (float *)malloc(points_bytes);
    if (!h_points) {
        fprintf(stderr, "error: out of memory allocating %zu bytes for points\n", points_bytes);
        return 1;
    }
    for (uint32_t i = 0; i < cfg.points; i++) {
        uint32_t h = i * 2654435761u;
        h_points[i * 4 + 0] = (float)(h & 0xFFu) / 256.0f;
        h_points[i * 4 + 1] = (float)((h >> 8) & 0xFFu) / 256.0f;
        h_points[i * 4 + 2] = (float)((h >> 16) & 0xFFu) / 256.0f;
        h_points[i * 4 + 3] = 1.0f;
    }

    CUdeviceptr d_points = 0, d_tsdf = 0, d_weight = 0;
    CUDA_CHECK(&api, api.cuMemAlloc(&d_points, points_bytes));
    CUDA_CHECK(&api, api.cuMemAlloc(&d_tsdf, vol_bytes));
    CUDA_CHECK(&api, api.cuMemAlloc(&d_weight, vol_bytes));
    CUDA_CHECK(&api, api.cuMemcpyHtoDAsync(d_points, h_points, points_bytes, stream));
    CUDA_CHECK(&api, api.cuMemsetD32(d_tsdf, 0u, num_voxels));
    CUDA_CHECK(&api, api.cuMemsetD32(d_weight, 0u, num_voxels));
    CUDA_CHECK(&api, api.cuStreamSynchronize(stream));
    free(h_points);

    uint32_t threads = 256u;
    uint32_t blocks = (cfg.points + threads - 1u) / threads;
    float trunc_dist = 0.04f;
    uint32_t frame_idx = 0;
    void *params[] = {
        &d_points,
        &d_tsdf,
        &d_weight,
        &cfg.points,
        &cfg.grid_dim,
        &frame_idx,
        &trunc_dist
    };

    /* Warmup 3 frames, then reset volume before timed run */
    for (uint32_t f = 0; f < 3; f++) {
        frame_idx = f;
        CUDA_CHECK(&api, api.cuLaunchKernel(fn_tsdf, blocks, 1, 1, threads, 1, 1,
                                            0, stream, params, NULL));
    }
    CUDA_CHECK(&api, api.cuMemsetD32(d_tsdf, 0u, num_voxels));
    CUDA_CHECK(&api, api.cuMemsetD32(d_weight, 0u, num_voxels));
    CUDA_CHECK(&api, api.cuStreamSynchronize(stream));

    float tsdf_gpu_ms = 0.0f;
    double tw_tsdf0 = now_ms();
    CUDA_CHECK(&api, api.cuEventRecord(ev_start, stream));
    for (uint32_t f = 0; f < cfg.frames; f++) {
        frame_idx = f;
        CUDA_CHECK(&api, api.cuLaunchKernel(fn_tsdf, blocks, 1, 1, threads, 1, 1,
                                            0, stream, params, NULL));
    }
    CUDA_CHECK(&api, api.cuEventRecord(ev_stop, stream));
    CUDA_CHECK(&api, api.cuEventSynchronize(ev_stop));
    double tw_tsdf1 = now_ms();
    CUDA_CHECK(&api, api.cuEventElapsedTime(&tsdf_gpu_ms, ev_start, ev_stop));
    double tsdf_wall_ms = tw_tsdf1 - tw_tsdf0;
    double tsdf_per_frame_ms = (cfg.frames > 0) ? ((double)tsdf_gpu_ms / (double)cfg.frames) : 0.0;

    CUDA_CHECK(&api, api.cuMemFree(d_points));
    CUDA_CHECK(&api, api.cuMemFree(d_tsdf));
    CUDA_CHECK(&api, api.cuMemFree(d_weight));
    CUDA_CHECK(&api, api.cuModuleUnload(mod));
    CUDA_CHECK(&api, api.cuEventDestroy(ev_start));
    CUDA_CHECK(&api, api.cuEventDestroy(ev_stop));
    CUDA_CHECK(&api, api.cuStreamDestroy(stream));
    CUDA_CHECK(&api, api.cuCtxDestroy(ctx));
    dlclose(api.lib);

    if (cfg.json) {
        printf("{\n");
        printf("  \"backend\": \"native_cuda_driver\",\n");
        printf("  \"device_index\": %d,\n", cfg.device_idx);
        printf("  \"device_name\": ");
        print_json_escaped(dev_name);
        printf(",\n");
        printf("  \"compute_capability\": \"%d.%d\",\n", cc_major, cc_minor);
        printf("  \"driver_version\": %d,\n", driver_ver);
        printf("  \"vram_bytes\": %zu,\n", vram_bytes);
        printf("  \"cuda_init_ms\": %.3f,\n", cuda_init_cold_ms);
        printf("  \"cuda_init_cold_ms\": %.3f,\n", cuda_init_cold_ms);
        printf("  \"cuda_init_warm_ms\": %.3f,\n", cuda_init_warm_ms);
        printf("  \"h2d_pinned_gbps\": %.3f,\n", h2d_gbps);
        printf("  \"h2d_pinned_median_ms\": %.3f,\n", h2d_median_ms);
        printf("  \"d2h_pinned_gbps\": %.3f,\n", d2h_gbps);
        printf("  \"d2h_pinned_median_ms\": %.3f,\n", d2h_median_ms);
        printf("  \"transfer_bytes\": %zu,\n", xfer_bytes);
        printf("  \"transfer_runs\": %d,\n", cfg.transfer_runs);
        printf("  \"kernel_launch_us\": %.3f,\n", kernel_launch_us);
        printf("  \"kernel_launch_wall_us\": %.3f,\n", kernel_launch_wall_us);
        printf("  \"launch_iters\": %d,\n", cfg.launch_iters);
        printf("  \"tsdf_fusion_ms\": %.3f,\n", (double)tsdf_gpu_ms);
        printf("  \"tsdf_fusion_wall_ms\": %.3f,\n", tsdf_wall_ms);
        printf("  \"tsdf_fusion_per_frame_ms\": %.3f,\n", tsdf_per_frame_ms);
        printf("  \"tsdf_points\": %u,\n", cfg.points);
        printf("  \"tsdf_frames\": %u,\n", cfg.frames);
        printf("  \"tsdf_grid_dim\": %u\n", cfg.grid_dim);
        printf("}\n");
    } else {
        printf("Device %d: %s (sm_%d%d, driver %d, %.2f GiB VRAM)\n",
               cfg.device_idx, dev_name, cc_major, cc_minor, driver_ver,
               (double)vram_bytes / (1024.0 * 1024.0 * 1024.0));
        printf("  cuda_init_ms (cold)   : %.3f ms (warm: %.3f ms)\n",
               cuda_init_cold_ms, cuda_init_warm_ms);
        printf("  h2d_pinned_gbps       : %.3f GB/s (median %.3f ms for %zu MiB)\n",
               h2d_gbps, h2d_median_ms, cfg.transfer_mb);
        printf("  d2h_pinned_gbps       : %.3f GB/s (median %.3f ms for %zu MiB)\n",
               d2h_gbps, d2h_median_ms, cfg.transfer_mb);
        printf("  kernel_launch_us      : %.3f us GPU / %.3f us wall (%d iters)\n",
               kernel_launch_us, kernel_launch_wall_us, cfg.launch_iters);
        printf("  tsdf_fusion_ms        : %.3f ms total (%.3f ms/frame, %u pts x %u frames, %u^3 grid)\n",
               (double)tsdf_gpu_ms, tsdf_per_frame_ms, cfg.points, cfg.frames, cfg.grid_dim);
    }

    return 0;
}
