#!/usr/bin/env python3
"""
run-benchmarks.py - Multi-runtime GPU, Wi-Fi, and startup benchmark suite.

Compares:
  1. Native Linux CUDA (host native_cuda_bench, plus optional inside-Flatpak sandbox run)
  2. Host Wine 9.0 (/usr/bin/wine in isolated /tmp/subagent4-bench/wp9 with SveSop nvidia-libs v1.0.5)
  3. Installed Flatpak (io.github.zhujingxi.BambuScan, Wine 11.0)

Writes structured comparison metrics and overhead percentages to bench-results/summary.json.
All temporary builds, extracted DLLs, and Wine prefixes stay under /tmp/subagent4-bench.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time
import urllib.request
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_WORK_DIR = Path("/tmp/subagent4-bench")
DEFAULT_APP_ID = "io.github.zhujingxi.BambuScan"
DEFAULT_INSTALLER = Path.home() / "Downloads/Bambu_Scan_01.00.00.50_public_win64.exe"
NVIDIA_LIBS_URL = (
    "https://github.com/SveSop/nvidia-libs/releases/download/v1.0.5/nvidia-libs-v1.0.5.tar.xz"
)
NVIDIA_LIBS_DLLS = (
    "nvcuda.dll",
    "nvml.dll",
    "nvoptix.dll",
    "nvcuvid.dll",
    "nvencodeapi64.dll",
    "nvapi64.dll",
)
CORE_GPU_METRICS = (
    # (canonical_name, native_key, wine_key, unit, higher_is_better)
    ("init_ms", "cuda_init_ms", "cudart_init_ms", "ms", False),
    ("h2d_pinned_gbps", "h2d_pinned_gbps", "h2d_pinned_gbps", "GB/s", True),
    ("d2h_pinned_gbps", "d2h_pinned_gbps", "d2h_pinned_gbps", "GB/s", True),
    ("kernel_launch_us", "kernel_launch_us", "kernel_launch_us", "us", False),
    ("tsdf_fusion_ms", "tsdf_fusion_ms", "tsdf_fusion_ms", "ms", False),
    ("trt_sr_ms", "trt_sr_ms", "trt_sr_ms", "ms", False),
    ("gl_cuda_interop_us", "gl_cuda_interop_us", "gl_cuda_interop_us", "us", False),
)


def run_cmd(
    cmd: list[str],
    *,
    env: dict[str, str] | None = None,
    cwd: Path | None = None,
    timeout: int = 300,
) -> tuple[int, str, str, float]:
    """Run subprocess and return (returncode, stdout, stderr, elapsed_ms)."""
    t0 = time.perf_counter()
    proc = subprocess.run(
        cmd,
        env=env,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
        timeout=timeout,
    )
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    return proc.returncode, proc.stdout, proc.stderr, elapsed_ms


def extract_json(text: str) -> dict[str, Any] | None:
    """Extract the first/last valid JSON object from noisy stdout."""
    stripped = text.strip()
    if not stripped:
        return None
    try:
        parsed = json.loads(stripped)
        if isinstance(parsed, dict):
            return parsed
    except json.JSONDecodeError:
        pass

    # Scan candidate '{' positions from last to first to skip Wine log noise.
    starts = [m.start() for m in re.finditer(r"\{", text)]
    for start in reversed(starts):
        depth = 0
        in_str = False
        esc = False
        for idx in range(start, len(text)):
            ch = text[idx]
            if in_str:
                if esc:
                    esc = False
                elif ch == "\\":
                    esc = True
                elif ch == '"':
                    in_str = False
                continue
            if ch == '"':
                in_str = True
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    candidate = text[start : idx + 1]
                    try:
                        parsed = json.loads(candidate)
                        if isinstance(parsed, dict):
                            return parsed
                    except json.JSONDecodeError:
                        break
    return None


def inspect_gpu_bench_cpp(repo_root: Path) -> dict[str, Any]:
    """Inspect tests/gpu/gpu_bench.cpp to align workload parameters cleanly."""
    cpp_path = repo_root / "tests" / "gpu" / "gpu_bench.cpp"
    info: dict[str, Any] = {
        "exists": cpp_path.is_file(),
        "path": str(cpp_path),
        "supports_points_flag": False,
        "supports_frames_flag": False,
        "supports_json_flag": True,
        "detected_points": None,
        "detected_frames": None,
        "detected_grid_dim": None,
        "metrics_present": [],
    }
    if not cpp_path.is_file():
        return info

    src = cpp_path.read_text(encoding="utf-8", errors="replace")
    info["supports_points_flag"] = "--points" in src
    info["supports_frames_flag"] = "--frames" in src
    info["supports_json_flag"] = "--json" in src

    m_pts = re.search(
        r"\b(?:points|num_points|kPoints|TSDF_POINTS)\b[^=\n]*=\s*(\d+)", src
    )
    m_frm = re.search(
        r"\b(?:frames|num_frames|kFrames|TSDF_FRAMES)\b[^=\n]*=\s*(\d+)", src
    )
    m_grd = re.search(
        r"\b(?:grid_dim|gridSize|kGridDim|TSDF_GRID)\b[^=\n]*=\s*(\d+)", src
    )
    if m_pts:
        info["detected_points"] = int(m_pts.group(1))
    if m_frm:
        info["detected_frames"] = int(m_frm.group(1))
    if m_grd:
        info["detected_grid_dim"] = int(m_grd.group(1))

    for key in (
        "cudart_init_ms",
        "h2d_pinned_gbps",
        "d2h_pinned_gbps",
        "kernel_launch_us",
        "tsdf_fusion_ms",
        "trt_sr_ms",
        "gl_cuda_interop_us",
    ):
        if key in src:
            info["metrics_present"].append(key)
    return info


def build_native_cuda_bench(repo_root: Path, work_dir: Path) -> Path:
    """Compile tests/gpu/native_cuda_bench.c into work_dir without touching worktree."""
    src = repo_root / "tests" / "gpu" / "native_cuda_bench.c"
    if not src.is_file():
        raise FileNotFoundError(f"Missing {src}")
    work_dir.mkdir(parents=True, exist_ok=True)
    out_bin = work_dir / "native_cuda_bench"
    if not out_bin.exists() or src.stat().st_mtime > out_bin.stat().st_mtime:
        rc, out, err, _ = run_cmd(
            ["gcc", "-O2", "-Wall", "-Wextra", str(src), "-ldl", "-lm", "-o", str(out_bin)]
        )
        if rc != 0:
            raise RuntimeError(f"Failed to compile native_cuda_bench.c:\n{out}\n{err}")
    return out_bin


def run_native_cuda(
    bin_path: Path, points: int, frames: int, grid_dim: int | None
) -> dict[str, Any]:
    cmd = [str(bin_path), "--json", "--points", str(points), "--frames", str(frames)]
    if grid_dim:
        cmd.extend(["--grid-dim", str(grid_dim)])
    rc, out, err, wall_ms = run_cmd(cmd)
    data = extract_json(out)
    if rc != 0 or not data:
        return {
            "status": "error",
            "returncode": rc,
            "stderr": err.strip(),
            "stdout": out.strip(),
        }
    data["status"] = "ok"
    data["wall_total_ms"] = round(wall_ms, 3)
    return data


def flatpak_is_installed(app_id: str) -> bool:
    rc, _, _, _ = run_cmd(["flatpak", "--user", "info", app_id])
    if rc == 0:
        return True
    rc, _, _, _ = run_cmd(["flatpak", "info", app_id])
    return rc == 0


def find_flatpak_files_root(app_id: str) -> Path | None:
    candidates = [
        Path.home() / ".local" / "share" / "flatpak" / "app" / app_id / "current" / "active" / "files",
        Path("/var/lib/flatpak/app") / app_id / "current" / "active" / "files",
    ]
    for p in candidates:
        if p.is_dir():
            return p
    return None


def run_flatpak_native_cuda(
    app_id: str, host_bin: Path, points: int, frames: int, grid_dim: int | None
) -> dict[str, Any]:
    """Run native_cuda_bench inside the Flatpak runtime to isolate container overhead."""
    if not flatpak_is_installed(app_id):
        return {"status": "skipped", "reason": f"Flatpak {app_id} not installed"}

    bundled_path = "/app/share/bambuscan/tests/native_cuda_bench"
    files_root = find_flatpak_files_root(app_id)
    has_bundled = bool(files_root and (files_root / "share/bambuscan/tests/native_cuda_bench").is_file())

    args = ["--json", "--points", str(points), "--frames", str(frames)]
    if grid_dim:
        args.extend(["--grid-dim", str(grid_dim)])

    if has_bundled:
        cmd = ["flatpak", "run", f"--command={bundled_path}", app_id, *args]
    else:
        cmd = [
            "flatpak",
            "run",
            f"--filesystem={host_bin.parent}:ro",
            f"--command={host_bin}",
            app_id,
            *args,
        ]

    rc, out, err, wall_ms = run_cmd(cmd)
    data = extract_json(out)
    if rc != 0 or not data:
        return {
            "status": "error",
            "returncode": rc,
            "stderr": err.strip(),
            "stdout": out.strip(),
        }
    data["status"] = "ok"
    data["used_bundled_binary"] = has_bundled
    data["wall_total_ms"] = round(wall_ms, 3)
    return data


def _is_elf_file(path: Path) -> bool:
    """Return True if path is a Linux ELF binary (e.g. SveSop v1.0.5 x64/nvcuda.dll Winelib .so)."""
    try:
        with path.open("rb") as fh:
            return fh.read(4) == b"\x7fELF"
    except OSError:
        return False


def locate_nvidia_libs_x64(
    explicit_dir: Path | None,
    work_dir: Path,
    allow_download: bool,
) -> Path | None:
    """Locate SveSop nvidia-libs v1.0.5 x64 directory where nvcuda.dll is a Winelib ELF."""
    search_roots: list[Path] = []
    if explicit_dir:
        search_roots.append(explicit_dir)
    env_dir = os.environ.get("NVIDIA_LIBS_DIR")
    if env_dir:
        search_roots.append(Path(env_dir))

    search_roots.extend(
        [
            work_dir / "nvidia-libs",
            work_dir / "nvidia-libs-extracted",
            work_dir / "cache",
            REPO_ROOT / "vendor",
            REPO_ROOT / "bridges" / "nvlibs",
            REPO_ROOT / ".flatpak-builder" / "downloads",
            Path.home() / ".cache" / "bambuscan",
            Path.home() / "Downloads",
        ]
    )

    # 1. Check already-extracted directories (require ELF Winelib nvcuda.dll for Wine 9.0)
    for root in search_roots:
        if not root.exists():
            continue
        if root.is_dir():
            for candidate in [root, root / "x64", *root.glob("**/x64")]:
                nv = candidate / "nvcuda.dll"
                if candidate.is_dir() and nv.is_file() and _is_elf_file(nv):
                    return candidate

    # 2. Check tarballs (nvidia-libs-v1.0.5.tar.xz)
    tarballs: list[Path] = []
    for root in search_roots:
        if not root.exists():
            continue
        if root.is_file() and "nvidia-libs" in root.name and root.name.endswith(".tar.xz"):
            tarballs.append(root)
        elif root.is_dir():
            tarballs.extend(root.glob("**/nvidia-libs*.tar.xz"))

    extract_dest = work_dir / "nvidia-libs-extracted"
    for tb in tarballs:
        extract_dest.mkdir(parents=True, exist_ok=True)
        rc, _, _, _ = run_cmd(["tar", "-xJf", str(tb), "-C", str(extract_dest)])
        if rc == 0:
            for candidate in extract_dest.glob("**/x64"):
                nv = candidate / "nvcuda.dll"
                if nv.is_file() and _is_elf_file(nv):
                    return candidate

    # 3. Optional download
    if allow_download:
        cache_dir = work_dir / "cache"
        cache_dir.mkdir(parents=True, exist_ok=True)
        tb = cache_dir / "nvidia-libs-v1.0.5.tar.xz"
        if not tb.exists():
            try:
                urllib.request.urlretrieve(NVIDIA_LIBS_URL, tb)
            except Exception:
                if tb.exists():
                    tb.unlink()
                return None
        extract_dest.mkdir(parents=True, exist_ok=True)
        rc, _, _, _ = run_cmd(["tar", "-xJf", str(tb), "-C", str(extract_dest)])
        if rc == 0:
            for candidate in extract_dest.glob("**/x64"):
                nv = candidate / "nvcuda.dll"
                if nv.is_file() and _is_elf_file(nv):
                    return candidate

    return None


def find_file_in_roots(roots: list[Path], filename: str) -> Path | None:
    for root in roots:
        if not root.exists():
            continue
        for match in root.rglob(filename):
            if match.is_file() or match.is_symlink():
                return match
    return None


def prepare_bambu_dlls(
    app_id: str, installer: Path, work_dir: Path
) -> Path | None:
    """Locate installed Bambu Scan dir or extract runtime DLLs into work_dir."""
    fp_data = Path.home() / ".var" / "app" / app_id / "data"
    if fp_data.is_dir():
        found_cudart = find_file_in_roots([fp_data], "cudart64_12.dll")
        if found_cudart:
            return found_cudart.parent

    extract_dir = work_dir / "bambu-dlls"
    if (extract_dir / "cudart64_12.dll").is_file() and (extract_dir / "nvinfer_10.dll").is_file():
        return extract_dir

    if installer.is_file() and shutil.which("7z"):
        extract_dir.mkdir(parents=True, exist_ok=True)
        rc, _, _, _ = run_cmd(
            [
                "7z",
                "e",
                "-y",
                f"-o{extract_dir}",
                str(installer),
                "Bambu Scan/*.dll",
            ]
        )
        if rc == 0 and (extract_dir / "cudart64_12.dll").is_file():
            return extract_dir
    return None


def measure_host_wine_startup(env: dict[str, str], cold_runs: int = 3, warm_runs: int = 5) -> dict[str, Any]:
    """Measure cold and warm Wine 9.0 process startup using cmd /c exit 0."""
    wineserver_bin = shutil.which("wineserver") or "/usr/bin/wineserver"
    cold_samples: list[float] = []
    for _ in range(cold_runs):
        subprocess.run(
            [wineserver_bin, "-k"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
        time.sleep(0.25)
        rc, _, _, ms = run_cmd(["/usr/bin/wine", "cmd", "/c", "exit", "0"], env=env)
        if rc == 0:
            cold_samples.append(ms)

    # Keep a persistent wineserver alive for warm startup measurement without inheriting PIPE fds.
    subprocess.run(
        [wineserver_bin, "-k"],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    time.sleep(0.2)
    warm_samples: list[float] = []
    try:
        subprocess.Popen(
            [wineserver_bin, "-p30"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        time.sleep(0.25)
        # Warm up once
        run_cmd(["/usr/bin/wine", "cmd", "/c", "exit", "0"], env=env)

        for _ in range(warm_runs):
            rc, _, _, ms = run_cmd(["/usr/bin/wine", "cmd", "/c", "exit", "0"], env=env)
            if rc == 0:
                warm_samples.append(ms)
    finally:
        subprocess.run(
            [wineserver_bin, "-k"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )

    return {
        "cold_ms": round(statistics.median(cold_samples), 3) if cold_samples else None,
        "warm_ms": round(statistics.median(warm_samples), 3) if warm_samples else None,
        "cold_samples_ms": [round(x, 3) for x in cold_samples],
        "warm_samples_ms": [round(x, 3) for x in warm_samples],
    }


def run_host_wine9(
    args: argparse.Namespace,
    flatpak_files: Path | None,
    gpu_cpp_info: dict[str, Any],
) -> dict[str, Any]:
    """Set up /tmp/subagent4-bench/wp9 and run Host Wine 9.0 benchmarks."""
    wine_bin = Path("/usr/bin/wine")
    if not wine_bin.exists():
        return {"status": "skipped", "reason": "/usr/bin/wine not found"}

    work_dir = Path(args.work_dir)
    prefix = work_dir / "wp9"
    bin_stage = work_dir / "wp9-bin"
    bin_stage.mkdir(parents=True, exist_ok=True)

    nv_x64 = locate_nvidia_libs_x64(
        Path(args.nvidia_libs_dir) if args.nvidia_libs_dir else None,
        work_dir,
        args.download_nvidia_libs,
    )
    if not nv_x64:
        return {
            "status": "skipped",
            "reason": (
                "SveSop nvidia-libs v1.0.5 x64/*.dll not found locally; "
                "pass --nvidia-libs-dir or --download-nvidia-libs"
            ),
        }

    search_roots = [p for p in [flatpak_files, REPO_ROOT / "build-dir" / "files", work_dir] if p]
    gpu_bench_exe = find_file_in_roots(search_roots, "gpu_bench.exe")
    wlan_test_exe = find_file_in_roots(search_roots, "wlan_test.exe")
    wlanapi_dll = find_file_in_roots(search_roots, "wlanapi.dll")
    wifi_bridge = find_file_in_roots(search_roots, "bambuscan-wifi-bridge")
    netfix_so = find_file_in_roots(search_roots, "libbambuscan_netfix.so")
    bambu_dll_dir = prepare_bambu_dlls(args.app_id, Path(args.installer), work_dir)

    base_env = os.environ.copy()
    base_env["WINEPREFIX"] = str(prefix)
    base_env["WINEARCH"] = "win64"
    base_env["WINEDEBUG"] = "-all"

    # Initialize isolated prefix if needed
    system32 = prefix / "drive_c" / "windows" / "system32"
    if not system32.is_dir():
        prefix.mkdir(parents=True, exist_ok=True)
        rc, out, err, _ = run_cmd(["/usr/bin/wine", "wineboot", "--init"], env=base_env)
        run_cmd(["wineserver", "-w"], env=base_env)
        if rc != 0 and not system32.is_dir():
            return {"status": "error", "reason": f"wineboot failed: {out}\n{err}"}

    # Symlink SveSop nvidia-libs v1.0.5 x64/*.dll into system32
    linked_nv = []
    for dll in NVIDIA_LIBS_DLLS:
        src_dll = nv_x64 / dll
        if src_dll.exists():
            dst_dll = system32 / dll
            if dst_dll.is_symlink() or dst_dll.exists():
                dst_dll.unlink()
            dst_dll.symlink_to(src_dll)
            linked_nv.append(dll)

    if "nvcuda.dll" not in linked_nv:
        return {"status": "error", "reason": f"nvcuda.dll missing in {nv_x64}"}

    # Symlink our wlanapi.dll if present
    if wlanapi_dll:
        dst_wlan = system32 / "wlanapi.dll"
        if dst_wlan.is_symlink() or dst_wlan.exists():
            dst_wlan.unlink()
        dst_wlan.symlink_to(wlanapi_dll)

    # Stage Bambu Scan CUDA/TensorRT/MSVC DLLs + models + test executables together in bin_stage
    if bambu_dll_dir and bambu_dll_dir.is_dir():
        for dll_path in bambu_dll_dir.glob("*.dll"):
            dst = bin_stage / dll_path.name
            if dst.is_symlink() or dst.exists():
                dst.unlink()
            dst.symlink_to(dll_path)
        models_dir = bambu_dll_dir / "models"
        if models_dir.is_dir():
            dst_models = bin_stage / "models"
            if dst_models.is_symlink() or dst_models.exists():
                if dst_models.is_symlink():
                    dst_models.unlink()
                else:
                    shutil.rmtree(dst_models)
            dst_models.symlink_to(models_dir)

    fp_sys32 = Path.home() / ".var" / "app" / args.app_id / "data" / "wineprefix" / "drive_c" / "windows" / "system32"
    if fp_sys32.is_dir():
        for vc_dll in (
            "msvcp140.dll",
            "msvcp140_1.dll",
            "msvcp140_2.dll",
            "msvcp140_atomic_wait.dll",
            "msvcp140_codecvt_ids.dll",
            "vcruntime140.dll",
            "vcruntime140_1.dll",
            "vcruntime140_threads.dll",
            "vcomp140.dll",
            "concrt140.dll",
        ):
            src_vc = fp_sys32 / vc_dll
            if src_vc.is_file():
                dst_vc = system32 / vc_dll
                if dst_vc.is_symlink() or dst_vc.exists():
                    dst_vc.unlink()
                dst_vc.symlink_to(src_vc)

    for exe_src in [gpu_bench_exe, wlan_test_exe]:
        if exe_src:
            dst = bin_stage / exe_src.name
            if dst.is_symlink() or dst.exists():
                dst.unlink()
            dst.symlink_to(exe_src)

    # Set DLL overrides (nvcuda=n,b required for SveSop Winelib ELF .dll.so on Wine 9.0)
    overrides = [
        "nvcuda=n,b",
        "nvml=n,b",
        "nvoptix=n,b",
        "nvcuvid=n,b",
        "nvencodeapi64=n,b",
        "nvapi64=n,b",
        "wlanapi=n,b",
        "msvcp140=n,b",
        "msvcp140_1=n,b",
        "msvcp140_2=n,b",
        "vcruntime140=n,b",
        "vcruntime140_1=n,b",
        "vcomp140=n,b",
        "concrt140=n,b",
        "opencl=b",
    ]
    run_env = base_env.copy()
    run_env["WINEDLLOVERRIDES"] = ";".join(overrides)
    if wifi_bridge:
        run_env["PATH"] = f"{wifi_bridge.parent}:{run_env.get('PATH', '')}"
        run_env["BAMBUSCAN_WIFI_BRIDGE"] = str(wifi_bridge)
        run_env["BAMBUSCAN_WIFI_BRIDGE_WINPATH"] = f"Z:{wifi_bridge}"
    public_dir = prefix / "drive_c" / "users" / "Public"
    public_dir.mkdir(parents=True, exist_ok=True)
    wifi_state_unix = public_dir / "bambuscan-wifi-bridge.json"
    run_env["BAMBUSCAN_WIFI_STATE_FILE"] = r"C:\users\Public\bambuscan-wifi-bridge.json"
    if netfix_so:
        existing_preload = run_env.get("LD_PRELOAD", "").strip()
        run_env["LD_PRELOAD"] = (
            f"{netfix_so}:{existing_preload}" if existing_preload else str(netfix_so)
        )

    result: dict[str, Any] = {
        "status": "ok",
        "wine_version": run_cmd(["/usr/bin/wine", "--version"])[1].strip(),
        "prefix": str(prefix),
        "nvidia_libs_x64": str(nv_x64),
        "linked_nvidia_dlls": linked_nv,
        "bambu_dll_dir": str(bambu_dll_dir) if bambu_dll_dir else None,
        "gpu": None,
        "wlan": None,
        "startup": None,
    }

    # 1. GPU benchmark
    staged_gpu = bin_stage / "gpu_bench.exe"
    if staged_gpu.exists():
        gpu_cmd = ["/usr/bin/wine", str(staged_gpu), "--json"]
        if gpu_cpp_info.get("supports_points_flag"):
            gpu_cmd.extend(["--points", str(args.points)])
        if gpu_cpp_info.get("supports_frames_flag"):
            gpu_cmd.extend(["--frames", str(args.frames)])
        rc, out, err, wall_ms = run_cmd(gpu_cmd, env=run_env, cwd=bin_stage)
        gpu_json = extract_json(out)
        if rc == 0 and gpu_json:
            gpu_json["status"] = "ok"
            gpu_json["wall_total_ms"] = round(wall_ms, 3)
            result["gpu"] = gpu_json
        else:
            result["gpu"] = {
                "status": "error",
                "returncode": rc,
                "stderr": err.strip(),
                "stdout": out.strip(),
            }
    else:
        result["gpu"] = {"status": "skipped", "reason": "gpu_bench.exe not found"}

    # 2. WLAN test (with bambuscan-wifi-bridge daemon active if present)
    staged_wlan = bin_stage / "wlan_test.exe"
    if not args.skip_wlan and staged_wlan.exists():
        bridge_proc = None
        if wifi_bridge and wifi_bridge.is_file():
            wifi_state_unix.unlink(missing_ok=True)
            bridge_proc = subprocess.Popen(
                [str(wifi_bridge), "--state-file", str(wifi_state_unix)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline and not (
                wifi_state_unix.is_file() and wifi_state_unix.stat().st_size > 0
            ):
                time.sleep(0.05)
        try:
            rc, out, err, wlan_ms = run_cmd(
                ["/usr/bin/wine", str(staged_wlan)], env=run_env, cwd=bin_stage
            )
        finally:
            if bridge_proc and bridge_proc.poll() is None:
                bridge_proc.terminate()
                try:
                    bridge_proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    bridge_proc.kill()
        result["wlan"] = {
            "status": "ok" if rc == 0 else "error",
            "returncode": rc,
            "elapsed_ms": round(wlan_ms, 3),
        }
        if rc != 0:
            result["wlan"]["stderr"] = err.strip()
    elif args.skip_wlan:
        result["wlan"] = {"status": "skipped", "reason": "--skip-wlan"}
    else:
        result["wlan"] = {"status": "skipped", "reason": "wlan_test.exe not found"}

    # 3. Cold / warm Wine startup
    result["startup"] = measure_host_wine_startup(run_env)
    return result


def measure_flatpak_wine_startup(app_id: str, cold_runs: int = 3, warm_runs: int = 5) -> dict[str, Any]:
    """Measure cold and warm Wine 11.0 startup inside the Flatpak sandbox."""
    cold_samples: list[float] = []
    for _ in range(cold_runs):
        run_cmd(["flatpak", "kill", app_id])
        time.sleep(0.25)
        rc, _, _, ms = run_cmd(
            ["flatpak", "run", app_id, "--run-exe", "cmd", "/c", "exit", "0"]
        )
        if rc == 0:
            cold_samples.append(ms)

    # Measure warm in-container Wine process spawn while wineserver stays alive in same sandbox
    warm_script = r"""
set -e
export WINEDEBUG=-all
WINE_CMD=$(command -v wine || echo /app/bin/wine)
WS_CMD=$(command -v wineserver || echo /app/bin/wineserver)
if [ -z "${WINEPREFIX:-}" ] || [ ! -d "${WINEPREFIX}/drive_c" ]; then
    for p in "${XDG_DATA_HOME:-$HOME/.local/share}/wineprefix" "${XDG_DATA_HOME:-$HOME/.local/share}/wine" /var/data/wine "${XDG_DATA_HOME:-$HOME/.local/share}/prefix"; do
        if [ -d "$p/drive_c" ]; then
            export WINEPREFIX="$p"
            break
        fi
    done
fi
"$WS_CMD" -p30 >/dev/null 2>&1 || true
"$WINE_CMD" cmd /c exit 0 >/dev/null 2>&1
for i in $(seq 1 %d); do
    t0=$(date +%%s%%N)
    "$WINE_CMD" cmd /c exit 0 >/dev/null 2>&1
    t1=$(date +%%s%%N)
    echo $(( (t1 - t0) / 1000 ))
done
"$WS_CMD" -k >/dev/null 2>&1 || true
""" % warm_runs

    rc, out, _, _ = run_cmd(
        ["flatpak", "run", "--command=sh", app_id, "-c", warm_script]
    )
    warm_samples: list[float] = []
    if rc == 0:
        for line in out.splitlines():
            line = line.strip()
            if line.isdigit():
                warm_samples.append(int(line) / 1000.0)

    return {
        "cold_ms": round(statistics.median(cold_samples), 3) if cold_samples else None,
        "warm_ms": round(statistics.median(warm_samples), 3) if warm_samples else None,
        "cold_samples_ms": [round(x, 3) for x in cold_samples],
        "warm_samples_ms": [round(x, 3) for x in warm_samples],
    }


def run_flatpak_wine11(
    args: argparse.Namespace, gpu_cpp_info: dict[str, Any]
) -> dict[str, Any]:
    """Run gpu_bench.exe, wlan_test.exe, and Wine startup benchmarks inside Flatpak."""
    app_id = args.app_id
    if not flatpak_is_installed(app_id):
        return {"status": "skipped", "reason": f"Flatpak {app_id} not installed"}

    rc_ver, ver_out, _, _ = run_cmd(
        ["flatpak", "run", "--command=wine", app_id, "--version"]
    )
    wine_ver = ver_out.strip() if rc_ver == 0 else "unknown"

    result: dict[str, Any] = {
        "status": "ok",
        "app_id": app_id,
        "wine_version": wine_ver,
        "gpu": None,
        "wlan": None,
        "wlan_mock": None,
        "startup": None,
    }

    gpu_cmd = [
        "flatpak",
        "run",
        app_id,
        "--run-exe",
        "/app/share/bambuscan/tests/gpu_bench.exe",
        "--json",
    ]
    if gpu_cpp_info.get("supports_points_flag"):
        gpu_cmd.extend(["--points", str(args.points)])
    if gpu_cpp_info.get("supports_frames_flag"):
        gpu_cmd.extend(["--frames", str(args.frames)])

    rc, out, err, wall_ms = run_cmd(gpu_cmd)
    gpu_json = extract_json(out)
    if rc == 0 and gpu_json:
        gpu_json["status"] = "ok"
        gpu_json["wall_total_ms"] = round(wall_ms, 3)
        result["gpu"] = gpu_json
    else:
        result["gpu"] = {
            "status": "error",
            "returncode": rc,
            "stderr": err.strip(),
            "stdout": out.strip(),
        }

    if not args.skip_wlan:
        rc_w, _, err_w, wlan_ms = run_cmd(
            [
                "flatpak",
                "run",
                app_id,
                "--run-exe",
                "/app/share/bambuscan/tests/wlan_test.exe",
            ]
        )
        result["wlan"] = {
            "status": "ok" if rc_w == 0 else "error",
            "returncode": rc_w,
            "elapsed_ms": round(wlan_ms, 3),
        }
        if rc_w != 0:
            result["wlan"]["stderr"] = err_w.strip()

        rc_m, _, err_m, mock_ms = run_cmd(
            [
                "flatpak",
                "run",
                "--env=WLANAPI_MOCK_AP=1",
                app_id,
                "--run-exe",
                "/app/share/bambuscan/tests/wlan_test.exe",
                "--mock-ap",
            ]
        )
        result["wlan_mock"] = {
            "status": "ok" if rc_m == 0 else "error",
            "returncode": rc_m,
            "elapsed_ms": round(mock_ms, 3),
        }
        if rc_m != 0:
            result["wlan_mock"]["stderr"] = err_m.strip()
    else:
        result["wlan"] = {"status": "skipped", "reason": "--skip-wlan"}
        result["wlan_mock"] = {"status": "skipped", "reason": "--skip-wlan"}

    result["startup"] = measure_flatpak_wine_startup(app_id)
    return result


def compare_metric(
    baseline_val: float | int | None,
    candidate_val: float | int | None,
    *,
    unit: str,
    higher_is_better: bool,
) -> dict[str, Any] | None:
    if baseline_val is None or candidate_val is None:
        return None
    b = float(baseline_val)
    c = float(candidate_val)
    if b == 0.0:
        return None
    # Positive overhead_pct always represents performance cost (higher latency or lower throughput).
    if higher_is_better:
        overhead_pct = ((b - c) / b) * 100.0
    else:
        overhead_pct = ((c - b) / b) * 100.0
    return {
        "baseline": round(b, 3),
        "candidate": round(c, 3),
        "unit": unit,
        "higher_is_better": higher_is_better,
        "ratio": round(c / b, 4),
        "overhead_pct": round(overhead_pct, 2),
    }


def build_gpu_comparison(
    baseline: dict[str, Any] | None,
    candidate: dict[str, Any] | None,
    *,
    baseline_is_native: bool,
    candidate_is_native: bool,
) -> dict[str, Any]:
    if not baseline or baseline.get("status") != "ok":
        return {}
    if not candidate or candidate.get("status") != "ok":
        return {}

    out: dict[str, Any] = {}
    for canonical, nat_k, win_k, unit, higher_is_better in CORE_GPU_METRICS:
        b_key = nat_k if baseline_is_native else win_k
        c_key = nat_k if candidate_is_native else win_k
        cmp_entry = compare_metric(
            baseline.get(b_key),
            candidate.get(c_key),
            unit=unit,
            higher_is_better=higher_is_better,
        )
        if cmp_entry is not None:
            out[canonical] = cmp_entry
    return out


def build_wine_comparison(
    wine9: dict[str, Any] | None, wine11: dict[str, Any] | None
) -> dict[str, Any]:
    if not wine9 or wine9.get("status") != "ok":
        return {}
    if not wine11 or wine11.get("status") != "ok":
        return {}

    out = build_gpu_comparison(
        wine9.get("gpu"),
        wine11.get("gpu"),
        baseline_is_native=False,
        candidate_is_native=False,
    )

    w9_start = wine9.get("startup") or {}
    w11_start = wine11.get("startup") or {}
    for sk in ("cold_ms", "warm_ms"):
        c = compare_metric(
            w9_start.get(sk), w11_start.get(sk), unit="ms", higher_is_better=False
        )
        if c is not None:
            out[f"startup_{sk}"] = c

    w9_wlan = wine9.get("wlan") or {}
    w11_wlan = wine11.get("wlan") or {}
    if w9_wlan.get("status") == "ok" and w11_wlan.get("status") == "ok":
        c = compare_metric(
            w9_wlan.get("elapsed_ms"),
            w11_wlan.get("elapsed_ms"),
            unit="ms",
            higher_is_better=False,
        )
        if c is not None:
            out["wlan_test_ms"] = c

    return out


def print_summary_table(summary: dict[str, Any]) -> None:
    print("\n=== Benchmark Summary ===")
    comps = summary.get("comparisons", {})
    for title, key in (
        ("Flatpak Wine 11 vs Native CUDA", "flatpak_wine11_vs_native_cuda"),
        ("Flatpak Wine 11 vs Host Wine 9", "flatpak_wine11_vs_host_wine9"),
        ("Flatpak Native vs Host Native (Sandbox Overhead)", "flatpak_native_vs_host_native"),
    ):
        section = comps.get(key) or {}
        print(f"\n[{title}]")
        if not section:
            print("  (no overlapping metrics available)")
            continue
        for metric, vals in section.items():
            sign = "+" if vals["overhead_pct"] >= 0 else ""
            print(
                f"  {metric:20s}: base={vals['baseline']:8.3f} {vals['unit']:4s}  "
                f"cand={vals['candidate']:8.3f} {vals['unit']:4s}  "
                f"overhead={sign}{vals['overhead_pct']:.2f}% (x{vals['ratio']:.3f})"
            )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Run Native CUDA, Host Wine 9.0, and Flatpak Wine 11.0 benchmarks."
    )
    parser.add_argument(
        "--output",
        default=str(REPO_ROOT / "bench-results" / "summary.json"),
        help="Output JSON summary path (default: bench-results/summary.json)",
    )
    parser.add_argument(
        "--work-dir",
        default=str(DEFAULT_WORK_DIR),
        help="Temporary build/prefix workspace outside Git worktree (default: /tmp/subagent4-bench)",
    )
    parser.add_argument(
        "--app-id",
        default=DEFAULT_APP_ID,
        help="Flatpak application ID (default: io.github.zhujingxi.BambuScan)",
    )
    parser.add_argument(
        "--installer",
        default=str(DEFAULT_INSTALLER),
        help="Path to Bambu Scan Windows installer",
    )
    parser.add_argument(
        "--nvidia-libs-dir",
        default=None,
        help="Path to SveSop nvidia-libs v1.0.5 directory or tarball",
    )
    parser.add_argument(
        "--download-nvidia-libs",
        action="store_true",
        help="Allow downloading nvidia-libs-v1.0.5.tar.xz into work-dir if not found locally",
    )
    parser.add_argument(
        "--points",
        type=int,
        default=2000000,
        help="TSDF fusion point count per frame (default: 2000000)",
    )
    parser.add_argument(
        "--frames",
        type=int,
        default=60,
        help="TSDF fusion frame count (default: 60)",
    )
    parser.add_argument(
        "--only",
        default="native,flatpak_native,host_wine9,flatpak_wine11",
        help="Comma-separated backends to run",
    )
    parser.add_argument(
        "--skip-wlan",
        action="store_true",
        help="Skip wlan_test.exe checks",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Print final summary JSON to stdout",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    selected = {item.strip() for item in args.only.split(",") if item.strip()}
    work_dir = Path(args.work_dir)
    work_dir.mkdir(parents=True, exist_ok=True)

    gpu_cpp_info = inspect_gpu_bench_cpp(REPO_ROOT)
    eff_points = gpu_cpp_info.get("detected_points") or args.points
    eff_frames = gpu_cpp_info.get("detected_frames") or args.frames
    eff_grid = gpu_cpp_info.get("detected_grid_dim")
    if gpu_cpp_info.get("supports_points_flag"):
        eff_points = args.points
    if gpu_cpp_info.get("supports_frames_flag"):
        eff_frames = args.frames

    native_bin: Path | None = None
    if "native" in selected or "flatpak_native" in selected:
        native_bin = build_native_cuda_bench(REPO_ROOT, work_dir)

    flatpak_files = find_flatpak_files_root(args.app_id)

    native_res: dict[str, Any] = {"status": "skipped"}
    flatpak_native_res: dict[str, Any] = {"status": "skipped"}
    host_wine9_res: dict[str, Any] = {"status": "skipped"}
    flatpak_wine11_res: dict[str, Any] = {"status": "skipped"}

    if "native" in selected and native_bin:
        native_res = run_native_cuda(native_bin, eff_points, eff_frames, eff_grid)

    if "flatpak_native" in selected and native_bin:
        flatpak_native_res = run_flatpak_native_cuda(
            args.app_id, native_bin, eff_points, eff_frames, eff_grid
        )

    if "host_wine9" in selected:
        host_wine9_res = run_host_wine9(args, flatpak_files, gpu_cpp_info)

    if "flatpak_wine11" in selected:
        flatpak_wine11_res = run_flatpak_wine11(args, gpu_cpp_info)

    comparisons = {
        "flatpak_wine11_vs_native_cuda": build_gpu_comparison(
            native_res,
            flatpak_wine11_res.get("gpu"),
            baseline_is_native=True,
            candidate_is_native=False,
        ),
        "flatpak_wine11_vs_host_wine9": build_wine_comparison(
            host_wine9_res, flatpak_wine11_res
        ),
        "flatpak_native_vs_host_native": build_gpu_comparison(
            native_res,
            flatpak_native_res,
            baseline_is_native=True,
            candidate_is_native=True,
        ),
        "host_wine9_vs_native_cuda": build_gpu_comparison(
            native_res,
            host_wine9_res.get("gpu"),
            baseline_is_native=True,
            candidate_is_native=False,
        ),
    }

    summary = {
        "timestamp_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "app_id": args.app_id,
        "workload_config": {
            "points": eff_points,
            "frames": eff_frames,
            "grid_dim": eff_grid or 256,
            "gpu_bench_cpp": gpu_cpp_info,
        },
        "results": {
            "native_cuda": native_res,
            "flatpak_native_cuda": flatpak_native_res,
            "host_wine9": host_wine9_res,
            "flatpak_wine11": flatpak_wine11_res,
        },
        "comparisons": comparisons,
    }

    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print_summary_table(summary)
        print(f"\nWrote benchmark summary to {out_path}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
