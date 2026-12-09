# UPS Lantern

UPS Lantern provides high-resolution UPS monitoring on an ESP32-S3, with Home Assistant integration, a
fleet-management server for Unraid/Docker, and NUT server emulation for graceful
shutdowns of your other machines.

The ESP32-S3 plugs into the UPS's USB port (the one you'd normally connect to a PC),
acts as a USB host speaking the HID Power Device Class, and captures **every value
change** the UPS reports with microsecond timestamps.

## Components

| Path        | What it is                                                        |
| ----------- | ----------------------------------------------------------------- |
| `firmware/` | ESP-IDF (C) firmware for ESP32-S3 boards with PSRAM               |
| `server/`   | `upsmond` — Go fleet-management server (registry, ingest, OTA, UI)|
| `deploy/`   | docker-compose + Unraid Community Applications template           |
| `flasher/`  | Browser-based installer (ESP Web Tools + Improv WiFi)             |
| `docs/`     | Architecture, hardware wiring, protocol docs                      |

## Features

- **Home Assistant**: MQTT auto-discovery — sensors, on-battery/low-battery binary
  sensors, self-test button, beeper switch, energy (kWh) for the Energy dashboard.
- **High-res capture**: every change (100 W → 101 W) recorded with µs timestamps.
  Default is realtime push to the server; configurable batched/auto modes for
  constrained WiFi. Ack/retransmit protocol — data survives WiFi and server outages.
- **NUT emulation**: the device serves the Network UPS Tools protocol on TCP 3493 so
  Unraid, Proxmox, Synology, TrueNAS, pfSense can gracefully shut down through it —
  including primary/secondary setups (`PRIMARY`, `FSD`, live `NUMLOGINS`).
- **On-device web UI**: full config editor, live dashboard, raw HID inspector,
  self-test/beeper controls, logs.
- **Fleet server** (Docker on Unraid): device grid, sub-second dashboards
  (VictoriaMetrics), config profiles with bulk/individual push, staged OTA rollouts
  with crash-loop rollback, battery-health trends, alerting (webhooks/ntfy/Pushover/
  Telegram/email), browser flasher for plug-and-play installs.
- **UPS support**: APC, CyberPower, Eaton, Tripp Lite quirks baked in + generic
  HID Power Device fallback for everything else.

## Quick start

**Server on Unraid** (Compose Manager plugin):

```sh
# use deploy/docker-compose.unraid.yml as the stack definition
# open http://<unraid-ip>:8080 — the device join token is on the "Add Device" tab
```

**Server anywhere else** (builds from source):

```sh
cd deploy && docker compose up -d
```

**Container images** are built by [GitHub Actions](https://github.com/dlommm/UPS-Lantern/actions).
Pushes to `main` update `:edge` on Docker Hub (`dendlomm/ups-lantern`) and
GHCR (`ghcr.io/dlommm/ups-lantern`). To release, update `VERSION`, add the matching
version entry to [CHANGELOG.md](CHANGELOG.md), and push a `vX.Y.Z` tag. CI publishes
`:X.Y.Z` and `:latest` to both registries. [GitHub Releases](https://github.com/dlommm/UPS-Lantern/releases)
includes the changelog entry, firmware files, and checksums. The Unraid templates
pull the public Docker Hub image.

**Existing installations** can switch the image in their stack while keeping the
same `/data` volume and `UPSMOND_*` environment variables. Firmware binaries and
OTA URLs still use `ups_monitor.bin`.

**Firmware** (needs ESP-IDF ≥5.3):

```sh
cd firmware && idf.py build          # or: idf.py -p /dev/ttyUSB0 flash monitor
../scripts/publish-firmware.sh http://<server>:8080   # publish for OTA + web flasher
```

**Add a board**: open `https://<server>/flash/` in Chrome/Edge (WebSerial needs
HTTPS, or `http://localhost`), plug the S3 in via USB, click Install, then
"Provision & pair" — WiFi and fleet pairing both go over the cable. Unplug,
connect to the UPS. Done — it appears in the fleet dashboard and in Home Assistant.

## Status

Running in production on CyberPower CP1500PFCLCDa units. Firmware, fleet server
and browser flasher are complete; `go test -race`, host tests and the simulator
(`server/cmd/upsim`) cover the server without hardware. Remaining hardware-only
checks and backlog: `docs/ARCHITECTURE.md`.

## Hardware

Any ESP32-S3 board with USB-OTG exposed and PSRAM (e.g. ESP32-S3-DevKitC-1 N8R8).
See `docs/hardware.md` for wiring/VBUS notes.
