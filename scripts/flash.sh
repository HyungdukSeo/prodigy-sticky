#!/usr/bin/env bash
# Build, flash, and pack Prodigy Sticky firmware for Seeed reTerminal Sticky.
# Usage:
#   ./scripts/flash.sh [PORT] [full|app|build|merge]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

PORT="${1:-$(ls /dev/cu.usbmodem* /dev/cu.wchusbserial* 2>/dev/null | head -1 || echo /dev/cu.usbmodem5CE61230241)}"
MODE="${2:-app}"
ENV="prodigy_sticky"
BUILD=".pio/build/${ENV}"
BAUD="${FLASH_BAUD:-460800}"
VERSION="1.0.0"
MERGED="prodigy-sticky-${VERSION}.bin"

esptool_cmd() {
  if [ -x "$HOME/.platformio/penv/bin/python" ] && [ -f "$HOME/.platformio/packages/tool-esptoolpy/esptool.py" ]; then
    echo "$HOME/.platformio/penv/bin/python $HOME/.platformio/packages/tool-esptoolpy/esptool.py"
  elif command -v esptool.py >/dev/null 2>&1; then
    echo esptool.py
  else
    echo "python3 -m esptool"
  fi
}

ESPTOOL="$(esptool_cmd)"

case "${MODE}" in
  build)
    pio run -e "${ENV}"
    ;;
  merge)
    pio run -e "${ENV}"
    # shellcheck disable=SC2086
    ${ESPTOOL} --chip esp32s3 merge_bin -o "${MERGED}" \
      --flash_mode dio --flash_freq 40m --flash_size 32MB \
      0x0     "${BUILD}/bootloader.bin" \
      0x8000  "${BUILD}/partitions.bin" \
      0x10000 "${BUILD}/firmware.bin"
    ls -lh "${MERGED}"
    shasum -a 256 "${MERGED}"
    ;;
  app)
    pio run -e "${ENV}"
    # shellcheck disable=SC2086
    ${ESPTOOL} --chip esp32s3 --port "${PORT}" --baud "${BAUD}" \
      --before default_reset --after hard_reset \
      write_flash --flash_mode dio --flash_freq 40m --flash_size 32MB \
      0x10000 "${BUILD}/firmware.bin"
    ;;
  full)
    pio run -e "${ENV}"
    # shellcheck disable=SC2086
    ${ESPTOOL} --chip esp32s3 merge_bin -o "${MERGED}" \
      --flash_mode dio --flash_freq 40m --flash_size 32MB \
      0x0     "${BUILD}/bootloader.bin" \
      0x8000  "${BUILD}/partitions.bin" \
      0x10000 "${BUILD}/firmware.bin"
    # shellcheck disable=SC2086
    ${ESPTOOL} --chip esp32s3 --port "${PORT}" --baud "${BAUD}" \
      --before default_reset --after hard_reset \
      write_flash --flash_mode dio --flash_freq 40m --flash_size 32MB \
      0x0 "${MERGED}"
    ;;
  *)
    echo "Usage: $0 [PORT] [full|app|build|merge]" >&2
    exit 1
    ;;
esac
