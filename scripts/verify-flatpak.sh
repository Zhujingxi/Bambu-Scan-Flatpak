#!/usr/bin/env bash
#
# verify-flatpak.sh - End-to-end verification suite for io.github.zhujingxi.BambuScan Flatpak.
#
# Validates:
#   1. Flatpak user install metadata & desktop entry (desktop-file-validate) + --verify-env
#   2. Installer import (--install-installer) & extracted payload under ~/.var/app/io.github.zhujingxi.BambuScan/data
#   3. GPU verification (gpu_verify.exe: CUDA 12, TensorRT 10, CUDA-GL interop, OpenCL 3.0, Vulkan)
#   4. Network / Wi-Fi tests (wlan_test.exe live wlo1 + WLANAPI_MOCK_AP=1, icmp_test.exe, ipconfig /release)
#   5. Live GUI launch of Bambu Scan.exe on DISPLAY=:0, window & log verification, clean teardown

set -uo pipefail

APP_ID="io.github.zhujingxi.BambuScan"
INSTALLER_PATH="${HOME}/Downloads/Bambu_Scan_01.00.00.50_public_win64.exe"
SKIP_INSTALL=0
SKIP_GUI=0
VERBOSE=0
GUI_TIMEOUT=20
LOG_DIR="/tmp/subagent4-bench/verify-logs"

usage() {
    cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Options:
  --skip-install         Skip --install-installer step (still checks extracted payload)
  --skip-gui             Skip live GUI launch verification
  --installer <path>     Path to Bambu Scan Windows installer
  --app-id <id>          Flatpak application ID (default: io.github.zhujingxi.BambuScan)
  --gui-timeout <sec>    Seconds to wait for Bambu Scan GUI window/logs (default: 20)
  --log-dir <dir>        Directory for verification logs (default: /tmp/subagent4-bench/verify-logs)
  -v, --verbose          Print full output of each check
  -h, --help             Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --skip-install)
            SKIP_INSTALL=1
            shift
            ;;
        --skip-gui)
            SKIP_GUI=1
            shift
            ;;
        --installer)
            INSTALLER_PATH="${2:?missing argument for --installer}"
            shift 2
            ;;
        --app-id)
            APP_ID="${2:?missing argument for --app-id}"
            shift 2
            ;;
        --gui-timeout)
            GUI_TIMEOUT="${2:?missing argument for --gui-timeout}"
            shift 2
            ;;
        --log-dir)
            LOG_DIR="${2:?missing argument for --log-dir}"
            shift 2
            ;;
        -v|--verbose)
            VERBOSE=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

mkdir -p "$LOG_DIR"

DATA_DIR="${HOME}/.var/app/${APP_ID}/data"
DESKTOP_FILE="${HOME}/.local/share/flatpak/exports/share/applications/${APP_ID}.desktop"

PASS_COUNT=0
FAIL_COUNT=0
SKIP_COUNT=0
declare -a RESULTS=()

GUI_PID=""
cleanup() {
    if [[ -n "${GUI_PID}" ]] && kill -0 "${GUI_PID}" 2>/dev/null; then
        flatpak kill "${APP_ID}" >/dev/null 2>&1 || true
        kill "${GUI_PID}" >/dev/null 2>&1 || true
        wait "${GUI_PID}" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

record_result() {
    local status="$1"
    local name="$2"
    local detail="$3"
    RESULTS+=("${status}|${name}|${detail}")
    case "$status" in
        PASS)
            PASS_COUNT=$((PASS_COUNT + 1))
            printf '[PASS] %s — %s\n' "$name" "$detail"
            ;;
        FAIL)
            FAIL_COUNT=$((FAIL_COUNT + 1))
            printf '[FAIL] %s — %s\n' "$name" "$detail"
            ;;
        SKIP)
            SKIP_COUNT=$((SKIP_COUNT + 1))
            printf '[SKIP] %s — %s\n' "$name" "$detail"
            ;;
    esac
}

run_logged_cmd() {
    local log_file="$1"
    shift
    local rc=0
    "$@" >"$log_file" 2>&1 || rc=$?
    if [[ "$VERBOSE" -eq 1 ]]; then
        cat "$log_file"
    fi
    return "$rc"
}

find_payload_file() {
    local root="$1"
    local pattern="$2"
    local app_files="${HOME}/.local/share/flatpak/app/${APP_ID}/current/active/files"
    if [[ ! -d "$root" ]]; then
        return 1
    fi
    local candidate target resolved
    while IFS= read -r candidate; do
        if [[ -L "$candidate" ]]; then
            target="$(readlink "$candidate" 2>/dev/null || true)"
            if [[ "$target" == /app/* && -d "$app_files" ]]; then
                resolved="${app_files}/${target#/app/}"
                if [[ -e "$resolved" ]]; then
                    printf '%s\n' "$candidate"
                    return 0
                fi
            elif [[ -e "$candidate" ]]; then
                printf '%s\n' "$candidate"
                return 0
            fi
        elif [[ -f "$candidate" ]]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done < <(find -L "$root" -maxdepth 8 \( -type f -o -type l \) -iname "$pattern" 2>/dev/null)
    return 1
}

echo "=== Verifying Flatpak ${APP_ID} ==="
echo "Logs: ${LOG_DIR}"
echo ""

# ---------------------------------------------------------------------------
# 1. Flatpak metadata, desktop entry validation, and --verify-env
# ---------------------------------------------------------------------------
INFO_LOG="${LOG_DIR}/01_flatpak_info.log"
if run_logged_cmd "$INFO_LOG" flatpak --user info "$APP_ID"; then
    VERSION_LINE="$(grep -E '^(Version|Branch|Commit):' "$INFO_LOG" | tr '\n' ' ' | sed 's/[[:space:]]\+/ /g')"
    record_result "PASS" "flatpak_info" "${VERSION_LINE:-installed}"
else
    record_result "FAIL" "flatpak_info" "flatpak --user info ${APP_ID} failed (see ${INFO_LOG})"
fi

DESKTOP_LOG="${LOG_DIR}/01_desktop_validate.log"
if [[ -f "$DESKTOP_FILE" ]]; then
    if command -v desktop-file-validate >/dev/null 2>&1; then
        if run_logged_cmd "$DESKTOP_LOG" desktop-file-validate "$DESKTOP_FILE"; then
            record_result "PASS" "desktop_entry" "valid (${DESKTOP_FILE})"
        else
            record_result "FAIL" "desktop_entry" "desktop-file-validate failed (see ${DESKTOP_LOG})"
        fi
    else
        record_result "FAIL" "desktop_entry" "desktop-file-validate command not found"
    fi
else
    record_result "FAIL" "desktop_entry" "missing ${DESKTOP_FILE}"
fi

VERIFY_ENV_LOG="${LOG_DIR}/01_verify_env.log"
if run_logged_cmd "$VERIFY_ENV_LOG" flatpak run "$APP_ID" --verify-env; then
    record_result "PASS" "launcher_verify_env" "--verify-env exited 0"
else
    record_result "FAIL" "launcher_verify_env" "--verify-env failed (see ${VERIFY_ENV_LOG})"
fi

# ---------------------------------------------------------------------------
# 2. Installer import & extracted Wine/payload files
# ---------------------------------------------------------------------------
INSTALL_LOG="${LOG_DIR}/02_install_installer.log"
if [[ "$SKIP_INSTALL" -eq 1 ]]; then
    record_result "SKIP" "installer_import" "skipped via --skip-install"
else
    if [[ ! -f "$INSTALLER_PATH" ]]; then
        record_result "FAIL" "installer_import" "installer not found at ${INSTALLER_PATH}"
    else
        INSTALLER_DIR="$(dirname "$INSTALLER_PATH")"
        if run_logged_cmd "$INSTALL_LOG" \
            flatpak run --filesystem="${INSTALLER_DIR}:ro" "$APP_ID" --install-installer "$INSTALLER_PATH"; then
            record_result "PASS" "installer_import" "imported ${INSTALLER_PATH}"
        else
            record_result "FAIL" "installer_import" "--install-installer failed (see ${INSTALL_LOG})"
        fi
    fi
fi

# Check extracted files inside ~/.var/app/io.github.zhujingxi.BambuScan/data
if [[ -d "$DATA_DIR" ]]; then
    C_EXE_PATH="$DATA_DIR/wineprefix/drive_c/Program Files/Bambu Scan/Bambu Scan.exe"
    if [[ -f "$C_EXE_PATH" ]]; then
        EXE_PATH="$C_EXE_PATH"
    elif ! EXE_PATH="$(find -L "$DATA_DIR/bambuscan" -maxdepth 6 -type f -iname "Bambu Scan.exe" 2>/dev/null | head -n 1)" || [[ -z "$EXE_PATH" ]]; then
        EXE_PATH="$(find_payload_file "$DATA_DIR/bambuscan" "Bambu Scan.exe" || true)"
    fi
    if [[ -n "$EXE_PATH" ]]; then
        record_result "PASS" "payload_exe" "found ${EXE_PATH}"
    else
        record_result "FAIL" "payload_exe" "Bambu Scan.exe missing under ${DATA_DIR}"
    fi

    FW_ZIP="$(find "$DATA_DIR/wineprefix/drive_c/ProgramData" -maxdepth 4 -type f -path '*/BambuScan/Firmware/1.1.0.0/*.zip' -size +0c 2>/dev/null | head -n 1 || true)"
    if [[ -n "$FW_ZIP" ]]; then
        FW_COUNT="$(find "$DATA_DIR/wineprefix/drive_c/ProgramData" -maxdepth 4 -type f -path '*/BambuScan/Firmware/1.1.0.0/*.zip' -size +0c 2>/dev/null | wc -l | tr -d ' ')"
        record_result "PASS" "payload_firmware" "found ${FW_COUNT} firmware zip(s), e.g. ${FW_ZIP}"
    else
        record_result "FAIL" "payload_firmware" "no Firmware/1.1.0.0/*.zip found under ${DATA_DIR}/wineprefix/drive_c/ProgramData"
    fi

    # Projects under the symlinked Documents folder fail with "Unable to retrieve disk information"; D: must map it.
    DOCS_LINK="$(find "$DATA_DIR/wineprefix/drive_c/users" -maxdepth 2 -name Documents -type l 2>/dev/null | head -n 1 || true)"
    if [[ -z "$DOCS_LINK" || "$(readlink -f "$DOCS_LINK")" == "$(readlink -f "$DATA_DIR/wineprefix/dosdevices/d:")" ]]; then
        record_result "PASS" "documents_drive" "D: maps the Documents folder (or Documents is not a symlink)"
    else
        record_result "FAIL" "documents_drive" "dosdevices/d: does not point at $(readlink -f "$DOCS_LINK")"
    fi
    if grep -qs 'DefaultProjectSaveDir.*users.*Documents' "$DATA_DIR"/wineprefix/drive_c/users/*/AppData/Local/BambuScan/Data/BambuScan.conf; then
        record_result "FAIL" "project_dir" "default project folder is under the symlinked Documents path"
    else
        record_result "PASS" "project_dir" "default project folder is not under the symlinked Documents path"
    fi

    for dll in msvcp140.dll vcomp140.dll wlanapi.dll ipconfig.exe; do
        FOUND_PATH="$(find_payload_file "$DATA_DIR/wineprefix/drive_c/windows/system32" "$dll" || true)"
        if [[ -n "$FOUND_PATH" ]]; then
            record_result "PASS" "payload_${dll}" "found ${FOUND_PATH}"
        else
            record_result "FAIL" "payload_${dll}" "${dll} missing or broken symlink under ${DATA_DIR}"
        fi
    done
else
    record_result "FAIL" "payload_data_dir" "missing ${DATA_DIR}"
fi

# ---------------------------------------------------------------------------
# 3. GPU verification (gpu_verify.exe)
# ---------------------------------------------------------------------------
GPU_LOG="${LOG_DIR}/03_gpu_verify.log"
if run_logged_cmd "$GPU_LOG" \
    flatpak run "$APP_ID" --run-exe /app/share/bambuscan/tests/gpu_verify.exe; then
    SUMMARY_FLAGS=()
    grep -qi 'cuda' "$GPU_LOG" && SUMMARY_FLAGS+=("CUDA")
    grep -qiE 'tensorrt|nvinfer' "$GPU_LOG" && SUMMARY_FLAGS+=("TensorRT")
    grep -qiE 'interop|opengl' "$GPU_LOG" && SUMMARY_FLAGS+=("CUDA-GL")
    grep -qi 'opencl' "$GPU_LOG" && SUMMARY_FLAGS+=("OpenCL")
    grep -qi 'vulkan' "$GPU_LOG" && SUMMARY_FLAGS+=("Vulkan")
    grep -qi '5060' "$GPU_LOG" && SUMMARY_FLAGS+=("RTX 5060 Ti")
    if grep -qiE '\bFAIL\b' "$GPU_LOG"; then
        record_result "FAIL" "gpu_verify" "gpu_verify.exe reported FAIL lines despite exit 0 (see ${GPU_LOG})"
    else
        record_result "PASS" "gpu_verify" "passed (${SUMMARY_FLAGS[*]:-exit 0}; log: ${GPU_LOG})"
    fi
else
    record_result "FAIL" "gpu_verify" "gpu_verify.exe exited non-zero (see ${GPU_LOG})"
fi

# ---------------------------------------------------------------------------
# 4. Wi-Fi, Mock AP, ICMP, and ipconfig /release tests
# ---------------------------------------------------------------------------
WLAN_LIVE_LOG="${LOG_DIR}/04_wlan_live.log"
if run_logged_cmd "$WLAN_LIVE_LOG" \
    flatpak run "$APP_ID" --run-exe /app/share/bambuscan/tests/wlan_test.exe; then
    record_result "PASS" "wlan_live_test" "wlan_test.exe passed (see ${WLAN_LIVE_LOG})"
else
    record_result "FAIL" "wlan_live_test" "wlan_test.exe failed (see ${WLAN_LIVE_LOG})"
fi

WLAN_MOCK_LOG="${LOG_DIR}/04_wlan_mock_ap.log"
if run_logged_cmd "$WLAN_MOCK_LOG" \
    flatpak run --env=WLANAPI_MOCK_AP=1 "$APP_ID" \
    --run-exe /app/share/bambuscan/tests/wlan_test.exe --mock-ap; then
    record_result "PASS" "wlan_mock_ap_test" "WLANAPI_MOCK_AP=1 --mock-ap passed (see ${WLAN_MOCK_LOG})"
else
    record_result "FAIL" "wlan_mock_ap_test" "WLANAPI_MOCK_AP=1 --mock-ap failed (see ${WLAN_MOCK_LOG})"
fi

ICMP_LOG="${LOG_DIR}/04_icmp_test.log"
if run_logged_cmd "$ICMP_LOG" \
    flatpak run "$APP_ID" --run-exe /app/share/bambuscan/tests/icmp_test.exe; then
    record_result "PASS" "icmp_test" "icmp_test.exe passed (see ${ICMP_LOG})"
else
    record_result "FAIL" "icmp_test" "icmp_test.exe failed (see ${ICMP_LOG})"
fi

# The scanner SDK finds NICs by resolving the machine's own hostname; loopback-only means no discovery.
HOSTADDR_LOG="${LOG_DIR}/04_hostname_addrs.log"
if run_logged_cmd "$HOSTADDR_LOG" flatpak run --command=sh "$APP_ID" -c \
    'LD_PRELOAD=/app/lib/bambuscan/libbambuscan_netfix.so getent ahostsv4 "$(hostname)"' &&
    grep -qvE '^127\.|^$' "$HOSTADDR_LOG"; then
    record_result "PASS" "hostname_addrs" "own hostname resolves to NIC addresses (see ${HOSTADDR_LOG})"
else
    record_result "FAIL" "hostname_addrs" "own hostname resolves to loopback only (see ${HOSTADDR_LOG})"
fi

IPCONFIG_LOG="${LOG_DIR}/04_ipconfig_release.log"
if run_logged_cmd "$IPCONFIG_LOG" \
    flatpak run "$APP_ID" --run-exe ipconfig /release; then
    record_result "PASS" "ipconfig_release" "ipconfig /release exited 0 (see ${IPCONFIG_LOG})"
else
    record_result "FAIL" "ipconfig_release" "ipconfig /release failed (see ${IPCONFIG_LOG})"
fi

USB_LOG="${LOG_DIR}/04_usb_test.log"
if run_logged_cmd "$USB_LOG" \
    flatpak run "$APP_ID" --run-exe /app/share/bambuscan/tests/usb_test.exe; then
    record_result "PASS" "usb_winusb_test" "usb_test.exe passed (see ${USB_LOG})"
else
    record_result "FAIL" "usb_winusb_test" "usb_test.exe failed (see ${USB_LOG})"
fi

# ---------------------------------------------------------------------------
# 5. Live GUI launch check of Bambu Scan.exe
# ---------------------------------------------------------------------------
GUI_LOG="${LOG_DIR}/05_gui_stdout.log"
if [[ "$SKIP_GUI" -eq 1 ]]; then
    record_result "SKIP" "gui_live_launch" "skipped via --skip-gui"
else
    export DISPLAY="${DISPLAY:-:0}"
    if ! command -v xwininfo >/dev/null 2>&1 || ! xwininfo -root >/dev/null 2>&1; then
        record_result "FAIL" "gui_live_launch" "X11 display ${DISPLAY} is unavailable or xwininfo missing"
    else
        MARKER_FILE="${LOG_DIR}/.gui_launch_marker"
        touch "$MARKER_FILE"

        # Ensure no stale instance is already running
        flatpak kill "$APP_ID" >/dev/null 2>&1 || true
        sleep 1

        flatpak run --env="DISPLAY=${DISPLAY}" "$APP_ID" >"$GUI_LOG" 2>&1 &
        GUI_PID=$!

        WIN_FOUND=0
        WIN_INFO=""
        WIN_ID=""
        ALIVE_SECONDS=0
        PROC_SEEN=0

        for ((sec = 1; sec <= GUI_TIMEOUT; sec++)); do
            sleep 1
            if ! kill -0 "$GUI_PID" 2>/dev/null; then
                break
            fi
            ALIVE_SECONDS="$sec"

            if pgrep -fa "Bambu Scan\.exe" >/dev/null 2>&1; then
                PROC_SEEN=1
            fi

            WIN_TREE="$(xwininfo -root -tree 2>/dev/null || true)"
            CAND_LINES="$(printf '%s\n' "$WIN_TREE" | grep -i '"bambu scan\.exe"' | grep -viE 'Default IME|WineD3D' || true)"
            if [[ -n "$CAND_LINES" ]]; then
                while IFS= read -r cand_line; do
                    [[ -z "$cand_line" ]] && continue
                    cand_id="$(printf '%s\n' "$cand_line" | sed -n 's/^[[:space:]]*\(0x[0-9a-fA-F]\+\).*/\1/p')"
                    [[ -z "$cand_id" ]] && continue
                    cand_geom="$(printf '%s\n' "$cand_line" | grep -oE '[0-9]{1,5}x[0-9]{1,5}\+' | head -n 1 | tr -d '+' || true)"
                    [[ -z "$cand_geom" ]] && continue
                    cand_w="${cand_geom%x*}"
                    cand_h="${cand_geom#*x}"
                    if (( cand_w < 600 || cand_h < 400 )); then
                        continue
                    fi
                    cand_xinfo="$(xwininfo -id "$cand_id" 2>/dev/null || true)"
                    if printf '%s\n' "$cand_xinfo" | grep -q 'Map State: IsViewable'; then
                        WIN_FOUND=1
                        WIN_INFO="$cand_line"
                        WIN_ID="$cand_id"
                        break
                    fi
                done <<< "$CAND_LINES"
            fi
            if [[ "$WIN_FOUND" -eq 1 ]]; then
                # Wait up to 8s for WirelessConnectFlowController / Start Up Page Hide + 2s settle
                for extra in $(seq 1 8); do
                    sleep 1
                    ALIVE_SECONDS=$((sec + extra))
                    if grep -qiE 'WirelessConnectFlowController|Start Up Page Hide' "$GUI_LOG" 2>/dev/null; then
                        sleep 2
                        ALIVE_SECONDS=$((ALIVE_SECONDS + 2))
                        break
                    fi
                done
                break
            fi
        done

        # Capture window dump / screenshot if window opened
        if [[ -n "$WIN_ID" ]]; then
            xwininfo -id "$WIN_ID" >"${LOG_DIR}/05_gui_xwininfo.txt" 2>&1 || true
            if command -v xwd >/dev/null 2>&1; then
                xwd -id "$WIN_ID" -silent -out "${LOG_DIR}/05_gui_window.xwd" 2>/dev/null || true
            fi
            if [[ -s "${LOG_DIR}/05_gui_window.xwd" ]] && command -v ffmpeg >/dev/null 2>&1; then
                ffmpeg -y -loglevel error -i "${LOG_DIR}/05_gui_window.xwd" -frames:v 1 "${LOG_DIR}/05_gui_screenshot.png" || true
            fi
        fi

        # Clean termination
        if kill -0 "$GUI_PID" 2>/dev/null; then
            if command -v wmctrl >/dev/null 2>&1; then
                if [[ -n "$WIN_ID" ]]; then
                    wmctrl -ic "$WIN_ID" >/dev/null 2>&1 || true
                else
                    wmctrl -c "Bambu Scan" >/dev/null 2>&1 || true
                fi
                sleep 1
            fi
            flatpak kill "$APP_ID" >/dev/null 2>&1 || true
            for _ in 1 2 3 4 5; do
                if ! kill -0 "$GUI_PID" 2>/dev/null; then
                    break
                fi
                sleep 1
            done
            if kill -0 "$GUI_PID" 2>/dev/null; then
                kill -9 "$GUI_PID" >/dev/null 2>&1 || true
            fi
            wait "$GUI_PID" >/dev/null 2>&1 || true
            GUI_CLEAN_EXIT=1
        else
            wait "$GUI_PID" >/dev/null 2>&1 || true
            GUI_CLEAN_EXIT=0
        fi
        GUI_PID=""

        # Inspect recently written Bambu Scan & launcher logs + stdout (avoid dosdevices/ symlinks)
        APP_ROOT_DIR="${HOME}/.var/app/${APP_ID}"
        RECENT_LOGS="$(find "${APP_ROOT_DIR}/data/bambuscan" "${APP_ROOT_DIR}/data/wineprefix/drive_c" "${APP_ROOT_DIR}/state" "${APP_ROOT_DIR}/cache" -type f \( -iname '*.log' -o -iname '*.txt' \) -newer "$MARKER_FILE" 2>/dev/null || true)"
        printf '%s\n' "$RECENT_LOGS" >"${LOG_DIR}/05_gui_log_files.txt"

        ALL_LOG_TEXT="$(cat "$GUI_LOG" 2>/dev/null || true)"
        if [[ -n "$RECENT_LOGS" ]]; then
            while IFS= read -r lf; do
                [[ -f "$lf" ]] && ALL_LOG_TEXT+=$'\n'"$(cat "$lf" 2>/dev/null || true)"
            done <<< "$RECENT_LOGS"
        fi
        printf '%s\n' "$ALL_LOG_TEXT" >"${LOG_DIR}/05_gui_combined_logs.txt"

        GPU_DETECTED=0
        WLAN_DETECTED=0
        if printf '%s\n' "$ALL_LOG_TEXT" | grep -qiE 'RTX[[:space:]]*5060|5060 Ti' || \
           (printf '%s\n' "$ALL_LOG_TEXT" | grep -qiE 'Has NVIDIA GPU[[:space:]]*:[[:space:]]*true' && \
            printf '%s\n' "$ALL_LOG_TEXT" | grep -qi 'h264_nvenc'); then
            GPU_DETECTED=1
        fi
        if printf '%s\n' "$ALL_LOG_TEXT" | grep -qiE 'LoadWlanInterfaces|WirelessConnectFlowController'; then
            WLAN_DETECTED=1
        fi

        FATAL_GUI_ERR=""
        if printf '%s\n' "$ALL_LOG_TEXT" | grep -qiE 'Unhandled page fault|Config detection worker failed'; then
            FATAL_GUI_ERR="$(printf '%s\n' "$ALL_LOG_TEXT" | grep -iE 'Unhandled page fault|Config detection worker failed' | head -n 1 | tr -d '\r' || true)"
        fi

        if [[ -n "$FATAL_GUI_ERR" ]]; then
            record_result "FAIL" "gui_live_launch" \
                "fatal GUI/startup error: ${FATAL_GUI_ERR} (see ${LOG_DIR}/05_gui_combined_logs.txt)"
        elif [[ "$WIN_FOUND" -eq 1 && "$GUI_CLEAN_EXIT" -eq 1 ]]; then
            record_result "PASS" "gui_live_launch" \
                "window opened (${WIN_ID:-x11}), alive ${ALIVE_SECONDS}s, clean teardown; gpu_log=${GPU_DETECTED}, wlan_log=${WLAN_DETECTED}"
        elif [[ "$PROC_SEEN" -eq 1 && "$GUI_CLEAN_EXIT" -eq 1 && "$ALIVE_SECONDS" -ge 5 ]]; then
            record_result "FAIL" "gui_live_launch" \
                "process ran ${ALIVE_SECONDS}s but no X11 'Bambu Scan' window detected (see ${LOG_DIR}/05_gui_stdout.log)"
        else
            record_result "FAIL" "gui_live_launch" \
                "process exited prematurely or no X11 window after ${ALIVE_SECONDS}s (win=${WIN_FOUND}, proc=${PROC_SEEN}, see ${GUI_LOG})"
        fi

        if [[ -n "$RECENT_LOGS" || -s "$GUI_LOG" ]]; then
            if [[ "$GPU_DETECTED" -eq 1 ]]; then
                record_result "PASS" "gui_log_gpu" "NVIDIA GPU + h264_nvenc / RTX 5060 Ti logged during GUI startup"
            else
                record_result "FAIL" "gui_log_gpu" "NVIDIA GPU / RTX 5060 Ti not observed in GUI logs (see ${LOG_DIR}/05_gui_combined_logs.txt)"
            fi
            if [[ "$WLAN_DETECTED" -eq 1 ]]; then
                record_result "PASS" "gui_log_wlan" "WirelessConnectFlowController / LoadWlanInterfaces logged during GUI startup"
            else
                record_result "FAIL" "gui_log_wlan" "WirelessConnectFlowController / LoadWlanInterfaces not observed in GUI logs (see ${LOG_DIR}/05_gui_combined_logs.txt)"
            fi
            # Calibration, fusion and meshing all refuse to run without the self-issued soft license.
            if grep -q "Failed to activate soft license" "$GUI_LOG" 2>/dev/null; then
                record_result "FAIL" "gui_soft_license" "soft license activation failed: Wine reports too few machine identifiers (see ${GUI_LOG})"
            else
                record_result "PASS" "gui_soft_license" "soft license activation did not fail during GUI startup"
            fi
        fi
    fi
fi

# ---------------------------------------------------------------------------
# Summary Report
# ---------------------------------------------------------------------------
echo ""
echo "==================================================================="
printf 'VERIFICATION SUMMARY: PASS=%d  FAIL=%d  SKIP=%d\n' "$PASS_COUNT" "$FAIL_COUNT" "$SKIP_COUNT"
echo "==================================================================="
for entry in "${RESULTS[@]}"; do
    IFS='|' read -r st nm dt <<< "$entry"
    printf '  %-4s | %-22s | %s\n' "$st" "$nm" "$dt"
done
echo "==================================================================="

if [[ "$FAIL_COUNT" -gt 0 ]]; then
    exit 1
fi
exit 0
