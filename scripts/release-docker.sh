#!/usr/bin/env bash
# Build the upsmond server image and push it to the registry, tagged with both
# the current version (from the root VERSION file) and `latest`.
#
# Usage: scripts/release-docker.sh [registry-image]
#   default image: registry.ohhcloud.com/dlomm/esp32-ups-mon
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${1:-registry.ohhcloud.com/dlomm/esp32-ups-mon}"
VERSION=$(tr -d '[:space:]' < "$ROOT/VERSION")

# Bundle firmware artifacts into the image when a build exists.
if [ -f "$ROOT/firmware/build/ups_monitor.bin" ]; then
    echo "==> bundling firmware from firmware/build"
    mkdir -p "$ROOT/firmware-dist"
    cp "$ROOT/firmware/build/ups_monitor.bin" \
       "$ROOT/firmware/build/bootloader/bootloader.bin" \
       "$ROOT/firmware/build/partition_table/partition-table.bin" \
       "$ROOT/firmware/build/ota_data_initial.bin" \
       "$ROOT/firmware-dist/"
    cp "$ROOT/VERSION" "$ROOT/firmware-dist/VERSION"
else
    echo "==> no firmware build found — image will ship without bundled firmware"
fi

echo "==> building $IMAGE:$VERSION (+ latest)"
# --provenance=false: the registry rejects BuildKit attestation manifests
# ("blob unknown to registry" on push) — plain image manifests only.
docker build --provenance=false -f "$ROOT/deploy/Dockerfile.server" \
    -t "$IMAGE:$VERSION" -t "$IMAGE:latest" "$ROOT"

echo "==> pushing"
docker push "$IMAGE:$VERSION"
docker push "$IMAGE:latest"

echo "==> released $IMAGE:$VERSION and $IMAGE:latest"
