<img src="assets/icon.svg" width="64" height="64" alt="">

# Bambu Scan Flatpak (`io.github.zhujingxi.BambuScan`)

Self-contained user-installable Linux Flatpak wrapper for **Bambu Scan** (`Bambu_Scan_01.00.00.50_public_win64.exe`), targeting x86-64 Linux desktop systems with NVIDIA GPUs (`nvidia-libs` CUDA/TensorRT/NVENC + OpenCL + Vulkan) and NetworkManager Wi-Fi.

## Architecture

- **Flatpak manifest**: [flatpak/io.github.zhujingxi.BambuScan.yml](flatpak/io.github.zhujingxi.BambuScan.yml) built on `org.freedesktop.Sdk//26.08` + `org.winehq.Wine//stable-26.08` (`wine-11.0`).
- **Launcher & first-run GUI importer**: [launcher/bambu-scan-launcher](launcher/bambu-scan-launcher)
  - Prompts via Zenity file chooser on first launch to import `Bambu_Scan_01.00.00.50_public_win64.exe` (`7zz` NSIS extraction, `vcredist_x64.exe` MSVC runtime DLL extraction, no manual Wine setup).
  - Installs/maintains the application cleanly on `C:\Program Files\Bambu Scan` inside `WINEPREFIX` (with a compatibility symlink from `data/bambuscan/app/Bambu Scan`) and strips leaking Linux Qt theme/Snap variables so Windows Qt 6 uses its native `QWindowsTheme` backend instead of misdetecting `/.flatpak-info` on `Z:`.
  - Enables `WINEESYNC=1`, `WINEFSYNC=1`, `CUDA_MODULE_LOADING=LAZY`, persistent CUDA JIT/GL shader caches, and `/app/etc/OpenCL/vendors/nvidia.icd`.
- **NVIDIA GPU bridge**: [bridges/nvlibs/Makefile](bridges/nvlibs/Makefile) and [bridges/nvlibs/nvidia-libs.env](bridges/nvlibs/nvidia-libs.env) bundle SveSop `nvidia-libs v1.0.5` (`nvcuda.dll`, `nvoptix.dll`, `nvcuvid.dll`, `nvencodeapi64.dll`, `nvapi64.dll`, plus `opencl=b`).
- **Wine patch**: [bridges/wine/mountmgr-disk-serial.patch](bridges/wine/mountmgr-disk-serial.patch) lets the `PhysicalDrive0` placeholder report a disk serial. It replaces the `mountmgr.sys` of the Wine base app and must be rebuilt when the base Wine version changes.
- **Wi-Fi bridge**: [bridges/wlanapi/wlanapi_pe.c](bridges/wlanapi/wlanapi_pe.c), [bridges/wlanapi/wlanapi.def](bridges/wlanapi/wlanapi.def), and [bridges/wlanapi/wifi_bridge_daemon.c](bridges/wlanapi/wifi_bridge_daemon.c) implement all 14 `wlanapi.dll` PE64 exports and async callbacks over authenticated localhost IPC to `/app/bin/bambuscan-wifi-bridge`, translating Windows WLAN profiles to Linux NetworkManager D-Bus (`settings.modify.own`, no root/Polkit prompts).
- **ICMP & `ipconfig` fixes**:
  - [bridges/netfix/libbambuscan_netfix.c](bridges/netfix/libbambuscan_netfix.c) (`LD_PRELOAD`) transparently translates unprivileged `SOCK_RAW` ICMP sockets to Linux `SOCK_DGRAM` `IPPROTO_ICMP` so scanner reachability probes work without `CAP_NET_RAW`.
  - [bridges/ipconfig/ipconfig.c](bridges/ipconfig/ipconfig.c) provides `ipconfig.exe` (`n,b`) for `ipconfig /release` during wireless switchover.

## Install

Needs x86-64 Linux with Flatpak, an NVIDIA GPU on the proprietary driver, and NetworkManager for Wi-Fi.
This repository and the Flatpak contain no Bambu Lab software; you supply the official installer.

1. Download `Bambu_Scan_01.00.00.50_public_win64.exe` from Bambu Lab and keep it in `Downloads`, `Documents` or `Desktop` (the only folders the sandbox can read).
2. Download `io.github.zhujingxi.BambuScan.flatpak` from the [latest release](https://github.com/Zhujingxi/bambus1-flatpack/releases/latest) and install it. It fetches the freedesktop 26.08 runtime from Flathub:
   ```bash
   flatpak install --user ./io.github.zhujingxi.BambuScan.flatpak
   ```
3. Start **Bambu Scan (unofficial)** from the application menu, or run `flatpak run io.github.zhujingxi.BambuScan`. On first launch a wizard asks for the installer from step 1 and imports it (about 20 s, 2.3 GB on disk).
4. Switch the scanner on and connect to it from the app's device card. The app joins the scanner's Wi-Fi hotspot through NetworkManager and offers the bundled firmware update if the scanner needs it.

Projects are saved to `~/Documents/BambuScan/Projects` (`D:\BambuScan\Projects` inside the app).

```bash
# Check runtime dependencies (Wine, NVIDIA libs, CUDA, OpenCL, Vulkan, bridges)
flatpak run io.github.zhujingxi.BambuScan --verify-env

# Import the installer without the wizard
flatpak run --filesystem=/path/to:ro io.github.zhujingxi.BambuScan --install-installer /path/to/Bambu_Scan_01.00.00.50_public_win64.exe

# Remove the app and its data
flatpak uninstall --user --delete-data io.github.zhujingxi.BambuScan
```

## Build

```bash
# Build, install for the current user and export the single-file bundle
./scripts/build-flatpak.sh --bundle
```

## Verification (`scripts/verify-flatpak.sh`)

Verified on **Linux x86-64** with **NVIDIA GeForce RTX 5060 Ti** (`compute_capability 12.0`, driver `595.99.02`, CUDA `13020`):

- **`22 / 22` checks passed (`FAIL=0`, `SKIP=0`)** via `./scripts/verify-flatpak.sh --installer <path to installer>`, on a build made from a clean checkout:
  - Flatpak metadata, XDG desktop validation, `--verify-env`, non-interactive installer import (`01.00.00.50`), firmware & DLL payloads under `C:\Program Files\Bambu Scan` and `system32`.
  - GPU verification (`tests/gpu/gpu_verify.cpp`): CUDA 12, TensorRT 10 (`nvinfer_10.dll` inference on `G2/image_HQ.model`), CUDA–OpenGL interop, OpenCL 3.0, and Vulkan `1.4` on RTX 5060 Ti.
  - Wi-Fi & network verification (`tests/wlan/wlan_test.c`, `tests/wlan/icmp_test.c`, `ipconfig /release`): live NetworkManager interface/scan/profile round-trip + mock AP state machine + unprivileged ICMP ping + `ipconfig /release` (`exit 0`).
  - Scanner prerequisites: own hostname resolves to NIC addresses, `D:` maps the Documents folder, soft license activation does not fail at startup.
  - Live GUI launch: visible Qt splash & main application startup (`AppWinHome3dEvok`, `AppWinMain3dEvok`, `3840x1990` OpenGL viewport on RTX 5060 Ti, `h264_nvenc` encoder open, `WirelessConnectFlowController` active, zero page faults).
- **Live Bambu S1 (2026-11-28, Wi-Fi hotspot)**: discovery, control channel, bundled firmware update `01.00.07.00 -> 01.01.00.00` and live camera video work. Two fixes were needed: `libbambuscan_netfix.so` now resolves the machine's own hostname to its NIC addresses (the SDK builds its UDP discovery sockets from that lookup, and `/etc/hosts` gives only `127.0.1.1`), and the installer's `$APPDATA` payload goes to `C:\ProgramData\BambuScan` (where the app looks for firmware).
- **Project folder**: Wine exposes `Documents` as a symlink, which Windows volume APIs see as a mount point with no volume information (`GetVolumeInformationW` fails with error 144), so "New project" showed "Unable to retrieve disk information". The launcher maps `D:` to the host Documents folder and sets the Documents shell folder to `D:\`, and seeds the app's config with `D:\BambuScan\Projects` (`~/Documents/BambuScan/Projects`) before its first run, because the app builds its default from `%USERPROFILE%\Documents` and ignores the shell folder. Saving or exporting into `Desktop` or `Downloads` (still symlinks) is untested.
- **Soft license (calibration, fusion, meshing)**: `Superdog.dll` self-issues a machine-bound license at startup and needs three of four identifiers (CPU name, SMBIOS system UUID, baseboard serial, system disk serial); stock Wine in the sandbox supplies none, giving `ActivateSoftLicenseLocal ... error code: 13` and a calibration stuck at 0/12. The launcher now links `/var/lib/dbus/machine-id` (Wine derives the UUID and board serial from it) and writes the real serial of the disk holding the prefix to `C:\.windows-disk-serial`, which a one-function patch to Wine `mountmgr.sys` ([bridges/wine/mountmgr-disk-serial.patch](bridges/wine/mountmgr-disk-serial.patch), built by the `wine-mountmgr` manifest module against Wine 11.0) reports for `PhysicalDrive0`. Device calibration then completes 12/12. The license check itself is untouched. USB connection is untested.

## Multi-Runtime Benchmarks (`bench-results/summary.json`)

Generated via `./scripts/run-benchmarks.py --download-nvidia-libs` on **RTX 5060 Ti** (`2,000,000` points, `60` frames, `256^3` TSDF grid, `64 MiB` pinned transfers, `1,000` kernel launches, `30` TensorRT runs):

| Metric | Native Linux CUDA | Flatpak Native CUDA | Host Wine 9.0 + SveSop | Flatpak Wine 11.0 + SveSop |
| --- | ---: | ---: | ---: | ---: |
| CUDA / Runtime Init | 290.785 ms | 256.983 ms | 368.629 ms | 194.453 ms |
| H2D Pinned Bandwidth | 7.768 GB/s | 9.069 GB/s | 8.741 GB/s | 8.446 GB/s |
| D2H Pinned Bandwidth | 8.521 GB/s | 8.872 GB/s | 9.200 GB/s | 9.264 GB/s |
| Kernel Launch Latency | 1.940 us | 1.539 us | 1.644 us | 1.547 us |
| TSDF Fusion (60f, 256^3) | 624.238 ms | 627.053 ms | 623.198 ms | 615.911 ms |
| TensorRT 10 SR (`G2/image_HQ`) | — | — | 6.115 ms | 8.117 ms |
| CUDA–OpenGL Interop | — | — | 5.800 us | 10.600 us |
| Wine Cold Spawn (`cmd`) | — | — | 2690.137 ms | 4306.127 ms |
| Wine Warm Spawn (`cmd`) | — | — | 2743.878 ms | 97.641 ms |
| WLAN API Test Suite | — | — | 6763.969 ms | 8313.482 ms |
