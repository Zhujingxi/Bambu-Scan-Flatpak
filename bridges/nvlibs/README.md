# NVIDIA Libraries Bridge (`SveSop/nvidia-libs` v1.0.5)

Integrates `SveSop/nvidia-libs` `v1.0.5` into `io.github.zhujingxi.BambuScan` so Windows CUDA 12 (`cudart64_12.dll`), TensorRT 10.8 (`nvinfer_10.dll`), CUDA–OpenGL interop (`cudaGraphicsGLRegisterImage`), NVML, and NVAPI calls translate cleanly to the host NVIDIA Linux driver (`libcuda.so.1`, `libnvidia-ml.so.1`, `libGLX` / GLVND).

## Verified Archive

- **Artifact**: `nvidia-libs-v1.0.5-fakedll.tar.xz`
- **URL**: `https://github.com/SveSop/nvidia-libs/releases/download/v1.0.5/nvidia-libs-v1.0.5-fakedll.tar.xz`
- **SHA-256**: `f1c4da7fe5162fca5e8c95db788da0767e77ca67374f5c2ebae9929c41ae62b2`
- **Target Wine Runtime**: `org.winehq.Wine//stable-26.08` (Wine 11.0, `x86_64-windows` PE fakedlls + `x86_64-unix` `.dll.so` unixlibs)

No source patches to `SveSop/nvcuda` are required: stock `v1.0.5` already implements all `nvcuda` driver, CUDA 12 runtime relay, `cuLaunchKernelEx`, stream capture, and CUDA–OpenGL interop (`wine_cuGraphicsGLRegisterImage`, `wine_cuGraphicsMapResources`, `wine_cuGraphicsSubResourceGetMappedArray`, `wine_cuGraphicsUnmapResources`, `wine_cuGraphicsUnregisterResource`) APIs needed on NVIDIA GeForce RTX 5060 Ti (Blackwell SM 12.0, driver 595.99.02, CUDA 13.2).

## Critical Runtime Requirements

1. **Wine DLL Path & Overrides**:
   - `WINEDLLPATH=/app/lib/nvidia-libs/lib/wine`
   - `WINEDLLOVERRIDES="nvcuda,nvml,nvoptix,nvcuvid,nvencodeapi64,nvapi64,nvofapi64=n,b;opencl=b"`
2. **PCI Device Enumerator / `cuDeviceGetLuid`**:
   - `cudart64_12.dll` calls `cuDeviceGetLuid`, which reads `HKLM\System\CurrentControlSet\Enum\PCI` in the Wine prefix.
   - Ensure `wineboot -u && wineserver -w` completes when initializing a fresh `WINEPREFIX`.
   - If running in an unbooted/minimal prefix without `Enum\PCI`, set `CUDA_FAKE_LUID=1` as a fallback.
3. **OpenCL ICD Isolation**:
   - Bambu Scan bundles a Windows `OpenCL.dll` ICD loader that cannot locate Linux ICDs. Force Wine's builtin `opencl=b` and point `OCL_ICD_VENDORS` to a directory containing `nvidia.icd` (`libnvidia-opencl.so.1`).
4. **TensorRT 10.8 (`nvinfer_10.dll`) & Bambu Scan Models (`image_HQ.model`)**:
   - Bambu Scan ships `nvinfer_10.dll` (TensorRT `10.8.0.43`, `getInferLibVersion() == 100800`) **without** `nvinfer_builder_resource_10.dll`. Consequently, `IRuntime::deserializeCudaEngine` and `IExecutionContext::enqueueV3` work natively, while `createInferBuilder_INTERNAL` requires the external TensorRT builder resource DLL if building engines from scratch.
   - Both `models/G1/image_HQ.model` and `models/G2/image_HQ.model` start with standard TensorRT `10.8.0.43` serialized engine headers (`ftrt...` + uint64 exact file size + `0a 08 00 2b` = `10.8.0.43` + `qtrtNGNE...`) and are unencrypted (`rc_super_resolution.dll` passes the raw file buffer directly to `IRuntime::deserializeCudaEngine`).
   - `G1/image_HQ.model` (`SR::ResrGan`, 47.75 MB) is compiled specifically for SM 7.5 and rejects SM 12.0 (`expecting compute 12.0 got compute 7.5`).
   - `G2/image_HQ.model` (`IR::NAFNet`, 59.09 MB) is compiled with Ampere+ hardware compatibility (`dims=[1,3,-1,-1]`, min `1x3x1x1`, opt `1x3x600x1024`, max `1x3x2048x2048`) and deserializes and executes on RTX 5060 Ti SM 12.0. Setting `CUDA_CACHE_PATH` and `CUDA_MODULE_LOADING=LAZY` avoids repeated first-run PTX-to-SASS JIT compilation.
