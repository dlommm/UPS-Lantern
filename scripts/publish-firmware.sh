#!/usr/bin/env bash
# Build the firmware and publish it to the fleet server (OTA + browser flasher).
#
# Usage: scripts/publish-firmware.sh <server-url> [admin-password]
#   e.g. scripts/publish-firmware.sh http://192.168.1.100:8080
#
# Requires an ESP-IDF environment (source export.sh first) or a prior build in
# firmware/build/.
set -euo pipefail

SERVER="${1:?usage: publish-firmware.sh <server-url> [admin-password]}"
ADMIN_PASS="${2:-}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/firmware/build"

if command -v idf.py >/dev/null 2>&1; then
    echo "==> building firmware"
    (cd "$ROOT/firmware" && idf.py build)
fi

[ -f "$BUILD/ups_monitor.bin" ] || {
    echo "error: $BUILD/ups_monitor.bin not found — build the firmware first" >&2
    exit 1
}

VERSION=$(tr -d '[:space:]' < "$ROOT/VERSION")
echo "==> publishing version $VERSION to $SERVER"

AUTH=()
[ -n "$ADMIN_PASS" ] && AUTH=(-u "admin:$ADMIN_PASS")

upload() { # local-path remote-name
    echo "    $2"
    curl -sf "${AUTH[@]}" -X POST --data-binary "@$1" \
        "$SERVER/api/v1/admin/firmware?version=$VERSION&file=$2" > /dev/null
}

upload "$BUILD/ups_monitor.bin" ups_monitor.bin
upload "$BUILD/bootloader/bootloader.bin" bootloader.bin
upload "$BUILD/partition_table/partition-table.bin" partition-table.bin
upload "$BUILD/ota_data_initial.bin" ota_data_initial.bin

echo "==> done. Set the rollout target in the Firmware tab (or:"
echo "    curl ${AUTH[*]} -X POST $SERVER/api/v1/admin/rollout -d '{\"version\":\"$VERSION\"}' )"
