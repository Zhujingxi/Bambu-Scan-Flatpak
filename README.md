# Bambu Scan for Linux (unofficial Flatpak)

Run Bambu Lab's Windows-only **Bambu Scan** 3D scanner software on Linux. The Flatpak contains Wine, an NVIDIA GPU bridge and a Wi-Fi bridge, so the scanner connects, calibrates and scans the way it does on Windows.

> [!WARNING]
> **This is an unofficial community project. It is not affiliated with, endorsed by or supported by Bambu Lab.**
> Don't report problems with this Flatpak to Bambu Lab support. Open an [issue here](https://github.com/Zhujingxi/Bambu-Scan-Flatpak/issues) instead.

This repository contains **no Bambu Lab software**. You download the official Windows installer yourself and the app imports it on first launch.

## What works

Tested with Bambu Scan `01.00.00.50` and a Bambu S1 over USB 3.0 and Wi-Fi, on an RTX 5060 Ti.

| Feature | Status |
| --- | --- |
| Connecting over USB 3.0 or the scanner's Wi-Fi hotspot, firmware update, live camera | ✅ |
| Calibration, fusion and meshing (CUDA, TensorRT, OpenCL, Vulkan, NVENC) | ✅ |
| Bambu Lab account login via browser redirect (`bambu-scan://`) | ✅ |
| Saving projects to `Documents`, `Desktop` or `Downloads` | ✅ |
| AMD or Intel GPUs | ❌ not supported |

## Requirements

- x86-64 Linux with [Flatpak](https://flatpak.org/setup/) and Flathub
- An **NVIDIA GPU on the proprietary driver**
- **NetworkManager** for Wi-Fi (most desktop distros use it)
- About 2.3 GB of free disk space

## Install

1. Download `Bambu_Scan_01.00.00.50_public_win64.exe` from Bambu Lab into `~/Downloads`, `~/Documents` or `~/Desktop` (the only folders the sandbox can read).
2. Download `io.github.zhujingxi.BambuScan.flatpak` from the [latest release](https://github.com/Zhujingxi/Bambu-Scan-Flatpak/releases/latest) and install it:
   ```bash
   flatpak install --user ./io.github.zhujingxi.BambuScan.flatpak
   ```
3. Open **Bambu Scan (unofficial)** from the application menu. On first launch a wizard asks for the installer and imports it (about 20 seconds).
4. Switch the scanner on. Plug it in with a USB 3.0 cable (it connects automatically), or connect over Wi-Fi from the app's device card.

For USB, install the udev rule once so your user can access the scanner:

```bash
flatpak run io.github.zhujingxi.BambuScan --print-udev-rules | sudo tee /etc/udev/rules.d/70-bambuscan.rules >/dev/null
sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=usb --attr-match=idVendor=39ed --attr-match=idProduct=0004
```

Projects are saved to `~/Documents/BambuScan/Projects` (`D:\BambuScan\Projects` inside the app).

## Usage

Normally you just open **Bambu Scan (unofficial)** from the application menu. The commands below are for checking and maintaining the app.

### Check that everything works

Prints the status of Wine, the NVIDIA libraries, CUDA, OpenCL, Vulkan, USB and the Wi-Fi bridge.

```bash
flatpak run io.github.zhujingxi.BambuScan --verify-env
```

### Import an installer from another folder

The wizard only sees `Downloads`, `Documents` and `Desktop`. For any other folder, give the app read-only access with `--filesystem` (replace `~/Software` with your folder):

```bash
flatpak run --filesystem=~/Software:ro io.github.zhujingxi.BambuScan \
  --install-installer ~/Software/Bambu_Scan_01.00.00.50_public_win64.exe
```

### Import again

Opens the setup wizard again, for example to repair a broken import.

```bash
flatpak run io.github.zhujingxi.BambuScan --reinstall
```

### Uninstall

Removes the app and its data. Your projects in `~/Documents/BambuScan` are kept.

```bash
flatpak uninstall --user --delete-data io.github.zhujingxi.BambuScan
```

## Common problems

Run `--verify-env` first. Logs are in `~/.var/app/io.github.zhujingxi.BambuScan/.local/state/bambuscan/`.

| Problem | Fix |
| --- | --- |
| The file picker can't find the installer | Move it into `Downloads`, `Documents` or `Desktop`, or [import it from another folder](#import-an-installer-from-another-folder). |
| CUDA, OpenCL or Vulkan shows as missing | Run `flatpak update`. This usually happens after an NVIDIA driver update. |
| Calibration is stuck at 0/12 | Your disk serial wasn't found. See [below](#calibration-stuck-at-012). |
| The scanner isn't found over USB | Install the [udev rule](#install), then unplug and replug the scanner. |
| The scanner isn't found over Wi-Fi, or Wi-Fi won't connect | Make sure `nmcli device` doesn't list your Wi-Fi adapter as `unmanaged`, then check `wifi-bridge.log`. |
| Internet drops while connected to the scanner | This is expected: your Wi-Fi is joined to the scanner's hotspot. Use a wired connection if you need both. |

### Calibration stuck at 0/12

The soft license needs your disk's serial number. The launcher can't find it on **btrfs**, **LVM** or **LUKS-encrypted** disks. Write it yourself (replace `/dev/nvme0n1` with your system disk), then restart the app:

```bash
lsblk -dno SERIAL /dev/nvme0n1 > ~/.var/app/io.github.zhujingxi.BambuScan/data/wineprefix/drive_c/.windows-disk-serial
```

## Build from source

You need `flatpak-builder` and, from Flathub, `org.freedesktop.Sdk//26.08` with the `mingw-w64` extension and `org.winehq.Wine//stable-26.08`.

```bash
# Build, install for the current user and export a .flatpak bundle
./scripts/build-flatpak.sh --bundle

# Run the end-to-end checks (metadata, import, GPU, Wi-Fi, USB, live GUI launch)
./scripts/verify-flatpak.sh --installer ~/Downloads/Bambu_Scan_01.00.00.50_public_win64.exe
```

The Wi-Fi checks use your real wireless adapter and can disconnect you from the scanner.

To publish a release, add a `<release version="X">` entry to the [metainfo](flatpak/io.github.zhujingxi.BambuScan.metainfo.xml), then push the tag `vX`. The [Release workflow](.github/workflows/release.yml) builds the bundle and attaches it to a new GitHub release.

## What this repo does

Bambu Scan doesn't work with the scanner under plain Wine. This repo fixes each problem:

| Problem under Wine | What this repo does | Code |
| --- | --- | --- |
| Setting up Wine and the app by hand | A first-run wizard imports the official installer into a ready Wine setup | [`launcher/`](launcher/bambu-scan-launcher) |
| No GPU: CUDA, TensorRT and NVENC don't work | Bundles SveSop [nvidia-libs](https://github.com/SveSop/nvidia-libs) and sets up OpenCL and Vulkan | [`bridges/nvlibs/`](bridges/nvlibs/) |
| The app can't control Wi-Fi to join the scanner's hotspot | A replacement `wlanapi.dll` that drives NetworkManager, with no root needed | [`bridges/wlanapi/`](bridges/wlanapi/) |
| Wine has no working USB 3.0 support for the scanner | A Wine patch adds a virtual USB 3.0 hub and WinUSB transfers, plus a udev rule for user access | [`bridges/wine/`](bridges/wine/winusb-support.patch), [`flatpak/70-bambuscan.rules`](flatpak/70-bambuscan.rules) |
| The scanner isn't discovered or can't be pinged | Resolves the hostname to the real network addresses and allows ping without root | [`bridges/netfix/`](bridges/netfix/), [`bridges/ipconfig/`](bridges/ipconfig/) |
| The firmware update isn't found | Puts the installer's firmware where the app looks for it | [`launcher/`](launcher/bambu-scan-launcher) |
| New project fails with "Unable to retrieve disk information" | Maps `~/Documents` to drive `D:` | [`launcher/`](launcher/bambu-scan-launcher) |
| Calibration is stuck at 0/12 because the soft license can't activate | Gives Wine the machine ID and disk serial the license needs. The license check itself is not changed. | [`bridges/wine/`](bridges/wine/mountmgr-disk-serial.patch), [`launcher/`](launcher/bambu-scan-launcher) |
| Account login redirects (`bambu-scan://`) from the browser | Registers the `bambu-scan://` URI handler and forwards secondary Flatpak launches to the active session without shutting down Wine | [`flatpak/`](flatpak/io.github.zhujingxi.BambuScan.desktop), [`launcher/`](launcher/bambu-scan-launcher) |

The Wine patches must be rebuilt when the Wine base version changes.

## License

The code in this repository is [MIT licensed](LICENSE). Bambu Scan is proprietary software owned by Bambu Lab and is not included here. Bundled third-party components (Wine, nvidia-libs) keep their own licenses.
