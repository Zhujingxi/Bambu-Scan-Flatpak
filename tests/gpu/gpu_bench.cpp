// GPU Benchmark Suite for Bambu Scan under Wine (CUDA 12, TensorRT 10.8, CUDA-GL interop)
// Supports --json for machine-readable comparison against native_cuda_bench.
// Built with zero libwinpthread-1.dll runtime dependencies.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

template <typename T>
struct RawBuf {
    T* data = nullptr;
    size_t count = 0;

    RawBuf() = default;
    explicit RawBuf(size_t n) { resize(n); }
    // No non-trivial destructor: avoids __gxx_personality_seh0 / eh_alloc -> libwinpthread-1.dll.

    RawBuf(const RawBuf&) = delete;
    RawBuf& operator=(const RawBuf&) = delete;

    void reset() {
        std::free(data);
        data = nullptr;
        count = 0;
    }

    bool resize(size_t n) {
        reset();
        if (n == 0) return true;
        data = static_cast<T*>(std::calloc(n, sizeof(T)));
        if (!data) return false;
        count = n;
        return true;
    }

    size_t size() const { return count; }
    T& operator[](size_t i) { return data[i]; }
    const T& operator[](size_t i) const { return data[i]; }
};

static double g_qpcFreqHz = 0.0;

static double now_ms() {
    if (g_qpcFreqHz <= 0.0) {
        LARGE_INTEGER f = {};
        QueryPerformanceFrequency(&f);
        g_qpcFreqHz = static_cast<double>(f.QuadPart);
    }
    LARGE_INTEGER c = {};
    QueryPerformanceCounter(&c);
    return (static_cast<double>(c.QuadPart) * 1000.0) / g_qpcFreqHz;
}

static int cmp_double(const void* a, const void* b) {
    const double da = *static_cast<const double*>(a);
    const double db = *static_cast<const double*>(b);
    return (da < db) ? -1 : (da > db) ? 1 : 0;
}

static double median_val(double* vals, size_t n) {
    if (!vals || n == 0) return 0.0;
    std::qsort(vals, n, sizeof(double), cmp_double);
    if (n % 2 == 1) return vals[n / 2];
    return 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}

static void get_exe_dir(char* out, size_t outSz) {
    if (!out || outSz < 2) return;
    DWORD n = GetModuleFileNameA(nullptr, out, static_cast<DWORD>(outSz));
    if (n == 0 || n >= outSz) {
        std::snprintf(out, outSz, ".");
        return;
    }
    for (size_t i = n; i > 0; --i) {
        if (out[i - 1] == '\\' || out[i - 1] == '/') {
            out[i - 1] = '\0';
            return;
        }
    }
    std::snprintf(out, outSz, ".");
}

static HMODULE load_dll_local_or_sys(const char* name) {
    char exeDir[MAX_PATH] = {};
    char localPath[MAX_PATH * 2] = {};
    get_exe_dir(exeDir, sizeof(exeDir));
    std::snprintf(localPath, sizeof(localPath), "%s\\%s", exeDir, name);
    HMODULE h = LoadLibraryA(localPath);
    if (!h) h = LoadLibraryA(name);
    return h;
}

template <typename Fn>
static bool load_proc(HMODULE mod, const char* name, Fn& out) {
    FARPROC p = GetProcAddress(mod, name);
    if (!p) {
        std::fprintf(stderr, "error: missing export %s (err=%lu)\n", name, GetLastError());
        return false;
    }
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(p));
    return true;
}

static bool read_file_bytes(const char* path, RawBuf<uint8_t>& out) {
    if (!path || !path[0]) return false;
    FILE* fp = std::fopen(path, "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0) {
        std::fclose(fp);
        return false;
    }
    if (!out.resize(static_cast<size_t>(sz))) {
        std::fclose(fp);
        return false;
    }
    size_t rd = std::fread(out.data, 1, out.count, fp);
    std::fclose(fp);
    if (rd != out.count) {
        out.reset();
        return false;
    }
    return true;
}

// ============================================================================
// PTX Kernels (aligned identically with tests/gpu/native_cuda_bench.c)
// ============================================================================
static const char* kBenchPtx =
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
    "    mul.f32 %f6, %f5, 0f3B23D70A;\n"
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
    "    ld.global.f32 %f11, [%rd6];\n"
    "    ld.global.f32 %f12, [%rd7];\n"
    "\n"
    "    cvt.rn.f32.s32 %f13, %r11;\n"
    "    mul.f32 %f14, %f13, 0f3E800000;\n"
    "    mul.f32 %f14, %f14, %f0;\n"
    "\n"
    "    add.f32 %f15, %f12, %f4;\n"
    "    add.f32 %f16, %f15, 0f358637BD;\n"
    "    mul.f32 %f17, %f11, %f12;\n"
    "    fma.rn.f32 %f17, %f14, %f4, %f17;\n"
    "    div.rn.f32 %f18, %f17, %f16;\n"
    "    min.f32 %f19, %f15, 0f42800000;\n"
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

// ============================================================================
// TensorRT 10 ABI helpers
// ============================================================================
struct TrtDims { int32_t nbDims; int32_t _pad; int64_t d[8]; };
struct TrtWeights { int32_t type; int32_t _pad; const void* values; int64_t count; };
struct TrtLogger { void** vtable; };

static void trt_log_cb(TrtLogger*, int32_t severity, const char* msg) {
    if (severity <= 1) {
        std::fprintf(stderr, "[TRT %s] %s\n", severity == 0 ? "FATAL" : "ERROR", msg ? msg : "");
    }
}
static void trt_dtor_cb(TrtLogger*, uint32_t) {}
static void* g_trtLoggerVt[2] = {
    reinterpret_cast<void*>(&trt_log_cb),
    reinterpret_cast<void*>(&trt_dtor_cb),
};

static inline void* trt_impl(void* iface) {
    return *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(iface) + 8);
}
static inline void* trt_layer_subimpl(void* layerIface) {
    return *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(layerIface) + 16);
}
static inline void** trt_vt(void* obj) {
    return *reinterpret_cast<void***>(obj);
}
static inline void trt_destroy(void* iface) {
    if (!iface) return;
    reinterpret_cast<void (*)(void*, unsigned int)>(trt_vt(iface)[0])(iface, 1);
}

struct BenchConfig {
    bool json = false;
    int device_idx = 0;
    uint32_t points = 2000000u;
    uint32_t frames = 60u;
    uint32_t grid_dim = 256u;
    size_t transfer_mb = 64u;
    int transfer_runs = 10;
    int launch_iters = 1000;
    int trt_runs = 30;
    int trt_warmup = 5;
    int gl_runs = 50;
    int gl_warmup = 10;
    const char* model_path = nullptr;
};

static void parse_args(int argc, char** argv, BenchConfig& cfg) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0) cfg.json = true;
        else if (std::strcmp(argv[i], "--device") == 0 && i + 1 < argc) cfg.device_idx = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--points") == 0 && i + 1 < argc) cfg.points = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) cfg.frames = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--grid-dim") == 0 && i + 1 < argc) cfg.grid_dim = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--transfer-mb") == 0 && i + 1 < argc) cfg.transfer_mb = static_cast<size_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--transfer-runs") == 0 && i + 1 < argc) cfg.transfer_runs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--launch-iters") == 0 && i + 1 < argc) cfg.launch_iters = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--trt-runs") == 0 && i + 1 < argc) cfg.trt_runs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--gl-runs") == 0 && i + 1 < argc) cfg.gl_runs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--model") == 0 && i + 1 < argc) cfg.model_path = argv[++i];
        else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            std::printf("Usage: %s [--json] [--device N] [--points 2000000] [--frames 60] "
                        "[--grid-dim 256] [--transfer-mb 64] [--transfer-runs 10] "
                        "[--launch-iters 1000] [--trt-runs 30] [--gl-runs 50] [--model PATH]\n", argv[0]);
            std::exit(0);
        } else {
            std::fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            std::exit(2);
        }
    }
}

static void print_json_escaped(const char* s) {
    std::putchar('"');
    for (; *s; ++s) {
        unsigned char c = static_cast<unsigned char>(*s);
        if (c == '"' || c == '\\') std::printf("\\%c", c);
        else if (c < 0x20) std::printf("\\u%04x", c);
        else std::putchar(c);
    }
    std::putchar('"');
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    BenchConfig cfg;
    parse_args(argc, argv, cfg);

    HMODULE cuMod = LoadLibraryA("nvcuda.dll");
    HMODULE rtMod = load_dll_local_or_sys("cudart64_12.dll");
    if (!cuMod || !rtMod) {
        std::fprintf(stderr, "error: failed to load nvcuda.dll or cudart64_12.dll\n");
        return 1;
    }

    int (*cuInit)(unsigned int) = nullptr;
    int (*cuDriverGetVersion)(int*) = nullptr;
    int (*cuDeviceGet)(int*, int) = nullptr;
    int (*cuDeviceGetName)(char*, int, int) = nullptr;
    int (*cuDeviceGetAttribute)(int*, int, int) = nullptr;
    int (*cuDeviceTotalMem_v2)(size_t*, int) = nullptr;
    int (*cuModuleLoadData)(void**, const void*) = nullptr;
    int (*cuModuleUnload)(void*) = nullptr;
    int (*cuModuleGetFunction)(void**, void*, const char*) = nullptr;
    int (*cuLaunchKernel)(void*, unsigned int, unsigned int, unsigned int,
                          unsigned int, unsigned int, unsigned int,
                          unsigned int, void*, void**, void**) = nullptr;

    int (*cudaSetDevice)(int) = nullptr;
    int (*cudaFree)(void*) = nullptr;
    int (*cudaMalloc)(void**, size_t) = nullptr;
    int (*cudaHostAlloc)(void**, size_t, unsigned int) = nullptr;
    int (*cudaFreeHost)(void*) = nullptr;
    int (*cudaMemset)(void*, int, size_t) = nullptr;
    int (*cudaMemcpyAsync)(void*, const void*, size_t, int, void*) = nullptr;
    int (*cudaStreamCreate)(void**) = nullptr;
    int (*cudaStreamDestroy)(void*) = nullptr;
    int (*cudaStreamSynchronize)(void*) = nullptr;
    int (*cudaEventCreate)(void**) = nullptr;
    int (*cudaEventDestroy)(void*) = nullptr;
    int (*cudaEventRecord)(void*, void*) = nullptr;
    int (*cudaEventSynchronize)(void*) = nullptr;
    int (*cudaEventElapsedTime)(float*, void*, void*) = nullptr;
    int (*cudaGraphicsGLRegisterImage)(void**, unsigned int, unsigned int, unsigned int) = nullptr;
    int (*cudaGraphicsUnregisterResource)(void*) = nullptr;
    int (*cudaGraphicsMapResources)(int, void**, void*) = nullptr;
    int (*cudaGraphicsUnmapResources)(int, void**, void*) = nullptr;
    int (*cudaGraphicsSubResourceGetMappedArray)(void**, void*, unsigned int, unsigned int) = nullptr;

    bool ok = true;
    ok &= load_proc(cuMod, "cuInit", cuInit);
    ok &= load_proc(cuMod, "cuDriverGetVersion", cuDriverGetVersion);
    ok &= load_proc(cuMod, "cuDeviceGet", cuDeviceGet);
    ok &= load_proc(cuMod, "cuDeviceGetName", cuDeviceGetName);
    ok &= load_proc(cuMod, "cuDeviceGetAttribute", cuDeviceGetAttribute);
    ok &= load_proc(cuMod, "cuDeviceTotalMem_v2", cuDeviceTotalMem_v2);
    ok &= load_proc(cuMod, "cuModuleLoadData", cuModuleLoadData);
    ok &= load_proc(cuMod, "cuModuleUnload", cuModuleUnload);
    ok &= load_proc(cuMod, "cuModuleGetFunction", cuModuleGetFunction);
    ok &= load_proc(cuMod, "cuLaunchKernel", cuLaunchKernel);

    ok &= load_proc(rtMod, "cudaSetDevice", cudaSetDevice);
    ok &= load_proc(rtMod, "cudaFree", cudaFree);
    ok &= load_proc(rtMod, "cudaMalloc", cudaMalloc);
    ok &= load_proc(rtMod, "cudaHostAlloc", cudaHostAlloc);
    ok &= load_proc(rtMod, "cudaFreeHost", cudaFreeHost);
    ok &= load_proc(rtMod, "cudaMemset", cudaMemset);
    ok &= load_proc(rtMod, "cudaMemcpyAsync", cudaMemcpyAsync);
    ok &= load_proc(rtMod, "cudaStreamCreate", cudaStreamCreate);
    ok &= load_proc(rtMod, "cudaStreamDestroy", cudaStreamDestroy);
    ok &= load_proc(rtMod, "cudaStreamSynchronize", cudaStreamSynchronize);
    ok &= load_proc(rtMod, "cudaEventCreate", cudaEventCreate);
    ok &= load_proc(rtMod, "cudaEventDestroy", cudaEventDestroy);
    ok &= load_proc(rtMod, "cudaEventRecord", cudaEventRecord);
    ok &= load_proc(rtMod, "cudaEventSynchronize", cudaEventSynchronize);
    ok &= load_proc(rtMod, "cudaEventElapsedTime", cudaEventElapsedTime);
    ok &= load_proc(rtMod, "cudaGraphicsGLRegisterImage", cudaGraphicsGLRegisterImage);
    ok &= load_proc(rtMod, "cudaGraphicsUnregisterResource", cudaGraphicsUnregisterResource);
    ok &= load_proc(rtMod, "cudaGraphicsMapResources", cudaGraphicsMapResources);
    ok &= load_proc(rtMod, "cudaGraphicsUnmapResources", cudaGraphicsUnmapResources);
    ok &= load_proc(rtMod, "cudaGraphicsSubResourceGetMappedArray", cudaGraphicsSubResourceGetMappedArray);
    if (!ok) return 1;

    // 1. CUDA Runtime Init
    double tInit0 = now_ms();
    if (cuInit(0) != 0 || cudaSetDevice(cfg.device_idx) != 0 || cudaFree(nullptr) != 0) {
        std::fprintf(stderr, "error: CUDA init failed\n");
        return 1;
    }
    double cudart_init_ms = now_ms() - tInit0;

    int cuDev = 0, drvVer = 0, smMaj = 0, smMin = 0;
    size_t vramBytes = 0;
    char devName[256] = {};
    cuDeviceGet(&cuDev, cfg.device_idx);
    cuDeviceGetName(devName, sizeof(devName), cuDev);
    cuDeviceGetAttribute(&smMaj, 75, cuDev);
    cuDeviceGetAttribute(&smMin, 76, cuDev);
    cuDriverGetVersion(&drvVer);
    cuDeviceTotalMem_v2(&vramBytes, cuDev);

    void *stream = nullptr, *evStart = nullptr, *evStop = nullptr;
    cudaStreamCreate(&stream);
    cudaEventCreate(&evStart);
    cudaEventCreate(&evStop);

    // 2. 64 MB Pinned H2D & D2H bandwidth (median over transfer_runs)
    size_t xferBytes = cfg.transfer_mb * 1024ull * 1024ull;
    void* hPinned = nullptr;
    void* dXfer = nullptr;
    if (cudaHostAlloc(&hPinned, xferBytes, 0) != 0 || cudaMalloc(&dXfer, xferBytes) != 0) {
        std::fprintf(stderr, "error: failed to allocate %zu MiB transfer buffers\n", cfg.transfer_mb);
        return 1;
    }
    std::memset(hPinned, 0xA5, xferBytes);
    cudaMemset(dXfer, 0x5A, xferBytes);
    cudaStreamSynchronize(stream);

    auto run_xfer = [&](bool h2d, double& outMedMs) -> double {
        int dir = h2d ? 1 : 2;
        for (int i = 0; i < 2; ++i) {
            cudaMemcpyAsync(h2d ? dXfer : hPinned, h2d ? hPinned : dXfer, xferBytes, dir, stream);
        }
        cudaStreamSynchronize(stream);

        size_t runs = (cfg.transfer_runs > 0) ? static_cast<size_t>(cfg.transfer_runs) : 1u;
        RawBuf<double> samples(runs);
        for (size_t i = 0; i < runs; ++i) {
            double t0 = now_ms();
            cudaMemcpyAsync(h2d ? dXfer : hPinned, h2d ? hPinned : dXfer, xferBytes, dir, stream);
            cudaStreamSynchronize(stream);
            samples[i] = now_ms() - t0;
        }
        outMedMs = median_val(samples.data, runs);
        samples.reset();
        return (outMedMs > 0.0) ? ((static_cast<double>(xferBytes) / 1e9) / (outMedMs / 1000.0)) : 0.0;
    };

    double h2d_median_ms = 0.0, d2h_median_ms = 0.0;
    double h2d_pinned_gbps = run_xfer(true, h2d_median_ms);
    double d2h_pinned_gbps = run_xfer(false, d2h_median_ms);
    cudaFree(dXfer);
    cudaFreeHost(hPinned);

    // 3. PTX module load + Empty kernel launch latency (1000 launches)
    void *cuModPtx = nullptr, *fnEmpty = nullptr, *fnTsdf = nullptr;
    if (cuModuleLoadData(&cuModPtx, kBenchPtx) != 0 ||
        cuModuleGetFunction(&fnEmpty, cuModPtx, "empty_kernel") != 0 ||
        cuModuleGetFunction(&fnTsdf, cuModPtx, "tsdf_fusion_kernel") != 0) {
        std::fprintf(stderr, "error: failed to load PTX module\n");
        return 1;
    }

    for (int i = 0; i < 50; ++i) cuLaunchKernel(fnEmpty, 1, 1, 1, 1, 1, 1, 0, stream, nullptr, nullptr);
    cudaStreamSynchronize(stream);

    float launchGpuMs = 0.0f;
    double lw0 = now_ms();
    cudaEventRecord(evStart, stream);
    for (int i = 0; i < cfg.launch_iters; ++i) {
        cuLaunchKernel(fnEmpty, 1, 1, 1, 1, 1, 1, 0, stream, nullptr, nullptr);
    }
    cudaEventRecord(evStop, stream);
    cudaEventSynchronize(evStop);
    double lw1 = now_ms();
    cudaEventElapsedTime(&launchGpuMs, evStart, evStop);
    double kernel_launch_us = (static_cast<double>(launchGpuMs) * 1000.0) / static_cast<double>(cfg.launch_iters);
    double kernel_launch_wall_us = ((lw1 - lw0) * 1000.0) / static_cast<double>(cfg.launch_iters);

    // 4. Synthetic TSDF voxel fusion (2M points x 60 frames on 256^3 grid)
    size_t numVoxels = static_cast<size_t>(cfg.grid_dim) * cfg.grid_dim * cfg.grid_dim;
    size_t ptsBytes = static_cast<size_t>(cfg.points) * 4ull * sizeof(float);
    size_t volBytes = numVoxels * sizeof(float);

    RawBuf<float> hPts(static_cast<size_t>(cfg.points) * 4ull);
    for (uint32_t i = 0; i < cfg.points; ++i) {
        uint32_t h = i * 2654435761u;
        hPts[i * 4 + 0] = static_cast<float>(h & 0xFFu) / 256.0f;
        hPts[i * 4 + 1] = static_cast<float>((h >> 8) & 0xFFu) / 256.0f;
        hPts[i * 4 + 2] = static_cast<float>((h >> 16) & 0xFFu) / 256.0f;
        hPts[i * 4 + 3] = 1.0f;
    }

    void *dPts = nullptr, *dTsdf = nullptr, *dWeight = nullptr;
    if (cudaMalloc(&dPts, ptsBytes) != 0 ||
        cudaMalloc(&dTsdf, volBytes) != 0 ||
        cudaMalloc(&dWeight, volBytes) != 0) {
        std::fprintf(stderr, "error: failed to allocate TSDF buffers\n");
        return 1;
    }
    cudaMemcpyAsync(dPts, hPts.data, ptsBytes, 1, stream);
    cudaMemset(dTsdf, 0, volBytes);
    cudaMemset(dWeight, 0, volBytes);
    cudaStreamSynchronize(stream);
    hPts.reset();

    uint64_t pPts = reinterpret_cast<uintptr_t>(dPts);
    uint64_t pTsdf = reinterpret_cast<uintptr_t>(dTsdf);
    uint64_t pWeight = reinterpret_cast<uintptr_t>(dWeight);
    uint32_t threads = 256u;
    uint32_t blocks = (cfg.points + threads - 1u) / threads;
    float truncDist = 0.04f;
    uint32_t frameIdx = 0;
    void* tsdfParams[] = {&pPts, &pTsdf, &pWeight, &cfg.points, &cfg.grid_dim, &frameIdx, &truncDist};

    for (uint32_t f = 0; f < 3; ++f) {
        frameIdx = f;
        cuLaunchKernel(fnTsdf, blocks, 1, 1, threads, 1, 1, 0, stream, tsdfParams, nullptr);
    }
    cudaMemset(dTsdf, 0, volBytes);
    cudaMemset(dWeight, 0, volBytes);
    cudaStreamSynchronize(stream);

    float tsdfGpuMs = 0.0f;
    double tsdfWall0 = now_ms();
    cudaEventRecord(evStart, stream);
    for (uint32_t f = 0; f < cfg.frames; ++f) {
        frameIdx = f;
        cuLaunchKernel(fnTsdf, blocks, 1, 1, threads, 1, 1, 0, stream, tsdfParams, nullptr);
    }
    cudaEventRecord(evStop, stream);
    cudaEventSynchronize(evStop);
    double tsdf_fusion_wall_ms = now_ms() - tsdfWall0;
    cudaEventElapsedTime(&tsdfGpuMs, evStart, evStop);
    double tsdf_fusion_ms = static_cast<double>(tsdfGpuMs);
    double tsdf_fusion_per_frame_ms = (cfg.frames > 0) ? (tsdf_fusion_ms / cfg.frames) : 0.0;

    cudaFree(dPts);
    cudaFree(dTsdf);
    cudaFree(dWeight);
    cuModuleUnload(cuModPtx);

    // 5. TensorRT 10 Super-Resolution / Restoration inference latency (enqueueV3)
    bool trtAvailable = false;
    double trt_sr_ms = 0.0;
    char trtDesc[128] = "unavailable";
    HMODULE nvMod = load_dll_local_or_sys("nvinfer_10.dll");
    if (nvMod) {
        int (*getVer)() = nullptr;
        void* (*createBuilder)(void*, int) = nullptr;
        void* (*createRuntime)(void*, int) = nullptr;
        load_proc(nvMod, "getInferLibVersion", getVer);
        load_proc(nvMod, "createInferBuilder_INTERNAL", createBuilder);
        load_proc(nvMod, "createInferRuntime_INTERNAL", createRuntime);
        if (getVer && createRuntime) {
            int ver = getVer();
            TrtLogger logger{g_trtLoggerVt};
            void* runtime = createRuntime(&logger, ver);
            void* rtImpl = runtime ? trt_impl(runtime) : nullptr;
            void* engine = nullptr;
            size_t inElems = 1ull * 3 * 256 * 256;
            size_t outElems = 1ull * 3 * 256 * 256;

            char exeDir[MAX_PATH] = {};
            get_exe_dir(exeDir, sizeof(exeDir));
            char modelPaths[7][MAX_PATH * 2] = {};
            int numModels = 0;
            if (cfg.model_path && cfg.model_path[0]) {
                std::snprintf(modelPaths[numModels++], sizeof(modelPaths[0]), "%s", cfg.model_path);
            }
            std::snprintf(modelPaths[numModels++], sizeof(modelPaths[0]), "models\\G2\\image_HQ.model");
            std::snprintf(modelPaths[numModels++], sizeof(modelPaths[0]), "G2\\image_HQ.model");
            std::snprintf(modelPaths[numModels++], sizeof(modelPaths[0]), "%s\\models\\G2\\image_HQ.model", exeDir);
            std::snprintf(modelPaths[numModels++], sizeof(modelPaths[0]), "%s\\G2\\image_HQ.model", exeDir);
            const char* userProf = std::getenv("USERPROFILE");
            if (userProf) {
                std::snprintf(modelPaths[numModels++], sizeof(modelPaths[0]),
                              "%s\\AppData\\Local\\bambuscan\\app\\Bambu Scan\\models\\G2\\image_HQ.model", userProf);
            }
            const char* homeEnv = std::getenv("HOME");
            if (homeEnv) {
                std::snprintf(modelPaths[numModels++], sizeof(modelPaths[0]),
                              "Z:%s/.var/app/io.github.zhujingxi.BambuScan/data/bambuscan/app/Bambu Scan/models/G2/image_HQ.model",
                              homeEnv);
            }

            if (rtImpl) {
                for (int i = 0; i < numModels; ++i) {
                    RawBuf<uint8_t> buf;
                    if (!read_file_bytes(modelPaths[i], buf) || buf.size() <= 32) {
                        buf.reset();
                        continue;
                    }
                    engine = reinterpret_cast<void* (*)(void*, const void*, size_t)>(trt_vt(rtImpl)[3])(
                        rtImpl, buf.data, buf.size());
                    buf.reset();
                    if (engine) {
                        std::snprintf(trtDesc, sizeof(trtDesc), "G2/image_HQ.model (1x3x256x256)");
                        break;
                    }
                }
            }

            // Fallback: build 256x256->512x512 SR engine if nvinfer_builder_resource_10.dll is available
            if (!engine && rtImpl && createBuilder) {
                void* builder = createBuilder(&logger, ver);
                if (builder) {
                    void* bImpl = trt_impl(builder);
                    void** bVt = trt_vt(bImpl);
                    void* config = reinterpret_cast<void* (*)(void*)>(bVt[6])(bImpl);
                    void* network = reinterpret_cast<void* (*)(void*, uint32_t)>(bVt[7])(bImpl, 0);
                    if (config && network) {
                        void* cfgImpl = trt_impl(config);
                        if (reinterpret_cast<bool (*)(void*)>(bVt[1])(bImpl)) {
                            reinterpret_cast<void (*)(void*, int32_t)>(trt_vt(cfgImpl)[10])(cfgImpl, 0);
                        }
                        reinterpret_cast<void (*)(void*, int32_t, size_t)>(trt_vt(cfgImpl)[42])(cfgImpl, 0, 64ull * 1024 * 1024);

                        void* netImpl = trt_impl(network);
                        void** netVt = trt_vt(netImpl);
                        TrtDims inDims{4, 0, {1, 3, 256, 256}};
                        void* inT = reinterpret_cast<void* (*)(void*, const char*, int32_t, const TrtDims*)>(netVt[1])(netImpl, "input", 0, &inDims);
                        void* rsz = reinterpret_cast<void* (*)(void*, void*)>(netVt[40])(netImpl, inT);
                        void* rszSub = trt_layer_subimpl(rsz);
                        const float scales[4] = {1.0f, 1.0f, 2.0f, 2.0f};
                        reinterpret_cast<void (*)(void*, int32_t)>(trt_vt(rszSub)[5])(rszSub, 0);
                        reinterpret_cast<void (*)(void*, const float*, int32_t)>(trt_vt(rszSub)[3])(rszSub, scales, 4);
                        void* rszBase = trt_impl(rsz);
                        void* rszT = reinterpret_cast<void* (*)(void*, int32_t)>(trt_vt(rszBase)[7])(rszBase, 0);

                        float kv[27];
                        for (int k = 0; k < 27; ++k) kv[k] = 0.1f;
                        float bv[3] = {0.1f, 0.1f, 0.1f};
                        TrtDims ks{2, 0, {3, 3}}, pd{2, 0, {1, 1}};
                        TrtWeights kw{0, 0, kv, 27}, bw{0, 0, bv, 3};
                        void* conv = reinterpret_cast<void* (*)(void*, void*, int64_t, const TrtDims*, const TrtWeights*, const TrtWeights*)>(netVt[36])(netImpl, rszT, 3, &ks, &kw, &bw);
                        void* convSub = trt_layer_subimpl(conv);
                        reinterpret_cast<void (*)(void*, const TrtDims*)>(trt_vt(convSub)[19])(convSub, &pd);
                        void* convBase = trt_impl(conv);
                        void* convT = reinterpret_cast<void* (*)(void*, int32_t)>(trt_vt(convBase)[7])(convBase, 0);
                        void* act = reinterpret_cast<void* (*)(void*, void*, int32_t)>(netVt[3])(netImpl, convT, 0);
                        void* actBase = trt_impl(act);
                        void* outT = reinterpret_cast<void* (*)(void*, int32_t)>(trt_vt(actBase)[7])(actBase, 0);
                        void* outTImpl = trt_impl(outT);
                        reinterpret_cast<void (*)(void*, const char*)>(trt_vt(outTImpl)[1])(outTImpl, "output");
                        reinterpret_cast<void (*)(void*, void*)>(netVt[2])(netImpl, outT);

                        void* plan = reinterpret_cast<void* (*)(void*, void*, void*)>(bVt[13])(bImpl, network, config);
                        if (plan) {
                            void* planImpl = trt_impl(plan);
                            const void* pData = reinterpret_cast<void* (*)(void*)>(trt_vt(planImpl)[1])(planImpl);
                            size_t pSize = reinterpret_cast<size_t (*)(void*)>(trt_vt(planImpl)[2])(planImpl);
                            engine = reinterpret_cast<void* (*)(void*, const void*, size_t)>(trt_vt(rtImpl)[3])(rtImpl, pData, pSize);
                            trt_destroy(plan);
                            outElems = 1ull * 3 * 512 * 512;
                            std::snprintf(trtDesc, sizeof(trtDesc), "builder_sr_256_to_512");
                        }
                    }
                    if (network) trt_destroy(network);
                    if (config) trt_destroy(config);
                    trt_destroy(builder);
                }
            }

            if (engine) {
                void* engImpl = trt_impl(engine);
                void** engVt = trt_vt(engImpl);
                int32_t nbIO = reinterpret_cast<int32_t (*)(void*)>(engVt[29])(engImpl);
                const char* inName = nullptr;
                const char* outName = nullptr;
                for (int32_t idx = 0; idx < nbIO; ++idx) {
                    const char* tname = reinterpret_cast<const char* (*)(void*, int32_t)>(engVt[30])(engImpl, idx);
                    int32_t mode = reinterpret_cast<int32_t (*)(void*, const char*)>(engVt[22])(engImpl, tname);
                    if (mode == 1 && !inName) inName = tname;
                    if (mode == 2 && !outName) outName = tname;
                }
                void* ctx = reinterpret_cast<void* (*)(void*, int32_t)>(engVt[4])(engImpl, 0);
                if (ctx && inName && outName) {
                    void* ctxImpl = trt_impl(ctx);
                    void** ctxVt = trt_vt(ctxImpl);
                    TrtDims inShape{4, 0, {1, 3, 256, 256}};
                    TrtDims engInDims = {};
                    reinterpret_cast<void (*)(void*, TrtDims*, const char*)>(engVt[18])(engImpl, &engInDims, inName);
                    for (int d = 0; d < engInDims.nbDims; ++d) {
                        if (engInDims.d[d] < 0) {
                            reinterpret_cast<bool (*)(void*, const char*, const TrtDims*)>(ctxVt[20])(ctxImpl, inName, &inShape);
                            break;
                        }
                    }
                    TrtDims outShape = {};
                    reinterpret_cast<void (*)(void*, TrtDims*, const char*)>(ctxVt[21])(ctxImpl, &outShape, outName);
                    outElems = 1;
                    for (int d = 0; d < outShape.nbDims; ++d) outElems *= static_cast<size_t>(outShape.d[d]);

                    void *dTrtIn = nullptr, *dTrtOut = nullptr;
                    cudaMalloc(&dTrtIn, inElems * sizeof(float));
                    cudaMalloc(&dTrtOut, outElems * sizeof(float));
                    RawBuf<float> hTrtIn(inElems);
                    for (size_t k = 0; k < inElems; ++k) hTrtIn[k] = 0.5f;
                    cudaMemcpyAsync(dTrtIn, hTrtIn.data, inElems * sizeof(float), 1, stream);
                    cudaStreamSynchronize(stream);
                    hTrtIn.reset();

                    bool b1 = reinterpret_cast<bool (*)(void*, const char*, void*)>(ctxVt[23])(ctxImpl, inName, dTrtIn);
                    bool b2 = reinterpret_cast<bool (*)(void*, const char*, void*)>(ctxVt[23])(ctxImpl, outName, dTrtOut);

                    bool inferOk = b1 && b2;
                    for (int i = 0; inferOk && i < cfg.trt_warmup; ++i) {
                        inferOk &= reinterpret_cast<bool (*)(void*, void*)>(ctxVt[36])(ctxImpl, stream);
                        cudaStreamSynchronize(stream);
                    }
                    size_t runs = (cfg.trt_runs > 0) ? static_cast<size_t>(cfg.trt_runs) : 1u;
                    RawBuf<double> trtSamples(runs);
                    for (size_t i = 0; inferOk && i < runs; ++i) {
                        double t0 = now_ms();
                        inferOk &= reinterpret_cast<bool (*)(void*, void*)>(ctxVt[36])(ctxImpl, stream);
                        cudaStreamSynchronize(stream);
                        trtSamples[i] = now_ms() - t0;
                    }
                    if (inferOk) {
                        trt_sr_ms = median_val(trtSamples.data, runs);
                        trtAvailable = true;
                    }
                    trtSamples.reset();

                    cudaFree(dTrtIn);
                    cudaFree(dTrtOut);
                    trt_destroy(ctx);
                }
                trt_destroy(engine);
            }
            if (runtime) trt_destroy(runtime);
        }
    }

    // 6. CUDA-OpenGL Interop map/array/unmap latency (median over 50 runs)
    bool glAvailable = false;
    double gl_cuda_interop_us = 0.0;
    HMODULE glMod = LoadLibraryA("opengl32.dll");
    HMODULE gdiMod = LoadLibraryA("gdi32.dll");
    if (glMod && gdiMod) {
        int (WINAPI* pChoosePixelFormat)(HDC, const PIXELFORMATDESCRIPTOR*) = nullptr;
        BOOL (WINAPI* pSetPixelFormat)(HDC, int, const PIXELFORMATDESCRIPTOR*) = nullptr;
        HGLRC (WINAPI* pwglCreateContext)(HDC) = nullptr;
        BOOL (WINAPI* pwglDeleteContext)(HGLRC) = nullptr;
        BOOL (WINAPI* pwglMakeCurrent)(HDC, HGLRC) = nullptr;
        void (WINAPI* pglGenTextures)(int, unsigned int*) = nullptr;
        void (WINAPI* pglDeleteTextures)(int, const unsigned int*) = nullptr;
        void (WINAPI* pglBindTexture)(unsigned int, unsigned int) = nullptr;
        void (WINAPI* pglTexImage2D)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void*) = nullptr;

        if (load_proc(gdiMod, "ChoosePixelFormat", pChoosePixelFormat) &&
            load_proc(gdiMod, "SetPixelFormat", pSetPixelFormat) &&
            load_proc(glMod, "wglCreateContext", pwglCreateContext) &&
            load_proc(glMod, "wglDeleteContext", pwglDeleteContext) &&
            load_proc(glMod, "wglMakeCurrent", pwglMakeCurrent) &&
            load_proc(glMod, "glGenTextures", pglGenTextures) &&
            load_proc(glMod, "glDeleteTextures", pglDeleteTextures) &&
            load_proc(glMod, "glBindTexture", pglBindTexture) &&
            load_proc(glMod, "glTexImage2D", pglTexImage2D)) {
            WNDCLASSA wc = {};
            wc.lpfnWndProc = DefWindowProcA;
            wc.hInstance = GetModuleHandleA(nullptr);
            wc.lpszClassName = "BambuGpuBenchGL";
            wc.style = CS_OWNDC;
            RegisterClassA(&wc);
            HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "gpu_bench_gl", WS_OVERLAPPEDWINDOW,
                                        0, 0, 256, 256, nullptr, nullptr, wc.hInstance, nullptr);
            if (hwnd) {
                HDC hdc = GetDC(hwnd);
                PIXELFORMATDESCRIPTOR pfd = {};
                pfd.nSize = sizeof(pfd);
                pfd.nVersion = 1;
                pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
                pfd.iPixelType = PFD_TYPE_RGBA;
                pfd.cColorBits = 32;
                pfd.cAlphaBits = 8;
                pfd.iLayerType = PFD_MAIN_PLANE;
                int pf = pChoosePixelFormat(hdc, &pfd);
                HGLRC glCtx = (pf && pSetPixelFormat(hdc, pf, &pfd)) ? pwglCreateContext(hdc) : nullptr;
                if (glCtx && pwglMakeCurrent(hdc, glCtx)) {
                    unsigned int tex = 0;
                    pglGenTextures(1, &tex);
                    pglBindTexture(0x0DE1 /*GL_TEXTURE_2D*/, tex);
                    RawBuf<uint8_t> initPx(256 * 256 * 4);
                    pglTexImage2D(0x0DE1, 0, 0x8058 /*GL_RGBA8*/, 256, 256, 0,
                                  0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, initPx.data);
                    initPx.reset();
                    void* res = nullptr;
                    if (cudaGraphicsGLRegisterImage(&res, tex, 0x0DE1, 0) == 0 && res) {
                        for (int i = 0; i < cfg.gl_warmup; ++i) {
                            void* arr = nullptr;
                            cudaGraphicsMapResources(1, &res, stream);
                            cudaGraphicsSubResourceGetMappedArray(&arr, res, 0, 0);
                            cudaGraphicsUnmapResources(1, &res, stream);
                        }
                        cudaStreamSynchronize(stream);

                        size_t runs = (cfg.gl_runs > 0) ? static_cast<size_t>(cfg.gl_runs) : 1u;
                        RawBuf<double> glSamples(runs);
                        for (size_t i = 0; i < runs; ++i) {
                            void* arr = nullptr;
                            double t0 = now_ms();
                            cudaGraphicsMapResources(1, &res, stream);
                            cudaGraphicsSubResourceGetMappedArray(&arr, res, 0, 0);
                            cudaGraphicsUnmapResources(1, &res, stream);
                            glSamples[i] = (now_ms() - t0) * 1000.0;
                        }
                        gl_cuda_interop_us = median_val(glSamples.data, runs);
                        glSamples.reset();
                        glAvailable = true;
                        cudaGraphicsUnregisterResource(res);
                    }
                    pglDeleteTextures(1, &tex);
                    pwglMakeCurrent(nullptr, nullptr);
                    pwglDeleteContext(glCtx);
                }
                ReleaseDC(hwnd, hdc);
                DestroyWindow(hwnd);
            }
        }
    }

    cudaEventDestroy(evStart);
    cudaEventDestroy(evStop);
    cudaStreamDestroy(stream);

    if (cfg.json) {
        std::printf("{\n");
        std::printf("  \"backend\": \"wine_cudart12_nvinfer10\",\n");
        std::printf("  \"device_index\": %d,\n", cfg.device_idx);
        std::printf("  \"device_name\": ");
        print_json_escaped(devName);
        std::printf(",\n");
        std::printf("  \"compute_capability\": \"%d.%d\",\n", smMaj, smMin);
        std::printf("  \"driver_version\": %d,\n", drvVer);
        std::printf("  \"vram_bytes\": %zu,\n", vramBytes);
        std::printf("  \"cudart_init_ms\": %.3f,\n", cudart_init_ms);
        std::printf("  \"h2d_pinned_gbps\": %.3f,\n", h2d_pinned_gbps);
        std::printf("  \"h2d_pinned_median_ms\": %.3f,\n", h2d_median_ms);
        std::printf("  \"d2h_pinned_gbps\": %.3f,\n", d2h_pinned_gbps);
        std::printf("  \"d2h_pinned_median_ms\": %.3f,\n", d2h_median_ms);
        std::printf("  \"transfer_bytes\": %zu,\n", xferBytes);
        std::printf("  \"transfer_runs\": %d,\n", cfg.transfer_runs);
        std::printf("  \"kernel_launch_us\": %.3f,\n", kernel_launch_us);
        std::printf("  \"kernel_launch_wall_us\": %.3f,\n", kernel_launch_wall_us);
        std::printf("  \"launch_iters\": %d,\n", cfg.launch_iters);
        std::printf("  \"tsdf_fusion_ms\": %.3f,\n", tsdf_fusion_ms);
        std::printf("  \"tsdf_fusion_wall_ms\": %.3f,\n", tsdf_fusion_wall_ms);
        std::printf("  \"tsdf_fusion_per_frame_ms\": %.3f,\n", tsdf_fusion_per_frame_ms);
        std::printf("  \"tsdf_points\": %u,\n", cfg.points);
        std::printf("  \"tsdf_frames\": %u,\n", cfg.frames);
        std::printf("  \"tsdf_grid_dim\": %u,\n", cfg.grid_dim);
        if (trtAvailable) {
            std::printf("  \"trt_sr_ms\": %.3f,\n", trt_sr_ms);
        } else {
            std::printf("  \"trt_sr_ms\": null,\n");
        }
        std::printf("  \"trt_model\": ");
        print_json_escaped(trtDesc);
        std::printf(",\n");
        std::printf("  \"trt_runs\": %d,\n", cfg.trt_runs);
        if (glAvailable) {
            std::printf("  \"gl_cuda_interop_us\": %.3f,\n", gl_cuda_interop_us);
        } else {
            std::printf("  \"gl_cuda_interop_us\": null,\n");
        }
        std::printf("  \"gl_runs\": %d\n", cfg.gl_runs);
        std::printf("}\n");
    } else {
        std::printf("Device %d: %s (sm_%d%d, driver %d, %.2f GiB VRAM)\n",
                    cfg.device_idx, devName, smMaj, smMin, drvVer,
                    static_cast<double>(vramBytes) / (1024.0 * 1024.0 * 1024.0));
        std::printf("  cudart_init_ms       : %.3f ms\n", cudart_init_ms);
        std::printf("  h2d_pinned_gbps      : %.3f GB/s (median %.3f ms for %zu MiB)\n",
                    h2d_pinned_gbps, h2d_median_ms, cfg.transfer_mb);
        std::printf("  d2h_pinned_gbps      : %.3f GB/s (median %.3f ms for %zu MiB)\n",
                    d2h_pinned_gbps, d2h_median_ms, cfg.transfer_mb);
        std::printf("  kernel_launch_us     : %.3f us GPU / %.3f us wall (%d iters)\n",
                    kernel_launch_us, kernel_launch_wall_us, cfg.launch_iters);
        std::printf("  tsdf_fusion_ms       : %.3f ms total (%.3f ms/frame, %u pts x %u frames, %u^3 grid)\n",
                    tsdf_fusion_ms, tsdf_fusion_per_frame_ms, cfg.points, cfg.frames, cfg.grid_dim);
        if (trtAvailable) {
            std::printf("  trt_sr_ms            : %.3f ms/frame (%s, median %d runs)\n",
                        trt_sr_ms, trtDesc, cfg.trt_runs);
        } else {
            std::printf("  trt_sr_ms            : unavailable\n");
        }
        if (glAvailable) {
            std::printf("  gl_cuda_interop_us   : %.3f us/frame (median %d runs)\n",
                        gl_cuda_interop_us, cfg.gl_runs);
        } else {
            std::printf("  gl_cuda_interop_us   : unavailable\n");
        }
    }

    return 0;
}
