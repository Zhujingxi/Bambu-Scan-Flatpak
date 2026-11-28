// GPU & Compute Verification Suite for Bambu Scan under Wine
// Dynamically loads nvcuda.dll, cudart64_12.dll, nvinfer_10.dll, opengl32.dll,
// opencl.dll, vulkan-1.dll, and gpu_info.dll with zero MSVC C++ ABI coupling
// and zero libwinpthread-1.dll runtime dependencies.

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

static bool get_exe_dir(char* out, size_t outSz) {
    if (!out || outSz < 2) return false;
    DWORD n = GetModuleFileNameA(nullptr, out, static_cast<DWORD>(outSz));
    if (n == 0 || n >= outSz) {
        std::snprintf(out, outSz, ".");
        return false;
    }
    for (size_t i = n; i > 0; --i) {
        if (out[i - 1] == '\\' || out[i - 1] == '/') {
            out[i - 1] = '\0';
            return true;
        }
    }
    std::snprintf(out, outSz, ".");
    return true;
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
        std::printf("  [ERROR] Missing export %s (err=%lu)\n", name, GetLastError());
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
// 1. CUDA Driver API (nvcuda.dll)
// ============================================================================
using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUmodule = void*;
using CUfunction = void*;
using CUstream = void*;
using CUdeviceptr = uint64_t;

constexpr CUresult CUDA_SUCCESS = 0;
constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR = 75;
constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR = 76;

// Simple PTX 7.5 vector saxpy/add kernel: out[i] = a[i] * 2.0f + 1.0f
static const char* kVerifyPtx =
    ".version 7.5\n"
    ".target sm_75\n"
    ".address_size 64\n"
    ".visible .entry vec_fma(\n"
    "    .param .u64 ptr_in,\n"
    "    .param .u64 ptr_out,\n"
    "    .param .u32 n\n"
    ")\n"
    "{\n"
    "    .reg .pred %p<2>;\n"
    "    .reg .b32 %r<5>;\n"
    "    .reg .b64 %rd<7>;\n"
    "    .reg .f32 %f<4>;\n"
    "    ld.param.u64 %rd1, [ptr_in];\n"
    "    ld.param.u64 %rd2, [ptr_out];\n"
    "    ld.param.u32 %r1, [n];\n"
    "    mov.u32 %r2, %ctaid.x;\n"
    "    mov.u32 %r3, %ntid.x;\n"
    "    mov.u32 %r4, %tid.x;\n"
    "    mad.lo.s32 %r2, %r2, %r3, %r4;\n"
    "    setp.ge.u32 %p1, %r2, %r1;\n"
    "    @%p1 bra DONE;\n"
    "    mul.wide.u32 %rd3, %r2, 4;\n"
    "    add.s64 %rd4, %rd1, %rd3;\n"
    "    add.s64 %rd5, %rd2, %rd3;\n"
    "    ld.global.f32 %f1, [%rd4];\n"
    "    mov.f32 %f2, 0f40000000;\n"  // 2.0f
    "    mov.f32 %f3, 0f3f800000;\n"  // 1.0f
    "    fma.rn.f32 %f1, %f1, %f2, %f3;\n"
    "    st.global.f32 [%rd5], %f1;\n"
    "DONE:\n"
    "    ret;\n"
    "}\n";

struct CudaDriverProcs {
    HMODULE mod = nullptr;
    CUresult (*cuInit)(unsigned int) = nullptr;
    CUresult (*cuDriverGetVersion)(int*) = nullptr;
    CUresult (*cuDeviceGetCount)(int*) = nullptr;
    CUresult (*cuDeviceGet)(CUdevice*, int) = nullptr;
    CUresult (*cuDeviceGetName)(char*, int, CUdevice) = nullptr;
    CUresult (*cuDeviceGetAttribute)(int*, int, CUdevice) = nullptr;
    CUresult (*cuDeviceTotalMem_v2)(size_t*, CUdevice) = nullptr;
    CUresult (*cuCtxCreate_v2)(CUcontext*, unsigned int, CUdevice) = nullptr;
    CUresult (*cuCtxDestroy_v2)(CUcontext) = nullptr;
    CUresult (*cuModuleLoadData)(CUmodule*, const void*) = nullptr;
    CUresult (*cuModuleUnload)(CUmodule) = nullptr;
    CUresult (*cuModuleGetFunction)(CUfunction*, CUmodule, const char*) = nullptr;
    CUresult (*cuMemAlloc_v2)(CUdeviceptr*, size_t) = nullptr;
    CUresult (*cuMemFree_v2)(CUdeviceptr) = nullptr;
    CUresult (*cuMemcpyHtoD_v2)(CUdeviceptr, const void*, size_t) = nullptr;
    CUresult (*cuMemcpyDtoH_v2)(void*, CUdeviceptr, size_t) = nullptr;
    CUresult (*cuLaunchKernel)(CUfunction, unsigned int, unsigned int, unsigned int,
                               unsigned int, unsigned int, unsigned int,
                               unsigned int, CUstream, void**, void**) = nullptr;
    CUresult (*cuCtxSynchronize)(void) = nullptr;
    CUresult (*cuGetErrorString)(CUresult, const char**) = nullptr;
};

static bool load_cuda_driver(CudaDriverProcs& cu) {
    cu.mod = LoadLibraryA("nvcuda.dll");
    if (!cu.mod) {
        std::printf("  [ERROR] Failed to load nvcuda.dll (err=%lu)\n", GetLastError());
        return false;
    }
    bool ok = true;
    ok &= load_proc(cu.mod, "cuInit", cu.cuInit);
    ok &= load_proc(cu.mod, "cuDriverGetVersion", cu.cuDriverGetVersion);
    ok &= load_proc(cu.mod, "cuDeviceGetCount", cu.cuDeviceGetCount);
    ok &= load_proc(cu.mod, "cuDeviceGet", cu.cuDeviceGet);
    ok &= load_proc(cu.mod, "cuDeviceGetName", cu.cuDeviceGetName);
    ok &= load_proc(cu.mod, "cuDeviceGetAttribute", cu.cuDeviceGetAttribute);
    ok &= load_proc(cu.mod, "cuDeviceTotalMem_v2", cu.cuDeviceTotalMem_v2);
    ok &= load_proc(cu.mod, "cuCtxCreate_v2", cu.cuCtxCreate_v2);
    ok &= load_proc(cu.mod, "cuCtxDestroy_v2", cu.cuCtxDestroy_v2);
    ok &= load_proc(cu.mod, "cuModuleLoadData", cu.cuModuleLoadData);
    ok &= load_proc(cu.mod, "cuModuleUnload", cu.cuModuleUnload);
    ok &= load_proc(cu.mod, "cuModuleGetFunction", cu.cuModuleGetFunction);
    ok &= load_proc(cu.mod, "cuMemAlloc_v2", cu.cuMemAlloc_v2);
    ok &= load_proc(cu.mod, "cuMemFree_v2", cu.cuMemFree_v2);
    ok &= load_proc(cu.mod, "cuMemcpyHtoD_v2", cu.cuMemcpyHtoD_v2);
    ok &= load_proc(cu.mod, "cuMemcpyDtoH_v2", cu.cuMemcpyDtoH_v2);
    ok &= load_proc(cu.mod, "cuLaunchKernel", cu.cuLaunchKernel);
    ok &= load_proc(cu.mod, "cuCtxSynchronize", cu.cuCtxSynchronize);
    ok &= load_proc(cu.mod, "cuGetErrorString", cu.cuGetErrorString);
    return ok;
}

static bool test_cuda_driver(CudaDriverProcs& cu) {
    std::printf("[1/6] CUDA Driver (nvcuda.dll)...\n");
    if (!load_cuda_driver(cu)) {
        std::printf("FAIL: CUDA Driver (nvcuda.dll) load failed\n");
        return false;
    }
    CUresult rc = cu.cuInit(0);
    if (rc != CUDA_SUCCESS) {
        std::printf("FAIL: cuInit returned %d\n", rc);
        return false;
    }
    int drvVer = 0, devCount = 0;
    cu.cuDriverGetVersion(&drvVer);
    cu.cuDeviceGetCount(&devCount);
    if (devCount <= 0) {
        std::printf("FAIL: cuDeviceGetCount = %d\n", devCount);
        return false;
    }
    CUdevice dev = 0;
    cu.cuDeviceGet(&dev, 0);
    char devName[256] = {};
    cu.cuDeviceGetName(devName, sizeof(devName), dev);
    int smMaj = 0, smMin = 0;
    cu.cuDeviceGetAttribute(&smMaj, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, dev);
    cu.cuDeviceGetAttribute(&smMin, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, dev);
    size_t vramBytes = 0;
    cu.cuDeviceTotalMem_v2(&vramBytes, dev);
    std::printf("  Driver=%d.%d, Device=\"%s\", SM=%d.%d, VRAM=%.0f MiB\n",
                drvVer / 1000, (drvVer % 1000) / 10, devName, smMaj, smMin,
                static_cast<double>(vramBytes) / (1024.0 * 1024.0));

    CUcontext ctx = nullptr;
    rc = cu.cuCtxCreate_v2(&ctx, 0, dev);
    if (rc != CUDA_SUCCESS) {
        std::printf("FAIL: cuCtxCreate_v2 returned %d\n", rc);
        return false;
    }

    CUmodule mod = nullptr;
    rc = cu.cuModuleLoadData(&mod, kVerifyPtx);
    if (rc != CUDA_SUCCESS) {
        std::printf("FAIL: cuModuleLoadData(PTX) returned %d\n", rc);
        cu.cuCtxDestroy_v2(ctx);
        return false;
    }
    CUfunction fn = nullptr;
    rc = cu.cuModuleGetFunction(&fn, mod, "vec_fma");
    if (rc != CUDA_SUCCESS) {
        std::printf("FAIL: cuModuleGetFunction returned %d\n", rc);
        cu.cuModuleUnload(mod);
        cu.cuCtxDestroy_v2(ctx);
        return false;
    }

    constexpr uint32_t N = 4096;
    RawBuf<float> hIn(N), hOut(N);
    for (uint32_t i = 0; i < N; ++i) hIn[i] = static_cast<float>(i) * 0.25f;

    CUdeviceptr dIn = 0, dOut = 0;
    cu.cuMemAlloc_v2(&dIn, N * sizeof(float));
    cu.cuMemAlloc_v2(&dOut, N * sizeof(float));
    cu.cuMemcpyHtoD_v2(dIn, hIn.data, N * sizeof(float));

    uint32_t nArg = N;
    void* params[] = {&dIn, &dOut, &nArg};
    rc = cu.cuLaunchKernel(fn, (N + 255) / 256, 1, 1, 256, 1, 1, 0, nullptr, params, nullptr);
    if (rc != CUDA_SUCCESS) {
        std::printf("FAIL: cuLaunchKernel returned %d\n", rc);
        hIn.reset();
        hOut.reset();
        cu.cuMemFree_v2(dIn);
        cu.cuMemFree_v2(dOut);
        cu.cuModuleUnload(mod);
        cu.cuCtxDestroy_v2(ctx);
        return false;
    }
    cu.cuCtxSynchronize();
    cu.cuMemcpyDtoH_v2(hOut.data, dOut, N * sizeof(float));

    double maxErr = 0.0;
    for (uint32_t i = 0; i < N; ++i) {
        double ref = static_cast<double>(hIn[i]) * 2.0 + 1.0;
        double err = std::fabs(static_cast<double>(hOut[i]) - ref);
        if (err > maxErr) maxErr = err;
    }
    hIn.reset();
    hOut.reset();

    cu.cuMemFree_v2(dIn);
    cu.cuMemFree_v2(dOut);
    cu.cuModuleUnload(mod);
    cu.cuCtxDestroy_v2(ctx);

    if (maxErr > 1e-4) {
        std::printf("FAIL: CUDA Driver PTX kernel numerical mismatch (maxErr=%g)\n", maxErr);
        return false;
    }
    std::printf("PASS: CUDA Driver (nvcuda.dll) - %s SM %d.%d PTX JIT verified (maxErr=%g)\n",
                devName, smMaj, smMin, maxErr);
    return true;
}

// ============================================================================
// 2. CUDA 12 Runtime API (cudart64_12.dll)
// ============================================================================
struct CudartProcs {
    HMODULE mod = nullptr;
    int (*cudaGetDeviceCount)(int*) = nullptr;
    int (*cudaSetDevice)(int) = nullptr;
    int (*cudaFree)(void*) = nullptr;
    int (*cudaMalloc)(void**, size_t) = nullptr;
    int (*cudaHostAlloc)(void**, size_t, unsigned int) = nullptr;
    int (*cudaFreeHost)(void*) = nullptr;
    int (*cudaStreamCreate)(void**) = nullptr;
    int (*cudaStreamDestroy)(void*) = nullptr;
    int (*cudaStreamSynchronize)(void*) = nullptr;
    int (*cudaMemcpyAsync)(void*, const void*, size_t, int, void*) = nullptr;
    int (*cudaGetDeviceProperties_v2)(void*, int) = nullptr;
    int (*cudaDeviceGetAttribute)(int*, int, int) = nullptr;
    const char* (*cudaGetErrorString)(int) = nullptr;
    int (*cudaGraphicsGLRegisterImage)(void**, unsigned int, unsigned int, unsigned int) = nullptr;
    int (*cudaGraphicsUnregisterResource)(void*) = nullptr;
    int (*cudaGraphicsMapResources)(int, void**, void*) = nullptr;
    int (*cudaGraphicsUnmapResources)(int, void**, void*) = nullptr;
    int (*cudaGraphicsSubResourceGetMappedArray)(void**, void*, unsigned int, unsigned int) = nullptr;
    int (*cudaMemcpy2DToArrayAsync)(void*, size_t, size_t, const void*, size_t, size_t, size_t, int, void*) = nullptr;
};

static bool load_cudart(CudartProcs& rt) {
    rt.mod = load_dll_local_or_sys("cudart64_12.dll");
    if (!rt.mod) {
        std::printf("  [ERROR] Failed to load cudart64_12.dll (err=%lu)\n", GetLastError());
        return false;
    }
    bool ok = true;
    ok &= load_proc(rt.mod, "cudaGetDeviceCount", rt.cudaGetDeviceCount);
    ok &= load_proc(rt.mod, "cudaSetDevice", rt.cudaSetDevice);
    ok &= load_proc(rt.mod, "cudaFree", rt.cudaFree);
    ok &= load_proc(rt.mod, "cudaMalloc", rt.cudaMalloc);
    ok &= load_proc(rt.mod, "cudaHostAlloc", rt.cudaHostAlloc);
    ok &= load_proc(rt.mod, "cudaFreeHost", rt.cudaFreeHost);
    ok &= load_proc(rt.mod, "cudaStreamCreate", rt.cudaStreamCreate);
    ok &= load_proc(rt.mod, "cudaStreamDestroy", rt.cudaStreamDestroy);
    ok &= load_proc(rt.mod, "cudaStreamSynchronize", rt.cudaStreamSynchronize);
    ok &= load_proc(rt.mod, "cudaMemcpyAsync", rt.cudaMemcpyAsync);
    ok &= load_proc(rt.mod, "cudaGetDeviceProperties_v2", rt.cudaGetDeviceProperties_v2);
    ok &= load_proc(rt.mod, "cudaDeviceGetAttribute", rt.cudaDeviceGetAttribute);
    ok &= load_proc(rt.mod, "cudaGetErrorString", rt.cudaGetErrorString);
    ok &= load_proc(rt.mod, "cudaGraphicsGLRegisterImage", rt.cudaGraphicsGLRegisterImage);
    ok &= load_proc(rt.mod, "cudaGraphicsUnregisterResource", rt.cudaGraphicsUnregisterResource);
    ok &= load_proc(rt.mod, "cudaGraphicsMapResources", rt.cudaGraphicsMapResources);
    ok &= load_proc(rt.mod, "cudaGraphicsUnmapResources", rt.cudaGraphicsUnmapResources);
    ok &= load_proc(rt.mod, "cudaGraphicsSubResourceGetMappedArray", rt.cudaGraphicsSubResourceGetMappedArray);
    ok &= load_proc(rt.mod, "cudaMemcpy2DToArrayAsync", rt.cudaMemcpy2DToArrayAsync);
    return ok;
}

static bool test_cudart(const CudaDriverProcs& cu, CudartProcs& rt) {
    std::printf("[2/6] CUDA 12 Runtime (cudart64_12.dll)...\n");
    if (!load_cudart(rt)) {
        std::printf("FAIL: CUDA 12 Runtime load failed\n");
        return false;
    }
    int count = 0;
    int err = rt.cudaGetDeviceCount(&count);
    if (err != 0 || count <= 0) {
        std::printf("FAIL: cudaGetDeviceCount err=%d (%s) count=%d\n",
                    err, rt.cudaGetErrorString(err), count);
        return false;
    }
    err = rt.cudaSetDevice(0);
    if (err == 0) err = rt.cudaFree(nullptr);
    if (err != 0) {
        std::printf("FAIL: cudaSetDevice/cudaFree err=%d (%s)\n", err, rt.cudaGetErrorString(err));
        return false;
    }

    RawBuf<uint8_t> propBuf(4096);
    err = rt.cudaGetDeviceProperties_v2(propBuf.data, 0);
    if (err != 0) {
        std::printf("FAIL: cudaGetDeviceProperties_v2 err=%d (%s)\n", err, rt.cudaGetErrorString(err));
        propBuf.reset();
        return false;
    }
    const char* propName = reinterpret_cast<const char*>(propBuf.data);
    size_t totalMem = *reinterpret_cast<const size_t*>(propBuf.data + 288);
    int major = 0, minor = 0;
    rt.cudaDeviceGetAttribute(&major, 75, 0);
    rt.cudaDeviceGetAttribute(&minor, 76, 0);
    std::printf("  cudaGetDeviceProperties_v2: \"%s\" SM=%d.%d totalGlobalMem=%.0f MiB\n",
                propName, major, minor, static_cast<double>(totalMem) / (1024.0 * 1024.0));
    propBuf.reset();

    constexpr size_t N = 1u << 16;
    constexpr size_t bytes = N * sizeof(float);
    float* hIn = nullptr;
    float* hOut = nullptr;
    void* dIn = nullptr;
    void* dOut = nullptr;
    void* stream = nullptr;

    if (rt.cudaHostAlloc(reinterpret_cast<void**>(&hIn), bytes, 0) != 0 ||
        rt.cudaHostAlloc(reinterpret_cast<void**>(&hOut), bytes, 0) != 0 ||
        rt.cudaMalloc(&dIn, bytes) != 0 ||
        rt.cudaMalloc(&dOut, bytes) != 0 ||
        rt.cudaStreamCreate(&stream) != 0) {
        std::printf("FAIL: cudart allocation/stream creation failed\n");
        return false;
    }

    for (size_t i = 0; i < N; ++i) {
        hIn[i] = static_cast<float>(i % 97) * 0.5f;
        hOut[i] = -1.0f;
    }

    CUmodule mod = nullptr;
    CUfunction fn = nullptr;
    if (cu.cuModuleLoadData(&mod, kVerifyPtx) != CUDA_SUCCESS ||
        cu.cuModuleGetFunction(&fn, mod, "vec_fma") != CUDA_SUCCESS) {
        std::printf("FAIL: cuModuleLoadData on cudart context failed\n");
        return false;
    }

    // cudaMemcpyHostToDevice = 1, cudaMemcpyDeviceToHost = 2
    rt.cudaMemcpyAsync(dIn, hIn, bytes, 1, stream);
    uint32_t nArg = static_cast<uint32_t>(N);
    uint64_t pIn = reinterpret_cast<uintptr_t>(dIn);
    uint64_t pOut = reinterpret_cast<uintptr_t>(dOut);
    void* params[] = {&pIn, &pOut, &nArg};
    CUresult cuRc = cu.cuLaunchKernel(fn, static_cast<unsigned int>((N + 255) / 256), 1, 1,
                                      256, 1, 1, 0, stream, params, nullptr);
    rt.cudaMemcpyAsync(hOut, dOut, bytes, 2, stream);
    int syncErr = rt.cudaStreamSynchronize(stream);

    double maxErr = 0.0;
    for (size_t i = 0; i < N; ++i) {
        double ref = static_cast<double>(hIn[i]) * 2.0 + 1.0;
        double e = std::fabs(static_cast<double>(hOut[i]) - ref);
        if (e > maxErr) maxErr = e;
    }

    cu.cuModuleUnload(mod);
    rt.cudaStreamDestroy(stream);
    rt.cudaFree(dIn);
    rt.cudaFree(dOut);
    rt.cudaFreeHost(hIn);
    rt.cudaFreeHost(hOut);

    if (cuRc != CUDA_SUCCESS || syncErr != 0 || maxErr > 1e-4) {
        std::printf("FAIL: cudart stream execution failed (cuRc=%d syncErr=%d maxErr=%g)\n",
                    cuRc, syncErr, maxErr);
        return false;
    }
    std::printf("PASS: CUDA 12 Runtime (cudart64_12.dll) - async H2D/kernel/D2H verified (maxErr=%g)\n",
                maxErr);
    return true;
}

// ============================================================================
// 3. TensorRT 10.8 (nvinfer_10.dll) via verified MSVC vtable slots
// ============================================================================
struct TrtDims {
    int32_t nbDims;
    int32_t _pad;
    int64_t d[8];
};
static_assert(sizeof(TrtDims) == 72, "TrtDims must match TensorRT 10.8 Dims layout");

struct TrtWeights {
    int32_t type;  // 0=kFLOAT, 1=kHALF
    int32_t _pad;
    const void* values;
    int64_t count;
};
static_assert(sizeof(TrtWeights) == 24, "TrtWeights must match TensorRT 10.8 Weights layout");

struct TrtLogger {
    void** vtable;
};

static int g_trtWarnErrCount = 0;
static void trt_log_cb(TrtLogger*, int32_t severity, const char* msg) {
    // 0=INTERNAL_ERROR, 1=ERROR, 2=WARNING, 3=INFO, 4=VERBOSE
    if (severity <= 2) {
        ++g_trtWarnErrCount;
        std::printf("  [TRT %s] %s\n", severity == 0 ? "FATAL" : severity == 1 ? "ERROR" : "WARN",
                    msg ? msg : "(null)");
    }
}
static void trt_dtor_cb(TrtLogger*, uint32_t) {}
static void* g_trtLoggerVtable[2] = {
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
    using DtorFn = void (*)(void*, unsigned int);
    reinterpret_cast<DtorFn>(trt_vt(iface)[0])(iface, 1);
}

static TrtDims make_dims4(int64_t n, int64_t c, int64_t h, int64_t w) {
    TrtDims dims = {};
    dims.nbDims = 4;
    dims.d[0] = n;
    dims.d[1] = c;
    dims.d[2] = h;
    dims.d[3] = w;
    return dims;
}

static TrtDims make_dims2(int64_t h, int64_t w) {
    TrtDims dims = {};
    dims.nbDims = 2;
    dims.d[0] = h;
    dims.d[1] = w;
    return dims;
}

static bool test_tensorrt10(const CudartProcs& rt, const char* modelPathArg) {
    std::printf("[3/6] TensorRT 10 (nvinfer_10.dll)...\n");
    HMODULE nv = load_dll_local_or_sys("nvinfer_10.dll");
    if (!nv) {
        std::printf("FAIL: Failed to load nvinfer_10.dll (err=%lu)\n", GetLastError());
        return false;
    }

    int (*getVer)() = nullptr;
    int (*getMaj)() = nullptr;
    int (*getMin)() = nullptr;
    int (*getPat)() = nullptr;
    int (*getBld)() = nullptr;
    void* (*createBuilder)(void*, int) = nullptr;
    void* (*createRuntime)(void*, int) = nullptr;

    bool ok = true;
    ok &= load_proc(nv, "getInferLibVersion", getVer);
    ok &= load_proc(nv, "getInferLibMajorVersion", getMaj);
    ok &= load_proc(nv, "getInferLibMinorVersion", getMin);
    ok &= load_proc(nv, "getInferLibPatchVersion", getPat);
    ok &= load_proc(nv, "getInferLibBuildVersion", getBld);
    ok &= load_proc(nv, "createInferBuilder_INTERNAL", createBuilder);
    ok &= load_proc(nv, "createInferRuntime_INTERNAL", createRuntime);
    if (!ok) {
        std::printf("FAIL: nvinfer_10.dll missing expected exports\n");
        return false;
    }

    int ver = getVer();
    std::printf("  nvinfer_10.dll version=%d (%d.%d.%d.%d)\n",
                ver, getMaj(), getMin(), getPat(), getBld());

    TrtLogger logger{g_trtLoggerVtable};
    void* runtime = createRuntime(&logger, ver);
    if (!runtime) {
        std::printf("FAIL: createInferRuntime_INTERNAL returned nullptr\n");
        return false;
    }
    void* rtImpl = trt_impl(runtime);

    bool builderVerified = false;
    void* builder = createBuilder(&logger, ver);
    if (builder) {
        void* bImpl = trt_impl(builder);
        void** bVt = trt_vt(bImpl);

        using HasFp16Fn = bool (*)(void*);
        using CreateCfgFn = void* (*)(void*);
        using CreateNetFn = void* (*)(void*, uint32_t);
        using BuildSerFn = void* (*)(void*, void*, void*);

        bool hasFp16 = reinterpret_cast<HasFp16Fn>(bVt[1])(bImpl);
        void* config = reinterpret_cast<CreateCfgFn>(bVt[6])(bImpl);
        void* network = reinterpret_cast<CreateNetFn>(bVt[7])(bImpl, 0);
        std::printf("  Builder active, platformHasFastFp16=%s\n", hasFp16 ? "true" : "false");
        if (!config || !network) {
            std::printf("FAIL: createBuilderConfig or createNetworkV2 returned nullptr\n");
            if (network) trt_destroy(network);
            if (config) trt_destroy(config);
            trt_destroy(builder);
            trt_destroy(runtime);
            return false;
        }

        void* cfgImpl = trt_impl(config);
        void** cfgVt = trt_vt(cfgImpl);
        if (hasFp16) {
            reinterpret_cast<void (*)(void*, int32_t)>(cfgVt[10])(cfgImpl, 0);
        }
        reinterpret_cast<void (*)(void*, int32_t, size_t)>(cfgVt[42])(cfgImpl, 0, 64ull * 1024 * 1024);

        void* netImpl = trt_impl(network);
        void** netVt = trt_vt(netImpl);
        using AddInputFn = void* (*)(void*, const char*, int32_t, const TrtDims*);
        using MarkOutFn = void (*)(void*, void*);
        using AddActFn = void* (*)(void*, void*, int32_t);
        using AddConvFn = void* (*)(void*, void*, int64_t, const TrtDims*, const TrtWeights*, const TrtWeights*);
        using AddResizeFn = void* (*)(void*, void*);

        TrtDims inDims = make_dims4(1, 3, 256, 256);
        void* inputTensor = reinterpret_cast<AddInputFn>(netVt[1])(netImpl, "input", 0, &inDims);
        void* resizeLayer = reinterpret_cast<AddResizeFn>(netVt[40])(netImpl, inputTensor);
        void* resizeSub = trt_layer_subimpl(resizeLayer);
        void** resizeExtVt = trt_vt(resizeSub);
        const float scales[4] = {1.0f, 1.0f, 2.0f, 2.0f};
        reinterpret_cast<void (*)(void*, int32_t)>(resizeExtVt[5])(resizeSub, 0);
        reinterpret_cast<void (*)(void*, const float*, int32_t)>(resizeExtVt[3])(resizeSub, scales, 4);
        void* resizeBase = trt_impl(resizeLayer);
        void* resizedTensor = reinterpret_cast<void* (*)(void*, int32_t)>(trt_vt(resizeBase)[7])(resizeBase, 0);

        float kernelVals[3 * 3 * 3 * 3] = {};
        for (int c = 0; c < 3; ++c) kernelVals[((c * 3 + c) * 3 + 1) * 3 + 1] = 2.0f;
        const float biasVals[3] = {0.25f, 0.5f, 0.75f};
        TrtDims kSize = make_dims2(3, 3);
        TrtDims pad = make_dims2(1, 1);
        TrtWeights kW{0, 0, kernelVals, 81};
        TrtWeights bW{0, 0, biasVals, 3};

        void* convLayer = reinterpret_cast<AddConvFn>(netVt[36])(netImpl, resizedTensor, 3, &kSize, &kW, &bW);
        void* convSub = trt_layer_subimpl(convLayer);
        reinterpret_cast<void (*)(void*, const TrtDims*)>(trt_vt(convSub)[19])(convSub, &pad);
        void* convBase = trt_impl(convLayer);
        void* convTensor = reinterpret_cast<void* (*)(void*, int32_t)>(trt_vt(convBase)[7])(convBase, 0);

        void* actLayer = reinterpret_cast<AddActFn>(netVt[3])(netImpl, convTensor, 0);
        void* actBase = trt_impl(actLayer);
        void* outTensor = reinterpret_cast<void* (*)(void*, int32_t)>(trt_vt(actBase)[7])(actBase, 0);
        void* outTensorImpl = trt_impl(outTensor);
        reinterpret_cast<void (*)(void*, const char*)>(trt_vt(outTensorImpl)[1])(outTensorImpl, "output");
        reinterpret_cast<MarkOutFn>(netVt[2])(netImpl, outTensor);

        void* plan = reinterpret_cast<BuildSerFn>(bVt[13])(bImpl, network, config);
        trt_destroy(network);
        trt_destroy(config);
        trt_destroy(builder);
        if (!plan) {
            std::printf("FAIL: buildSerializedNetwork returned nullptr\n");
            trt_destroy(runtime);
            return false;
        }
        void* planImpl = trt_impl(plan);
        const void* planBytes = reinterpret_cast<void* (*)(void*)>(trt_vt(planImpl)[1])(planImpl);
        size_t planSize = reinterpret_cast<size_t (*)(void*)>(trt_vt(planImpl)[2])(planImpl);
        void* engine = reinterpret_cast<void* (*)(void*, const void*, size_t)>(trt_vt(rtImpl)[3])(
            rtImpl, planBytes, planSize);
        trt_destroy(plan);
        if (!engine) {
            std::printf("FAIL: deserializeCudaEngine returned nullptr\n");
            trt_destroy(runtime);
            return false;
        }
        void* engImpl = trt_impl(engine);
        void* ctx = reinterpret_cast<void* (*)(void*, int32_t)>(trt_vt(engImpl)[4])(engImpl, 0);

        constexpr size_t inElems = 1ull * 3 * 256 * 256;
        constexpr size_t outElems = 1ull * 3 * 512 * 512;
        RawBuf<float> hIn(inElems), hOut(outElems);
        for (size_t c = 0; c < 3; ++c)
            for (size_t y = 0; y < 256; ++y)
                for (size_t x = 0; x < 256; ++x)
                    hIn[(c * 256 + y) * 256 + x] = (static_cast<float>((x + y) % 17) - 4.0f) * 0.25f;

        void *dIn = nullptr, *dOut = nullptr, *stream = nullptr;
        rt.cudaMalloc(&dIn, inElems * sizeof(float));
        rt.cudaMalloc(&dOut, outElems * sizeof(float));
        rt.cudaStreamCreate(&stream);
        rt.cudaMemcpyAsync(dIn, hIn.data, inElems * sizeof(float), 1, stream);

        void* ctxImpl = trt_impl(ctx);
        void** ctxVt = trt_vt(ctxImpl);
        bool b1 = reinterpret_cast<bool (*)(void*, const char*, void*)>(ctxVt[23])(ctxImpl, "input", dIn);
        bool b2 = reinterpret_cast<bool (*)(void*, const char*, void*)>(ctxVt[23])(ctxImpl, "output", dOut);
        bool enq = reinterpret_cast<bool (*)(void*, void*)>(ctxVt[36])(ctxImpl, stream);
        rt.cudaMemcpyAsync(hOut.data, dOut, outElems * sizeof(float), 2, stream);
        rt.cudaStreamSynchronize(stream);

        double maxErr = 0.0, nonZeroSum = 0.0;
        for (size_t c = 0; c < 3; ++c) {
            for (size_t y = 0; y < 512; ++y) {
                for (size_t x = 0; x < 512; ++x) {
                    float src = hIn[(c * 256 + (y / 2)) * 256 + (x / 2)];
                    float expected = std::fmax(0.0f, src * 2.0f + biasVals[c]);
                    float got = hOut[(c * 512 + y) * 512 + x];
                    nonZeroSum += std::fabs(got);
                    double err = std::fabs(got - expected);
                    if (err > maxErr) maxErr = err;
                }
            }
        }
        rt.cudaStreamDestroy(stream);
        rt.cudaFree(dIn);
        rt.cudaFree(dOut);
        hIn.reset();
        hOut.reset();
        trt_destroy(ctx);
        trt_destroy(engine);
        if (!b1 || !b2 || !enq || nonZeroSum <= 0.0 || maxErr > 0.05) {
            std::printf("FAIL: TensorRT 10 builder SR execution error (b1=%d b2=%d enq=%d maxErr=%g)\n",
                        b1, b2, enq, maxErr);
            trt_destroy(runtime);
            return false;
        }
        std::printf("PASS: TensorRT 10 Builder+Runtime SR 256x256->512x512 verified (maxErr=%g)\n", maxErr);
        builderVerified = true;
    } else {
        std::printf("  INFO: Builder unavailable (nvinfer_builder_resource_10.dll not shipped by Bambu Scan); "
                    "verifying IRuntime + shipped Bambu Scan TensorRT engine\n");
    }

    char exeDir[MAX_PATH] = {};
    get_exe_dir(exeDir, sizeof(exeDir));

    // Inspect G1/image_HQ.model (SM 7.5-locked engine, rejected on SM 12.0 as expected)
    char g1Paths[3][MAX_PATH * 2] = {};
    std::snprintf(g1Paths[0], sizeof(g1Paths[0]), "%s\\models\\G1\\image_HQ.model", exeDir);
    std::snprintf(g1Paths[1], sizeof(g1Paths[1]), "%s\\image_HQ_G1.model", exeDir);
    std::snprintf(g1Paths[2], sizeof(g1Paths[2]), "models\\G1\\image_HQ.model");
    for (int i = 0; i < 3; ++i) {
        RawBuf<uint8_t> buf;
        if (!read_file_bytes(g1Paths[i], buf) || buf.size() <= 32) {
            buf.reset();
            continue;
        }
        std::printf("  Model G1 %s (%zu bytes, magic=%.4s, trt=%u.%u.%u.%u)\n",
                    g1Paths[i], buf.size(), reinterpret_cast<const char*>(buf.data),
                    buf[24], buf[25], buf[26], buf[27]);
        void* g1Eng = reinterpret_cast<void* (*)(void*, const void*, size_t)>(trt_vt(rtImpl)[3])(
            rtImpl, buf.data, buf.size());
        buf.reset();
        if (g1Eng) {
            std::printf("  INFO: G1/image_HQ.model deserialized cleanly\n");
            trt_destroy(g1Eng);
        } else {
            std::printf("  INFO: G1/image_HQ.model rejected on SM 12.0 as expected (SM 7.5-locked plan)\n");
        }
        break;
    }

    // Verify G2/image_HQ.model (or --model) deserialization & live enqueueV3 execution
    char g2Paths[7][MAX_PATH * 2] = {};
    int numG2 = 0;
    if (modelPathArg && modelPathArg[0]) {
        std::snprintf(g2Paths[numG2++], sizeof(g2Paths[0]), "%s", modelPathArg);
    }
    std::snprintf(g2Paths[numG2++], sizeof(g2Paths[0]), "models\\G2\\image_HQ.model");
    std::snprintf(g2Paths[numG2++], sizeof(g2Paths[0]), "G2\\image_HQ.model");
    std::snprintf(g2Paths[numG2++], sizeof(g2Paths[0]), "%s\\models\\G2\\image_HQ.model", exeDir);
    std::snprintf(g2Paths[numG2++], sizeof(g2Paths[0]), "%s\\G2\\image_HQ.model", exeDir);
    const char* userProf = std::getenv("USERPROFILE");
    if (userProf) {
        std::snprintf(g2Paths[numG2++], sizeof(g2Paths[0]),
                      "%s\\AppData\\Local\\bambuscan\\app\\Bambu Scan\\models\\G2\\image_HQ.model", userProf);
    }
    const char* homeEnv = std::getenv("HOME");
    if (homeEnv) {
        std::snprintf(g2Paths[numG2++], sizeof(g2Paths[0]),
                      "Z:%s/.var/app/io.github.zhujingxi.BambuScan/data/bambuscan/app/Bambu Scan/models/G2/image_HQ.model",
                      homeEnv);
    }

    bool g2Verified = false;
    for (int i = 0; i < numG2; ++i) {
        RawBuf<uint8_t> buf;
        if (!read_file_bytes(g2Paths[i], buf) || buf.size() <= 32) {
            buf.reset();
            continue;
        }
        std::printf("  Deserializing Bambu model %s (%zu bytes, magic=%.4s, trt=%u.%u.%u.%u)...\n",
                    g2Paths[i], buf.size(), reinterpret_cast<const char*>(buf.data),
                    buf[24], buf[25], buf[26], buf[27]);
        void* mEng = reinterpret_cast<void* (*)(void*, const void*, size_t)>(trt_vt(rtImpl)[3])(
            rtImpl, buf.data, buf.size());
        buf.reset();
        if (!mEng) {
            std::printf("FAIL: deserializeCudaEngine returned nullptr for %s\n", g2Paths[i]);
            trt_destroy(runtime);
            return false;
        }
        buf.reset();

        void* mEngImpl = trt_impl(mEng);
        void** mEngVt = trt_vt(mEngImpl);
        int32_t nbIO = reinterpret_cast<int32_t (*)(void*)>(mEngVt[29])(mEngImpl);
        const char* inName = nullptr;
        const char* outName = nullptr;
        for (int32_t idx = 0; idx < nbIO; ++idx) {
            const char* tname = reinterpret_cast<const char* (*)(void*, int32_t)>(mEngVt[30])(mEngImpl, idx);
            int32_t mode = reinterpret_cast<int32_t (*)(void*, const char*)>(mEngVt[22])(mEngImpl, tname);
            if (mode == 1 && !inName) inName = tname;
            if (mode == 2 && !outName) outName = tname;
        }
        void* ctx = reinterpret_cast<void* (*)(void*, int32_t)>(mEngVt[4])(mEngImpl, 0);
        if (!ctx || !inName || !outName) {
            std::printf("FAIL: Failed to create execution context or locate I/O tensors\n");
            if (ctx) trt_destroy(ctx);
            trt_destroy(mEng);
            trt_destroy(runtime);
            return false;
        }
        void* ctxImpl = trt_impl(ctx);
        void** ctxVt = trt_vt(ctxImpl);
        TrtDims inShape = make_dims4(1, 3, 256, 256);
        TrtDims engInDims = {};
        reinterpret_cast<void (*)(void*, TrtDims*, const char*)>(mEngVt[18])(mEngImpl, &engInDims, inName);
        for (int d = 0; d < engInDims.nbDims; ++d) {
            if (engInDims.d[d] < 0) {
                reinterpret_cast<bool (*)(void*, const char*, const TrtDims*)>(ctxVt[20])(
                    ctxImpl, inName, &inShape);
                break;
            }
        }
        TrtDims outShape = {};
        reinterpret_cast<void (*)(void*, TrtDims*, const char*)>(ctxVt[21])(ctxImpl, &outShape, outName);
        size_t inElems = 1, outElems = 1;
        for (int d = 0; d < inShape.nbDims; ++d) inElems *= static_cast<size_t>(inShape.d[d]);
        for (int d = 0; d < outShape.nbDims; ++d) outElems *= static_cast<size_t>(outShape.d[d]);

        RawBuf<float> hIn(inElems), hOut(outElems);
        for (size_t k = 0; k < inElems; ++k) {
            hIn[k] = 0.25f + 0.5f * static_cast<float>((k % 29) / 28.0);
        }
        void *dIn = nullptr, *dOut = nullptr, *stream = nullptr;
        rt.cudaMalloc(&dIn, inElems * sizeof(float));
        rt.cudaMalloc(&dOut, outElems * sizeof(float));
        rt.cudaStreamCreate(&stream);
        rt.cudaMemcpyAsync(dIn, hIn.data, inElems * sizeof(float), 1, stream);
        bool b1 = reinterpret_cast<bool (*)(void*, const char*, void*)>(ctxVt[23])(ctxImpl, inName, dIn);
        bool b2 = reinterpret_cast<bool (*)(void*, const char*, void*)>(ctxVt[23])(ctxImpl, outName, dOut);
        bool enq = reinterpret_cast<bool (*)(void*, void*)>(ctxVt[36])(ctxImpl, stream);
        rt.cudaMemcpyAsync(hOut.data, dOut, outElems * sizeof(float), 2, stream);
        int syncErr = rt.cudaStreamSynchronize(stream);

        double sumAbs = 0.0, diffFromInput = 0.0;
        bool allFinite = true;
        for (size_t k = 0; k < outElems; ++k) {
            if (!std::isfinite(hOut[k])) {
                allFinite = false;
                break;
            }
            sumAbs += std::fabs(hOut[k]);
            if (k < inElems) diffFromInput += std::fabs(hOut[k] - hIn[k]);
        }

        rt.cudaStreamDestroy(stream);
        rt.cudaFree(dIn);
        rt.cudaFree(dOut);
        hIn.reset();
        hOut.reset();
        trt_destroy(ctx);
        trt_destroy(mEng);

        if (!b1 || !b2 || !enq || syncErr != 0 || !allFinite || sumAbs <= 0.0) {
            std::printf("FAIL: TensorRT 10 model inference error (b1=%d b2=%d enq=%d sync=%d finite=%d sum=%g)\n",
                        b1, b2, enq, syncErr, allFinite, sumAbs);
            trt_destroy(runtime);
            return false;
        }
        std::printf("PASS: TensorRT 10 (nvinfer_10.dll) - %s [1,3,256,256]->[%lld,%lld,%lld,%lld] "
                    "enqueueV3 verified (diff=%g)\n",
                    g2Paths[i],
                    static_cast<long long>(outShape.d[0]), static_cast<long long>(outShape.d[1]),
                    static_cast<long long>(outShape.d[2]), static_cast<long long>(outShape.d[3]),
                    diffFromInput / static_cast<double>(outElems));
        g2Verified = true;
        break;
    }

    trt_destroy(runtime);
    if (!builderVerified && !g2Verified) {
        std::printf("FAIL: Neither TensorRT builder resource DLL nor G2/image_HQ.model was available to verify inference\n");
        return false;
    }
    return true;
}

// ============================================================================
// 4. CUDA-OpenGL Interop (opengl32.dll + cudart64_12.dll)
// ============================================================================
using GLuint = unsigned int;
using GLenum = unsigned int;
using GLint = int;
using GLsizei = int;
constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
constexpr GLenum GL_RGBA = 0x1908;
constexpr GLenum GL_RGBA8 = 0x8058;
constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
constexpr GLint GL_NEAREST = 0x2600;
constexpr GLenum GL_VENDOR = 0x1F00;
constexpr GLenum GL_RENDERER = 0x1F01;
constexpr GLenum GL_VERSION = 0x1F02;

static bool test_cuda_gl_interop(const CudartProcs& rt) {
    std::printf("[4/6] CUDA-OpenGL Interop...\n");
    HMODULE glMod = LoadLibraryA("opengl32.dll");
    if (!glMod) {
        std::printf("FAIL: Failed to load opengl32.dll\n");
        return false;
    }

    HGLRC (WINAPI* pwglCreateContext)(HDC) = nullptr;
    BOOL (WINAPI* pwglDeleteContext)(HGLRC) = nullptr;
    BOOL (WINAPI* pwglMakeCurrent)(HDC, HGLRC) = nullptr;
    PROC (WINAPI* pwglGetProcAddress)(LPCSTR) = nullptr;
    const unsigned char* (WINAPI* pglGetString)(GLenum) = nullptr;
    void (WINAPI* pglGenTextures)(GLsizei, GLuint*) = nullptr;
    void (WINAPI* pglDeleteTextures)(GLsizei, const GLuint*) = nullptr;
    void (WINAPI* pglBindTexture)(GLenum, GLuint) = nullptr;
    void (WINAPI* pglTexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void (WINAPI* pglTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
    void (WINAPI* pglGetTexImage)(GLenum, GLint, GLenum, GLenum, void*) = nullptr;
    GLenum (WINAPI* pglGetError)() = nullptr;

    bool ok = true;
    ok &= load_proc(glMod, "wglCreateContext", pwglCreateContext);
    ok &= load_proc(glMod, "wglDeleteContext", pwglDeleteContext);
    ok &= load_proc(glMod, "wglMakeCurrent", pwglMakeCurrent);
    ok &= load_proc(glMod, "wglGetProcAddress", pwglGetProcAddress);
    ok &= load_proc(glMod, "glGetString", pglGetString);
    ok &= load_proc(glMod, "glGenTextures", pglGenTextures);
    ok &= load_proc(glMod, "glDeleteTextures", pglDeleteTextures);
    ok &= load_proc(glMod, "glBindTexture", pglBindTexture);
    ok &= load_proc(glMod, "glTexParameteri", pglTexParameteri);
    ok &= load_proc(glMod, "glTexImage2D", pglTexImage2D);
    ok &= load_proc(glMod, "glGetTexImage", pglGetTexImage);
    ok &= load_proc(glMod, "glGetError", pglGetError);
    if (!ok) {
        std::printf("FAIL: Missing opengl32.dll exports\n");
        return false;
    }

    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "BambuGpuVerifyGL";
    wc.style = CS_OWNDC;
    RegisterClassA(&wc);

    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "gpu_verify_gl", WS_OVERLAPPEDWINDOW,
                                0, 0, 256, 256, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::printf("FAIL: CreateWindowExA failed (err=%lu)\n", GetLastError());
        return false;
    }
    HDC hdc = GetDC(hwnd);
    HMODULE gdiMod = LoadLibraryA("gdi32.dll");
    int (WINAPI* pChoosePixelFormat)(HDC, const PIXELFORMATDESCRIPTOR*) = nullptr;
    BOOL (WINAPI* pSetPixelFormat)(HDC, int, const PIXELFORMATDESCRIPTOR*) = nullptr;
    if (!gdiMod || !load_proc(gdiMod, "ChoosePixelFormat", pChoosePixelFormat) ||
        !load_proc(gdiMod, "SetPixelFormat", pSetPixelFormat)) {
        std::printf("FAIL: Failed to load ChoosePixelFormat/SetPixelFormat from gdi32.dll\n");
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }
    PIXELFORMATDESCRIPTOR pfd = {};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    pfd.cDepthBits = 24;
    pfd.iLayerType = PFD_MAIN_PLANE;
    int pf = pChoosePixelFormat(hdc, &pfd);
    if (!pf || !pSetPixelFormat(hdc, pf, &pfd)) {
        std::printf("FAIL: ChoosePixelFormat/SetPixelFormat failed\n");
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }
    HGLRC tmpCtx = pwglCreateContext(hdc);
    if (!tmpCtx || !pwglMakeCurrent(hdc, tmpCtx)) {
        std::printf("FAIL: wglCreateContext/wglMakeCurrent failed\n");
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }

    HGLRC glCtx = tmpCtx;
    using WglCreateCtxAttribsARB = HGLRC (WINAPI*)(HDC, HGLRC, const int*);
    auto wglCreateContextAttribsARB =
        reinterpret_cast<WglCreateCtxAttribsARB>(reinterpret_cast<void*>(pwglGetProcAddress("wglCreateContextAttribsARB")));
    if (wglCreateContextAttribsARB) {
        const int attribs[] = {
            0x2091, 4,          // WGL_CONTEXT_MAJOR_VERSION_ARB
            0x2092, 5,          // WGL_CONTEXT_MINOR_VERSION_ARB
            0x9126, 0x00000001, // WGL_CONTEXT_PROFILE_MASK_ARB = CORE
            0
        };
        HGLRC coreCtx = wglCreateContextAttribsARB(hdc, nullptr, attribs);
        if (coreCtx) {
            pwglMakeCurrent(hdc, coreCtx);
            pwglDeleteContext(tmpCtx);
            glCtx = coreCtx;
        }
    }

    const char* glVendor = reinterpret_cast<const char*>(pglGetString(GL_VENDOR));
    const char* glRenderer = reinterpret_cast<const char*>(pglGetString(GL_RENDERER));
    const char* glVersion = reinterpret_cast<const char*>(pglGetString(GL_VERSION));
    std::printf("  GL_VENDOR=%s | GL_RENDERER=%s | GL_VERSION=%s\n",
                glVendor ? glVendor : "?", glRenderer ? glRenderer : "?", glVersion ? glVersion : "?");

    constexpr int W = 256, H = 256;
    GLuint tex = 0;
    pglGenTextures(1, &tex);
    pglBindTexture(GL_TEXTURE_2D, tex);
    pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    RawBuf<uint8_t> initPx(W * H * 4);
    pglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, initPx.data);
    initPx.reset();

    void* cudaRes = nullptr;
    int err = rt.cudaGraphicsGLRegisterImage(&cudaRes, tex, GL_TEXTURE_2D, 0);
    if (err != 0 || !cudaRes) {
        std::printf("FAIL: cudaGraphicsGLRegisterImage err=%d (%s)\n", err, rt.cudaGetErrorString(err));
        pglDeleteTextures(1, &tex);
        pwglMakeCurrent(nullptr, nullptr);
        pwglDeleteContext(glCtx);
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }

    err = rt.cudaGraphicsMapResources(1, &cudaRes, nullptr);
    void* mappedArray = nullptr;
    if (err == 0) err = rt.cudaGraphicsSubResourceGetMappedArray(&mappedArray, cudaRes, 0, 0);
    if (err != 0 || !mappedArray) {
        std::printf("FAIL: cudaGraphicsMap/GetMappedArray err=%d (%s)\n", err, rt.cudaGetErrorString(err));
        rt.cudaGraphicsUnregisterResource(cudaRes);
        pglDeleteTextures(1, &tex);
        pwglMakeCurrent(nullptr, nullptr);
        pwglDeleteContext(glCtx);
        ReleaseDC(hwnd, hdc);
        DestroyWindow(hwnd);
        return false;
    }

    RawBuf<uint8_t> uploadPx(W * H * 4);
    for (int i = 0; i < W * H; ++i) {
        uploadPx[i * 4 + 0] = static_cast<uint8_t>((i * 7) & 0xff);
        uploadPx[i * 4 + 1] = 0xA5;
        uploadPx[i * 4 + 2] = 0x5A;
        uploadPx[i * 4 + 3] = 0xFF;
    }
    int copyErr = rt.cudaMemcpy2DToArrayAsync(mappedArray, 0, 0, uploadPx.data,
                                              W * 4, W * 4, H, 1 /*H2D*/, nullptr);
    int unmapErr = rt.cudaGraphicsUnmapResources(1, &cudaRes, nullptr);
    int unregErr = rt.cudaGraphicsUnregisterResource(cudaRes);

    RawBuf<uint8_t> readbackPx(W * H * 4);
    pglBindTexture(GL_TEXTURE_2D, tex);
    pglGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, readbackPx.data);
    GLenum glErr = pglGetError();

    int mismatches = 0;
    for (size_t i = 0; i < uploadPx.size(); ++i) {
        if (uploadPx[i] != readbackPx[i]) ++mismatches;
    }
    uploadPx.reset();
    readbackPx.reset();

    pglDeleteTextures(1, &tex);
    pwglMakeCurrent(nullptr, nullptr);
    pwglDeleteContext(glCtx);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);

    if (copyErr != 0 || unmapErr != 0 || unregErr != 0 || glErr != 0 || mismatches > 0) {
        std::printf("FAIL: CUDA-OpenGL interop roundtrip failed (copy=%d unmap=%d unreg=%d glErr=%u mismatches=%d)\n",
                    copyErr, unmapErr, unregErr, glErr, mismatches);
        return false;
    }
    std::printf("PASS: CUDA-OpenGL Interop - 256x256 GL_RGBA8 texture CUDA->GL roundtrip verified (0 mismatches)\n");
    return true;
}

// ============================================================================
// 5. OpenCL 3.0 & Vulkan 1.x
// ============================================================================
using cl_int = int32_t;
using cl_uint = uint32_t;
using cl_ulong = uint64_t;
using cl_platform_id = void*;
using cl_device_id = void*;
using cl_context = void*;
using cl_command_queue = void*;
using cl_mem = void*;
using cl_program = void*;
using cl_kernel = void*;

static bool test_opencl() {
    std::printf("[5a/6] OpenCL (OpenCL.dll)...\n");
    HMODULE cl = LoadLibraryA("opencl.dll");
    if (!cl) {
        std::printf("FAIL: Failed to load opencl.dll (err=%lu)\n", GetLastError());
        return false;
    }

    cl_int (WINAPI* clGetPlatformIDs)(cl_uint, cl_platform_id*, cl_uint*) = nullptr;
    cl_int (WINAPI* clGetPlatformInfo)(cl_platform_id, cl_uint, size_t, void*, size_t*) = nullptr;
    cl_int (WINAPI* clGetDeviceIDs)(cl_platform_id, cl_ulong, cl_uint, cl_device_id*, cl_uint*) = nullptr;
    cl_int (WINAPI* clGetDeviceInfo)(cl_device_id, cl_uint, size_t, void*, size_t*) = nullptr;
    cl_context (WINAPI* clCreateContext)(const intptr_t*, cl_uint, const cl_device_id*,
                                         void (WINAPI*)(const char*, const void*, size_t, void*), void*, cl_int*) = nullptr;
    cl_command_queue (WINAPI* clCreateCommandQueue)(cl_context, cl_device_id, cl_ulong, cl_int*) = nullptr;
    cl_mem (WINAPI* clCreateBuffer)(cl_context, cl_ulong, size_t, void*, cl_int*) = nullptr;
    cl_program (WINAPI* clCreateProgramWithSource)(cl_context, cl_uint, const char**, const size_t*, cl_int*) = nullptr;
    cl_int (WINAPI* clBuildProgram)(cl_program, cl_uint, const cl_device_id*, const char*, void (WINAPI*)(cl_program, void*), void*) = nullptr;
    cl_kernel (WINAPI* clCreateKernel)(cl_program, const char*, cl_int*) = nullptr;
    cl_int (WINAPI* clSetKernelArg)(cl_kernel, cl_uint, size_t, const void*) = nullptr;
    cl_int (WINAPI* clEnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const size_t*,
                                            const size_t*, const size_t*, cl_uint, const void*, void**) = nullptr;
    cl_int (WINAPI* clEnqueueReadBuffer)(cl_command_queue, cl_mem, cl_uint, size_t, size_t, void*, cl_uint, const void*, void**) = nullptr;
    cl_int (WINAPI* clFinish)(cl_command_queue) = nullptr;
    cl_int (WINAPI* clReleaseMemObject)(cl_mem) = nullptr;
    cl_int (WINAPI* clReleaseKernel)(cl_kernel) = nullptr;
    cl_int (WINAPI* clReleaseProgram)(cl_program) = nullptr;
    cl_int (WINAPI* clReleaseCommandQueue)(cl_command_queue) = nullptr;
    cl_int (WINAPI* clReleaseContext)(cl_context) = nullptr;

    bool ok = true;
    ok &= load_proc(cl, "clGetPlatformIDs", clGetPlatformIDs);
    ok &= load_proc(cl, "clGetPlatformInfo", clGetPlatformInfo);
    ok &= load_proc(cl, "clGetDeviceIDs", clGetDeviceIDs);
    ok &= load_proc(cl, "clGetDeviceInfo", clGetDeviceInfo);
    ok &= load_proc(cl, "clCreateContext", clCreateContext);
    ok &= load_proc(cl, "clCreateCommandQueue", clCreateCommandQueue);
    ok &= load_proc(cl, "clCreateBuffer", clCreateBuffer);
    ok &= load_proc(cl, "clCreateProgramWithSource", clCreateProgramWithSource);
    ok &= load_proc(cl, "clBuildProgram", clBuildProgram);
    ok &= load_proc(cl, "clCreateKernel", clCreateKernel);
    ok &= load_proc(cl, "clSetKernelArg", clSetKernelArg);
    ok &= load_proc(cl, "clEnqueueNDRangeKernel", clEnqueueNDRangeKernel);
    ok &= load_proc(cl, "clEnqueueReadBuffer", clEnqueueReadBuffer);
    ok &= load_proc(cl, "clFinish", clFinish);
    ok &= load_proc(cl, "clReleaseMemObject", clReleaseMemObject);
    ok &= load_proc(cl, "clReleaseKernel", clReleaseKernel);
    ok &= load_proc(cl, "clReleaseProgram", clReleaseProgram);
    ok &= load_proc(cl, "clReleaseCommandQueue", clReleaseCommandQueue);
    ok &= load_proc(cl, "clReleaseContext", clReleaseContext);
    if (!ok) {
        std::printf("FAIL: Missing OpenCL.dll exports\n");
        return false;
    }

    cl_uint numPlatforms = 0;
    cl_int err = clGetPlatformIDs(0, nullptr, &numPlatforms);
    if (err != 0 || numPlatforms == 0) {
        std::printf("FAIL: clGetPlatformIDs err=%d count=%u\n", err, numPlatforms);
        return false;
    }
    RawBuf<cl_platform_id> plats(numPlatforms);
    clGetPlatformIDs(numPlatforms, plats.data, nullptr);

    cl_platform_id chosenPlat = nullptr;
    cl_device_id chosenDev = nullptr;
    char platName[256] = {}, devName[256] = {}, clVer[256] = {};
    for (cl_uint i = 0; i < numPlatforms; ++i) {
        cl_platform_id p = plats[i];
        clGetPlatformInfo(p, 0x0902 /*CL_PLATFORM_NAME*/, sizeof(platName), platName, nullptr);
        cl_uint nd = 0;
        if (clGetDeviceIDs(p, 4 /*CL_DEVICE_TYPE_GPU*/, 1, &chosenDev, &nd) == 0 && nd > 0) {
            clGetDeviceInfo(chosenDev, 0x102B /*CL_DEVICE_NAME*/, sizeof(devName), devName, nullptr);
            clGetDeviceInfo(chosenDev, 0x102F /*CL_DEVICE_VERSION*/, sizeof(clVer), clVer, nullptr);
            chosenPlat = p;
            if (std::strstr(platName, "NVIDIA") || std::strstr(devName, "NVIDIA")) break;
        }
    }
    plats.reset();
    if (!chosenPlat || !chosenDev) {
        std::printf("FAIL: No OpenCL GPU device found\n");
        return false;
    }
    std::printf("  Platform=\"%s\", Device=\"%s\", %s\n", platName, devName, clVer);

    cl_context ctx = clCreateContext(nullptr, 1, &chosenDev, nullptr, nullptr, &err);
    cl_command_queue q = clCreateCommandQueue(ctx, chosenDev, 0, &err);

    constexpr size_t N = 4096;
    RawBuf<float> a(N), b(N), c(N);
    for (size_t i = 0; i < N; ++i) {
        a[i] = static_cast<float>(i) * 0.5f;
        b[i] = static_cast<float>(i) * 1.5f + 2.0f;
    }
    // CL_MEM_READ_ONLY = 4, CL_MEM_WRITE_ONLY = 2, CL_MEM_COPY_HOST_PTR = 32
    cl_mem dA = clCreateBuffer(ctx, 4 | 32, N * sizeof(float), a.data, &err);
    cl_mem dB = clCreateBuffer(ctx, 4 | 32, N * sizeof(float), b.data, &err);
    cl_mem dC = clCreateBuffer(ctx, 2, N * sizeof(float), nullptr, &err);

    const char* src =
        "__kernel void vadd(__global const float* a, __global const float* b, __global float* c) {\n"
        "  int i = get_global_id(0);\n"
        "  c[i] = a[i] + b[i];\n"
        "}\n";
    cl_program prog = clCreateProgramWithSource(ctx, 1, &src, nullptr, &err);
    err = clBuildProgram(prog, 1, &chosenDev, "", nullptr, nullptr);
    cl_kernel kern = clCreateKernel(prog, "vadd", &err);
    clSetKernelArg(kern, 0, sizeof(cl_mem), &dA);
    clSetKernelArg(kern, 1, sizeof(cl_mem), &dB);
    clSetKernelArg(kern, 2, sizeof(cl_mem), &dC);

    size_t global = N, local = 256;
    err = clEnqueueNDRangeKernel(q, kern, 1, nullptr, &global, &local, 0, nullptr, nullptr);
    err |= clEnqueueReadBuffer(q, dC, 1, 0, N * sizeof(float), c.data, 0, nullptr, nullptr);
    clFinish(q);

    double maxErr = 0.0;
    for (size_t i = 0; i < N; ++i) {
        double e = std::fabs(c[i] - (a[i] + b[i]));
        if (e > maxErr) maxErr = e;
    }
    a.reset();
    b.reset();
    c.reset();

    clReleaseMemObject(dA);
    clReleaseMemObject(dB);
    clReleaseMemObject(dC);
    clReleaseKernel(kern);
    clReleaseProgram(prog);
    clReleaseCommandQueue(q);
    clReleaseContext(ctx);

    if (err != 0 || maxErr > 1e-4) {
        std::printf("FAIL: OpenCL vector add failed (err=%d maxErr=%g)\n", err, maxErr);
        return false;
    }
    std::printf("PASS: OpenCL (%s) - %s vector add verified (maxErr=%g)\n", clVer, devName, maxErr);
    return true;
}

static bool test_vulkan() {
    std::printf("[5b/6] Vulkan (vulkan-1.dll)...\n");
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) {
        std::printf("FAIL: Failed to load vulkan-1.dll (err=%lu)\n", GetLastError());
        return false;
    }

    struct VkApplicationInfo {
        int sType; const void* pNext; const char* pApplicationName; uint32_t appVersion;
        const char* pEngineName; uint32_t engineVersion; uint32_t apiVersion;
    };
    struct VkInstanceCreateInfo {
        int sType; const void* pNext; uint32_t flags; const VkApplicationInfo* pApplicationInfo;
        uint32_t enabledLayerCount; const char* const* ppEnabledLayerNames;
        uint32_t enabledExtensionCount; const char* const* ppEnabledExtensionNames;
    };
    struct VkPhysicalDeviceProperties {
        uint32_t apiVersion;
        uint32_t driverVersion;
        uint32_t vendorID;
        uint32_t deviceID;
        int deviceType;
        char deviceName[256];
        uint8_t pipelineCacheUUID[16];
        uint8_t limits[512];
        uint8_t sparseProperties[64];
        uint8_t padding[1024];
    };

    int (WINAPI* vkCreateInstance)(const VkInstanceCreateInfo*, const void*, void**) = nullptr;
    void (WINAPI* vkDestroyInstance)(void*, const void*) = nullptr;
    int (WINAPI* vkEnumeratePhysicalDevices)(void*, uint32_t*, void**) = nullptr;
    void (WINAPI* vkGetPhysicalDeviceProperties)(void*, VkPhysicalDeviceProperties*) = nullptr;

    bool ok = true;
    ok &= load_proc(vk, "vkCreateInstance", vkCreateInstance);
    ok &= load_proc(vk, "vkDestroyInstance", vkDestroyInstance);
    ok &= load_proc(vk, "vkEnumeratePhysicalDevices", vkEnumeratePhysicalDevices);
    ok &= load_proc(vk, "vkGetPhysicalDeviceProperties", vkGetPhysicalDeviceProperties);
    if (!ok) {
        std::printf("FAIL: Missing vulkan-1.dll exports\n");
        return false;
    }

    VkApplicationInfo appInfo = {0, nullptr, "gpu_verify", 1, "gpu_verify", 1, (1u << 22) | (3u << 12)};
    VkInstanceCreateInfo ci = {1, nullptr, 0, &appInfo, 0, nullptr, 0, nullptr};
    void* inst = nullptr;
    int res = vkCreateInstance(&ci, nullptr, &inst);
    if (res != 0 || !inst) {
        std::printf("FAIL: vkCreateInstance failed (%d)\n", res);
        return false;
    }

    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(inst, &devCount, nullptr);
    RawBuf<void*> devs(devCount);
    if (devCount > 0) vkEnumeratePhysicalDevices(inst, &devCount, devs.data);

    bool foundNvidia = false;
    char foundName[256] = {};
    for (uint32_t i = 0; i < devCount; ++i) {
        VkPhysicalDeviceProperties props = {};
        vkGetPhysicalDeviceProperties(devs[i], &props);
        std::printf("  Vulkan device: \"%s\" vendor=0x%04x device=0x%04x api=%u.%u.%u\n",
                    props.deviceName, props.vendorID, props.deviceID,
                    (props.apiVersion >> 22) & 0x7f, (props.apiVersion >> 12) & 0x3ff,
                    props.apiVersion & 0xfff);
        if (props.vendorID == 0x10de || std::strstr(props.deviceName, "NVIDIA")) {
            foundNvidia = true;
            std::snprintf(foundName, sizeof(foundName), "%s", props.deviceName);
        }
    }
    devs.reset();

    vkDestroyInstance(inst, nullptr);
    if (!foundNvidia) {
        std::printf("FAIL: No NVIDIA physical device found in Vulkan\n");
        return false;
    }
    std::printf("PASS: Vulkan (vulkan-1.dll) - enumerated \"%s\"\n", foundName);
    return true;
}

// ============================================================================
// 6. Bambu gpu_info.dll
// ============================================================================
static bool test_gpu_info() {
    std::printf("[6/6] Bambu gpu_info.dll...\n");
    HMODULE gi = load_dll_local_or_sys("gpu_info.dll");
    if (!gi) {
        std::printf("FAIL: Failed to load gpu_info.dll (err=%lu)\n", GetLastError());
        return false;
    }
    float (*getShared)() = nullptr;
    float (*getAvail)() = nullptr;
    if (!load_proc(gi, "?GetSharedGpuMemory@GpuInfo@ssi@@SAMXZ", getShared) ||
        !load_proc(gi, "?GetAbailableSharedGpuMemory@GpuInfo@ssi@@SAMXZ", getAvail)) {
        std::printf("FAIL: Missing gpu_info.dll exports\n");
        return false;
    }

    float sharedMb = getShared();
    float availMb = getAvail();
    if (!std::isfinite(sharedMb) || !std::isfinite(availMb)) {
        std::printf("FAIL: gpu_info.dll returned non-finite values (%g, %g)\n", sharedMb, availMb);
        return false;
    }
    std::printf("PASS: gpu_info.dll - GetSharedGpuMemory=%.2f, GetAbailableSharedGpuMemory=%.2f\n",
                sharedMb, availMb);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const char* modelArg = nullptr;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--model") == 0) modelArg = argv[i + 1];
    }

    std::printf("=== Bambu Scan GPU & Compute Verification ===\n");
    CudaDriverProcs cu;
    CudartProcs rt;
    bool allOk = true;
    allOk &= test_cuda_driver(cu);
    allOk &= test_cudart(cu, rt);
    allOk &= test_tensorrt10(rt, modelArg);
    allOk &= test_cuda_gl_interop(rt);
    allOk &= test_opencl();
    allOk &= test_vulkan();
    allOk &= test_gpu_info();

    std::printf("=== SUMMARY: %s ===\n", allOk ? "ALL PASS" : "SOME CHECKS FAILED");
    return allOk ? 0 : 1;
}
