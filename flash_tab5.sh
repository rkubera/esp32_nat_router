#!/usr/bin/env bash
#
# Build the M5Stack Tab5 (ESP32-P4) firmware and flash it together with the
# patched ESP32-C6 image.
#
# Usage: ./flash_tab5.sh [serial-port]
#
#   serial-port   defaults to the first /dev/cu.usbmodem* (macOS) or
#                 /dev/ttyUSB* /dev/ttyACM* device
#
# Environment:
#   BAUD=460800         esptool baud rate
#   MONITOR=1           open idf.py monitor after a successful flash
#
# The C6 image is packaged into the P4's `c6fw` partition (4-byte little
# endian length + app image). On boot the P4 checks the C6 version and the
# TB5P marker; a plain 1.4.1 is updated over SDIO, newer/older versions are
# left alone. No HTTP server or extra cable is needed for that update.
set -euo pipefail

cd "$(dirname "$0")"

PORT="${1:-}"
BAUD="${BAUD:-460800}"
C6_IMAGE="firmware_c6_patched/network_adapter-1.4.1-patched.bin"
C6_PARTITION="firmware_c6_patched/c6fw_partition.bin"
BUILD_DIR="build_tab5"
SDKCONFIG="sdkconfig.tab5"

log() { printf '\n==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------------------
# ESP-IDF environment
# ---------------------------------------------------------------------------
if ! command -v idf.py >/dev/null 2>&1; then
    for candidate in \
        "${IDF_PATH:-}/export.sh" \
        "$HOME/esp/esp-idf-5.5.2/export.sh" \
        "$HOME/esp/esp-idf/export.sh"; do
        if [ -n "$candidate" ] && [ -f "$candidate" ]; then
            log "Sourcing $candidate"
            # shellcheck disable=SC1090
            . "$candidate" >/dev/null 2>&1
            break
        fi
    done
fi
command -v idf.py >/dev/null 2>&1 ||
    die "idf.py not found. Source your ESP-IDF export.sh first."

# ---------------------------------------------------------------------------
# Sanity checks
# ---------------------------------------------------------------------------
[ -f "$C6_IMAGE" ] ||
    die "$C6_IMAGE is missing; cannot build the c6fw partition."

# sdkconfig files are per-build and git-ignored. If there is no Tab5 config
# yet (fresh clone), generate one from the tracked defaults; the build step
# below then uses it like any hand-tuned local config.
if [ ! -f "$SDKCONFIG" ]; then
    log "$SDKCONFIG not found; generating it from sdkconfig.defaults + sdkconfig.defaults.esp32p4"
    idf.py -B "$BUILD_DIR" \
        -D SDKCONFIG="$PWD/$SDKCONFIG" \
        -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4" \
        -D IDF_TARGET=esp32p4 \
        reconfigure
fi
[ -f "$SDKCONFIG" ] || die "failed to generate $SDKCONFIG"

# ---------------------------------------------------------------------------
# Serial port
# ---------------------------------------------------------------------------
if [ -z "$PORT" ]; then
    PORT=$(ls /dev/cu.usbmodem* /dev/ttyUSB* /dev/ttyACM* 2>/dev/null | head -n 1 || true)
fi
[ -n "$PORT" ] ||
    die "no serial port found. Pass one, e.g. ./flash_tab5.sh /dev/cu.usbmodem101"
[ -e "$PORT" ] || die "serial port '$PORT' does not exist"
log "Using port $PORT"

# ---------------------------------------------------------------------------
# Package the C6 app image for the c6fw partition
# ---------------------------------------------------------------------------
log "Packaging $C6_IMAGE"
python3 - "$C6_IMAGE" "$C6_PARTITION" <<'PY'
import struct
import sys
from pathlib import Path

image = Path(sys.argv[1]).read_bytes()
if len(image) < 1024 or image[0] != 0xE9:
    sys.exit("C6 image is missing or does not start with an ESP image header")
Path(sys.argv[2]).write_bytes(struct.pack("<I", len(image)) + image)
print(f"    {len(image)} byte C6 image -> {sys.argv[2]}")
PY

# ---------------------------------------------------------------------------
# Build the P4 application
# ---------------------------------------------------------------------------
log "Building $BUILD_DIR (configure also re-applies tools/patch_hosted.py)"
idf.py -B "$BUILD_DIR" -D SDKCONFIG="$SDKCONFIG" build

PART_TABLE="$BUILD_DIR/partition_table/partition-table.bin"
[ -f "$PART_TABLE" ] || die "partition table not found at $PART_TABLE"

C6_OFFSET=$(python "$IDF_PATH/components/partition_table/gen_esp32part.py" \
    --flash-size 16MB "$PART_TABLE" 2>/dev/null |
    awk -F, '$1 == "c6fw" { print $4; exit }')
[ -n "$C6_OFFSET" ] ||
    die "no 'c6fw' partition in $PART_TABLE (is partitions_tab5.csv the active table?)"
log "c6fw partition at $C6_OFFSET"

# ---------------------------------------------------------------------------
# Flash: bootloader, partition table, ota data, app, then the c6fw image
# ---------------------------------------------------------------------------
log "Flashing P4 firmware + C6 image"
flash_once() {
    (
        cd "$BUILD_DIR"
        esptool.py --chip esp32p4 \
            --port "$PORT" \
            --baud "$BAUD" \
            --before default_reset \
            --after watchdog_reset \
            --connect-attempts 20 \
            write_flash @flash_args "$C6_OFFSET" "../$C6_PARTITION"
    )
}

# The USB-JTAG port can disappear for a moment around a reset; wait for it
# and retry once or twice instead of failing the whole script.
for attempt in 1 2 3; do
    for _ in $(seq 1 20); do
        [ -e "$PORT" ] && break
        sleep 0.5
    done
    if flash_once; then
        break
    fi
    [ "$attempt" = "3" ] && die "flashing failed after 3 attempts"
    log "Flash attempt $attempt failed; retrying"
    sleep 2
done

log "Done. On boot the P4 will patch a C6 that reports 1.4.1 without the TB5P marker."
echo "    Check with: show status   ->   C6 patches: active (Tab5)"

if [ "${MONITOR:-0}" = "1" ]; then
    log "Opening monitor on $PORT"
    exec idf.py -p "$PORT" monitor
fi
