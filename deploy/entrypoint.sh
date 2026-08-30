#!/bin/sh
# Own the data dir, then drop privileges. PUID/PGID follow the Unraid
# convention (99/100 = nobody:users there); default is alpine's nobody.
set -e

PUID="${PUID:-65534}"
PGID="${PGID:-65534}"

# Seed the firmware bundled in the image into the data dir so the browser
# flasher and OTA have images available with zero manual steps.
if [ -f /firmware-dist/VERSION ]; then
    V="$(cat /firmware-dist/VERSION)"
    mkdir -p "/data/firmware/$V"
    for f in ups_monitor.bin bootloader.bin partition-table.bin ota_data_initial.bin merged.bin; do
        [ -f "/firmware-dist/$f" ] && cp -f "/firmware-dist/$f" "/data/firmware/$V/$f"
    done
    echo "seeded bundled firmware $V into /data/firmware/$V"
fi

if [ "$(id -u)" = "0" ]; then
    chown -R "$PUID:$PGID" /data
    exec su-exec "$PUID:$PGID" upsmond "$@"
fi
exec upsmond "$@"
