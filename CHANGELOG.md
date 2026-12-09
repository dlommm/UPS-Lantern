# Changelog

Each tagged release uses the matching entry below as its GitHub release notes.

## [0.4.1] - 2026-12-08

UPS Lantern is the new name for the ESP32-S3 UPS monitor and fleet dashboard. This is the first release published from GitHub.

- The fleet dashboard fits phone and tablet screens, and mobile navigation exposes all fleet pages.
- The device interface marks stale UPS readings and shows when its connection drops. The flasher gives clearer feedback when firmware is missing or USB pairing is cancelled.
- The live stream limits buffered updates, shutdown waits for uploads in progress, and the simulator makes the full outage available immediately.

The container includes firmware for browser installation and fleet OTA. Pull `dendlomm/ups-lantern:0.4.1` from Docker Hub or `ghcr.io/dlommm/ups-lantern:0.4.1` from GHCR.

To upgrade an existing installation, keep the same server data volume and `UPSMOND_*` environment variables. The firmware assets below are for manual installation or publishing to an existing fleet server. `SHA256SUMS` covers all of the attached binaries and the version file.
