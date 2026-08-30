#!/bin/sh
# Own the data dir, then drop privileges. PUID/PGID follow the Unraid
# convention (99/100 = nobody:users there); default is alpine's nobody.
set -e

PUID="${PUID:-65534}"
PGID="${PGID:-65534}"

if [ "$(id -u)" = "0" ]; then
    chown -R "$PUID:$PGID" /data
    exec su-exec "$PUID:$PGID" upsmond "$@"
fi
exec upsmond "$@"
