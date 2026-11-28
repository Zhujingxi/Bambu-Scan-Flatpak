#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

MANIFEST="${REPO_ROOT}/flatpak/io.github.zhujingxi.BambuScan.yml"
BUILD_DIR="${REPO_ROOT}/build-dir"
REPO_DIR="${REPO_ROOT}/repo"
STATE_DIR="${REPO_ROOT}/.flatpak-builder"
BUNDLE_PATH="${REPO_ROOT}/io.github.zhujingxi.BambuScan.flatpak"

DO_INSTALL=1
DO_BUNDLE=0
OFFLINE=0
EXTRA_ARGS=()

usage() {
  cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Build (and optionally install/bundle) the io.github.zhujingxi.BambuScan Flatpak.

Options:
  --no-install         Build and export to OSTree repo only; skip 'flatpak install'
  --bundle [PATH]      Also generate a single-file .flatpak bundle (default: ${BUNDLE_PATH})
  --build-dir DIR      Override flatpak-builder build directory (default: ${BUILD_DIR})
  --repo DIR           Override OSTree repo directory (default: ${REPO_DIR})
  --state-dir DIR      Override .flatpak-builder state directory (default: ${STATE_DIR})
  --offline            Pass --disable-download to flatpak-builder
  -h, --help           Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --no-install)
      DO_INSTALL=0
      shift
      ;;
    --bundle)
      DO_BUNDLE=1
      if [[ $# -ge 2 && "${2}" != -* ]]; then
        BUNDLE_PATH="$2"
        shift 2
      else
        shift
      fi
      ;;
    --build-dir)
      BUILD_DIR="$2"
      shift 2
      ;;
    --repo)
      REPO_DIR="$2"
      shift 2
      ;;
    --state-dir)
      STATE_DIR="$2"
      shift 2
      ;;
    --offline)
      OFFLINE=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      EXTRA_ARGS+=("$1")
      shift
      ;;
  esac
done

# Pre-flight metadata and launcher syntax checks
if command -v desktop-file-validate >/dev/null 2>&1; then
  desktop-file-validate "${REPO_ROOT}/flatpak/io.github.zhujingxi.BambuScan.desktop"
fi
if command -v appstreamcli >/dev/null 2>&1; then
  appstreamcli validate --no-net "${REPO_ROOT}/flatpak/io.github.zhujingxi.BambuScan.metainfo.xml"
fi
python3 -m py_compile "${REPO_ROOT}/launcher/bambu-scan-launcher"

# Resolve flatpak-builder (native binary or org.flatpak.Builder Flatpak)
BUILDER_CMD=()
if command -v flatpak-builder >/dev/null 2>&1; then
  BUILDER_CMD=(flatpak-builder)
elif flatpak info --user org.flatpak.Builder >/dev/null 2>&1; then
  BUILDER_CMD=(flatpak run --user --filesystem="${REPO_ROOT}" org.flatpak.Builder)
elif flatpak info --system org.flatpak.Builder >/dev/null 2>&1; then
  BUILDER_CMD=(flatpak run --system --filesystem="${REPO_ROOT}" org.flatpak.Builder)
else
  echo "Error: neither 'flatpak-builder' nor 'org.flatpak.Builder' Flatpak is installed." >&2
  exit 1
fi

BUILDER_ARGS=(
  --user
  --force-clean
  --ccache
  --repo="${REPO_DIR}"
  --state-dir="${STATE_DIR}"
)

if [[ "${DO_INSTALL}" -eq 1 ]]; then
  BUILDER_ARGS+=(--install)
fi

if [[ "${OFFLINE}" -eq 1 ]]; then
  BUILDER_ARGS+=(--disable-download)
fi

if [[ ${#EXTRA_ARGS[@]} -gt 0 ]]; then
  BUILDER_ARGS+=("${EXTRA_ARGS[@]}")
fi

echo "==> Running: ${BUILDER_CMD[*]} ${BUILDER_ARGS[*]} ${BUILD_DIR} ${MANIFEST}"
"${BUILDER_CMD[@]}" "${BUILDER_ARGS[@]}" "${BUILD_DIR}" "${MANIFEST}"

if [[ "${DO_BUNDLE}" -eq 1 ]]; then
  echo "==> Creating Flatpak bundle at ${BUNDLE_PATH}"
  flatpak build-bundle --runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo "${REPO_DIR}" "${BUNDLE_PATH}" io.github.zhujingxi.BambuScan
fi

echo "==> Build complete."
if [[ "${DO_INSTALL}" -eq 1 ]]; then
  echo "Run with: flatpak run --user io.github.zhujingxi.BambuScan --verify-env"
fi
