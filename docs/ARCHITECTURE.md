# ESP32-S3 UPS Monitor — Architecture & Implementation Plan

## Context

Greenfield project in `/home/dlomm/Projects/Applications/esp32-ups-mon`. Goal: an ESP32-S3 device that plugs into a UPS's USB port and monitors it, with:

- **Home Assistant integration** via MQTT (auto-discovery, no custom component needed)
- **Realtime, high-resolution capture** — record *every* value change the UPS reports (100W → 101W), timestamped to the millisecond, and push it to the server **immediately by default**; a config option lets constrained-WiFi users switch to interval batching. In all modes a RAM buffer holds unacknowledged records so **no data is lost** on WiFi/server hiccups
- **On-device web UI** for first-time setup and management
- **Fleet management server** (Go + VictoriaMetrics) in Docker on Unraid: monitoring all boards, OTA updates, config changes, historical dashboards, easy first-install flashing
- **Multi-brand UPS support**: APC, CyberPower, Eaton, Tripp Lite baked in (all speak USB HID Power Device Class, each with vendor quirks)
- **NUT server emulation** on the device so Unraid/Proxmox/Synology/etc. can gracefully shut down through it, plus self-test/beeper control, battery-health analytics, alerting, and a hard "never crash on WiFi loss" safety net

Decisions already made with the user: USB host (HID) link to UPS, ESP-IDF firmware, Go + VictoriaMetrics server.

**Honest constraint stated up front:** the data rate ceiling is the UPS itself. Over USB HID, consumer UPSes push change reports / answer polls at roughly 250 ms–2 s intervals. We will capture every change the UPS emits with µs-precision timestamps — that's the physical limit without adding an external power-metering sensor (left as a future hardware add-on; the data model will accommodate it).

## Repository layout (monorepo)

```
esp32-ups-mon/
├── firmware/              # ESP-IDF project (C, IDF v5.3+)
│   ├── main/
│   ├── components/
│   │   ├── ups_hid/       # USB host HID Power Device driver + vendor quirks
│   │   ├── ups_core/      # data model, change detection, ring buffer
│   │   ├── net_mqtt/      # MQTT + HA discovery
│   │   ├── net_stream/    # high-res uploader (realtime/batched/auto) to server
│   │   ├── webui/         # esp_http_server + embedded SPA (assets/) + captive portal
│   │   ├── nut_server/    # NUT (upsd) protocol server on TCP 3493
│   │   ├── improv_serial/ # Improv WiFi provisioning over the flash UART
│   │   └── ota_client/    # server-driven OTA
├── server/                # Go module: API + fleet UI + ingest
│   ├── cmd/upsmond/
│   ├── internal/          # api, registry, ingest, ota, mqtt, vmclient
│   └── web/               # fleet UI (embedded via go:embed)
├── deploy/
│   ├── docker-compose.yml # upsmond + VictoriaMetrics (+ optional Mosquitto)
│   ├── Dockerfile.server
│   └── unraid/            # Unraid CA template XML
├── flasher/               # npm build dir bundling esp-web-tools → server/web
├── scripts/               # publish-firmware.sh etc.
└── docs/
```

## Firmware architecture (ESP-IDF, ESP32-S3)

Target hardware: any ESP32-S3 board with USB-OTG exposed and PSRAM (e.g. ESP32-S3-DevKitC-1 N8R8). The S3 acts as USB **host**: it must supply 5 V VBUS to the UPS's USB port (dev boards need the USB-OTG jumper/wiring; documented in docs/hardware.md).

### 1. `ups_hid` — USB HID Power Device driver
- Built on ESP-IDF `usb_host` + HID host class driver.
- Parses HID report descriptors for **Usage Pages 0x84 (Power Device) / 0x85 (Battery System)** — the standard all four brands implement.
- **Vendor quirks table** keyed by USB VID (modeled on NUT's `usbhid-ups` subdrivers):
  - APC (0x051D): report-descriptor fixups, string-index quirks
  - CyberPower (0x0764): scaling quirks (×10 voltage), off-by-one exponents
  - Eaton/MGE (0x0463): mge-hid style mappings
  - Tripp Lite (0x09AE): protocol-generation differences
  - Generic fallback: pure spec-compliant HID PDC for unknown VIDs
- Two data paths: **interrupt IN endpoint** (unsolicited change notifications — this is where sub-second changes come from) + **periodic feature-report polling** (configurable, default 500 ms) for values the UPS doesn't push.

### 2. `ups_core` — data model & high-res capture
- Canonical UPS state struct: input/output voltage, load %, watts, battery %, runtime, frequency, status flags (online/on-battery/low-battery/charging/overload...).
- **Change detection**: every field compared on each report; any delta appended as `(field_id, value, timestamp_µs)` record to a **PSRAM ring buffer** (several hours of capacity at realistic change rates).
- `esp_timer` µs timestamps, mapped to epoch via SNTP; monotonic sequence numbers so the server can detect gaps/reboots.

### 3. `net_mqtt` — Home Assistant integration
- `esp-mqtt` with TLS support, LWT for availability.
- **HA MQTT Discovery**: publishes config topics for every sensor + binary sensors (on-battery, low-battery, overload) + **button entities** (run self-test) + **switch** (beeper mute) + energy sensor (kWh, `total_increasing` for the HA Energy dashboard) + device registry info (name, sw version, serial from UPS).
- Realtime policy: **critical events published immediately** (status flag changes); numeric sensors published on-change but rate-limited (default max 1/sec, configurable) so HA stays responsive without flooding the broker. Full resolution goes to the server path, not MQTT.

### 4. `net_stream` — high-res uploader with configurable modes
Data-loss-free design: the PSRAM ring buffer is a **reliability buffer, not a delay buffer** — records stay in it until the server acknowledges them, then are freed. Upload cadence is a config option:

- **Realtime (default)**: push each change record to the server as it happens, with a tiny coalescing window (~250 ms) so a burst of simultaneous field changes goes out as one small frame instead of many packets. On typical UPS change rates this is a few small frames per second — negligible WiFi traffic.
- **Batched**: for constrained WiFi — accumulate and flush every N seconds (10 s–5 min, user-set) or when the buffer hits 75%.
- **Auto**: realtime while the link is healthy; automatically falls back to batching when uploads start failing/slowing, and drains the backlog when the link recovers.

Transport: HTTP POST of compact binary frames (field dictionary + delta records, gzip for larger batches), device auth via pairing token, monotonic sequence numbers + server acks → retransmit on gap, retry with backoff. If the server is unreachable for a long stretch, the buffer holds hours of change records before the oldest are overwritten.

### 5. Provisioning — plug-and-play install
Primary flow (zero manual config on the device):
1. User opens the **flasher page served by the Docker server** in Chrome/Edge, plugs the S3 board into their computer via USB, clicks Install (ESP Web Tools / WebSerial).
2. Right after flashing, the same page provisions **WiFi credentials over the USB cable** (Improv WiFi Serial standard — built into ESP Web Tools) plus the server URL and a one-time pairing token.
3. Device joins WiFi, calls home with the token, and the **server pushes the rest of its config** (MQTT broker details, upload mode, polling rates, HA discovery prefix). User unplugs it from the computer and plugs it into the UPS. Done.

Fallback: **SoftAP + captive portal** (`UPS-Monitor-XXXX`) with the same wizard, for installs done away from the server.

### 6. `webui` — on-device management UI
Full-featured, not just a status page:
- **Dashboard**: live UPS readings (SSE), status flags, buffer/link health, device health (heap, RSSI, uptime).
- **In-depth config editor**: every setting exposed — WiFi, MQTT, server, upload mode + intervals, polling rates, per-sensor HA publish thresholds, NUT server on/off, spill-to-flash, names/labels. Local changes sync back to the server so fleet view stays truthful; per-setting "managed by server / local override" indicator.
- **Tools**: self-test trigger, beeper control, raw HID inspector, log viewer, OTA status/manual update, reboot/factory-reset.
- Password-protected, mDNS (`ups-monitor-xxxx.local`). SPA kept tiny (<100 KB gzipped), embedded via `EMBED_FILES`.

### 7. `ota_client`
- Periodic check-in with server (`/api/v1/ota/check?fw=...`); server answers with target version + URL per rollout policy. Standard `esp_https_ota`, A/B partitions, rollback on boot failure. Firmware images signed (IDF app signing).

### 8. `nut_server` — NUT protocol emulation (killer feature)
The device exposes the UPS over the **Network UPS Tools protocol** (TCP 3493, read-only `upsd` subset). Any NUT client — **Unraid, Proxmox, Synology, TrueNAS, pfSense** — can point at the ESP32 as its UPS and do **graceful shutdowns** on power loss. This makes the device a drop-in replacement for a USB-tethered NUT host.

### 9. UPS control & diagnostics
- **Self-test**: trigger on demand (device UI / HA button / fleet UI) and on a schedule; results logged as events.
- **Beeper control**: mute/enable (HID writable feature report), exposed as an HA switch.
- **Raw HID inspector**: debug page in the device web UI showing the parsed report descriptor and live raw reports — the tool for diagnosing unsupported UPS models and growing the quirks matrix. One-click "export report dump" for filing compatibility issues.

### 10. Resilience & safety net (WiFi loss must never crash the device)
- **Bounded everything**: ring buffer with high-water marks; when nearing full during a long outage, oldest data is **decimated** (thinned) rather than allocating more — no OOM, ever.
- **Optional spill-to-flash**: a LittleFS partition can absorb extended outages (rate-limited to respect flash wear; off by default, config option).
- Task watchdogs on every loop, heap monitoring published as telemetry, brownout detector enabled.
- **Coredump-to-flash**: if the firmware ever does crash, the coredump is saved and uploaded to the server on reconnect for fleet-wide crash diagnostics.
- Timestamps stay consistent offline: monotonic µs clock + epoch reconciliation on SNTP resync, so buffered records land at correct times.
- WiFi/MQTT/server reconnect with jittered backoff; UPS monitoring and NUT serving continue fully during network loss.

## Server (Go + VictoriaMetrics, Docker on Unraid)

Single Go binary `upsmond` (chi router, `go:embed` web UI) + VictoriaMetrics container.

- **Device registry** (atomically replaced JSON in a volume): device ID, hashed per-device credential, name, UPS model, firmware version, last-seen, config, group membership, commands, rollouts, and incident summaries.
- **Ingest**: decodes uploads → writes to VictoriaMetrics via its import API. Full-resolution series like `ups_output_watts{device="..."}` with ms timestamps. Device health telemetry (heap, RSSI, uptime, reconnect counts) stored alongside.
- **Fleet config management**: config profiles/templates assignable per device, with per-device overrides layered on top. Delivery and acknowledgment use the authenticated 15-second check-in; the UI previews the effective diff before applying.
- **Fleet UI**: device grid and per-device component freshness, per-device dashboards (uPlot charts querying VM through the Go API — zoom into sub-second detail), event timeline and grouped outage reports, battery-health trend view (runtime compared at similar loads, confidence and replacement history), OTA rollout screen (upload firmware, staged canary promotion after confirmed health, automatic halt on canary failure), and crash-report viewer.
- **Alerting**: rules on power events, device-offline, battery degradation, buffer overflow → **webhooks, ntfy, Pushover, Telegram, email**, plus everything already flows to HA via MQTT for automation there.
- **Energy**: kWh accumulation per device (also exposed to HA's Energy dashboard via a `total_increasing` sensor).
- **MQTT**: server subscribes to the same broker as HA (configurable; docker-compose optionally bundles Mosquitto for non-HA-broker setups).
- **Flasher**: serves an **ESP Web Tools** page — plug a new S3 board into the browser via USB, click Install (WebSerial); the page then provisions WiFi over the cable (Improv Serial) and hands the device the server URL + pairing token. The server is the **source of truth for device config** and pushes it on first check-in — the whole install is plug-and-play with no manual device setup.
- **Deploy**: `docker-compose.yml` (upsmond + victoria-metrics + optional mosquitto) + Unraid Community Applications template XML.

## Milestones (execution order)

1. **Scaffold + firmware boot core** — repo layout, ESP-IDF project builds, NVS config store, WiFi provisioning with captive portal, minimal web UI, mDNS. *(Verifiable on a bare devkit with no UPS.)*
2. **USB HID PDC driver** — enumerate UPS, parse descriptors, generic PDC mapping + quirks for APC/CyberPower/Eaton/Tripp Lite, live readings visible in device web UI.
3. **MQTT + HA discovery** — sensors auto-appear in HA; event-driven publishing with rate limiting; LWT availability.
4. **High-res capture + upload + safety net** — reliability ring buffer with decimation-not-OOM, change records, realtime/batched/auto upload modes with ack/retransmit, offline timestamp reconciliation, watchdogs + coredump-to-flash, buffer stats in web UI.
5. **Server core** — Go ingest + registry + VictoriaMetrics + fleet UI (device grid, dashboards, event timeline) + config profiles with bulk/individual push; docker-compose; Unraid template.
6. **OTA + plug-and-play flasher** — server-driven OTA with staged rollouts + crash-loop auto-rollback, signed images, ESP Web Tools page with Improv WiFi provisioning + auto-pairing.
7. **Awesome layer** — NUT server emulation, self-test + beeper control (device UI / HA / fleet), raw HID inspector, battery-health trends, alerting channels (webhooks/ntfy/Pushover/Telegram/email), energy tracking, spill-to-flash option, crash-report viewer.

Each milestone leaves the system in a working, testable state.

## Implementation status (2026-08-30)

Built and verified:

- ✅ M1 — scaffold, NVS config, WiFi manager (STA + rescue AP + captive portal DNS), device web UI, mDNS, SNTP. `idf.py build` clean.
- ✅ M2 — USB host HID Power Device driver: descriptor parser with PDC collection context, generic mapping + vendor quirk layer (APC/CyberPower/Eaton/Tripp Lite VIDs), interrupt + feature-report polling, derived watts (load × nominal), raw-descriptor inspector endpoint. *(Needs real-UPS validation on hardware.)*
- ✅ M3 — MQTT + HA discovery (sensors, binary sensors, availability LWT), instant flag publishing, per-sensor rate limiting, broker settings hot-reload.
- ✅ M4 — PSRAM reliability ring buffer (decimate-not-OOM), realtime/batched/auto upload with ack/retransmit, offline timestamp reconciliation, 15 s check-in with server config push + OTA trigger.
- ✅ M5 — Go server: ingest → VictoriaMetrics, device registry (JSON store), profiles + per-device overrides with rev-based push, events timeline via MQTT watcher, fleet dashboard (uPlot charts incl. sub-second export), firmware upload/rollout/pinning, Dockerfile + compose + Unraid template. `go test ./...` green; **E2E verified in Docker: synthetic frame → ingest → VM → dashboard query returns 250 ms-spaced samples.**
- ✅ M6 (core) — OTA client (esp_https_ota, A/B + bootloader rollback + boot confirmation), ESP Web Tools flasher page (bundled locally) with Improv WiFi serial provisioning on-device and browser-side auto-pairing (reads device IP over serial, pushes server URL + join token via CORS-enabled device API). `scripts/publish-firmware.sh` publishes builds.

- ✅ M7 (v0.1.9, validated on a live CyberPower CP1500PFCLCDa) — energy Wh integration (NVS-persisted, HA total_increasing), self-test + beeper controls (device UI / fleet UI / HA button+switch), coredump upload to the server with admin download UI, alerting channels (webhook/ntfy/Pushover/Telegram) with test button, server-side offline/online detection, battery-health (runtime) + energy charts, remote log rings on device and server.

Implemented after v0.1.9: read-age based UPS/NUT stale handling and optional NUT authentication; critical-event-aware bounded buffering, upload-prefix leasing, and optional timestamped flash history checkpoints; OTA probation health checks; per-device credentials migrated from the join token; check-in command delivery/result acknowledgements; configuration preview and applied revision reporting; canary rollout halt/promotion controls; durable alert rules and delivery retries/history; timestamp-derived outage incidents; load-aware battery trends and replacement records; redacted support bundles; and `server/cmd/upsim` for hardware-free test traces.

Implemented in v0.4.0 (2026-09-26 review): Improv vendor command `0xA0` pairs boards with the server over the flashing cable (the browser cannot call a device's plain-HTTP API from the HTTPS flasher page); OTA remembers images the bootloader rolled back and never reinstalls them, backs off failed downloads, and reports `ota_rejected` so canary rollouts halt immediately; firmware uploads are validated (ESP image magic, embedded version must match the published version) and versions sort numerically; server-side validation of pushed settings (identity/credential keys refused); MQTT publishing moved off the USB callback path with trailing-edge rate limiting; NUT `PRIMARY`/`MASTER`, `FSD` (auto-cleared 60 s after mains returns), live `NUMLOGINS`, AC-present fallback from the discharging flag, six clients; the open rescue AP closes once WiFi is stable; check-ins report the task with the least stack headroom; SMTP email alerts; VictoriaMetrics deduplicates retransmitted samples.

Still open: device-local SSE (currently 2 s polling), NUT interoperability validation against real clients (Synology/TrueNAS/Proxmox), and on-hardware fault-injection checks (USB unplug mid-poll, prolonged outage with spill-to-flash, OTA rollback on a physical board). Flash history is a bounded checkpoint/recovery buffer, not an unlimited spill filesystem; it is optional and writes at a limited cadence.

## Verification

- **Firmware**: `idf.py build` per milestone; host-side unit tests for ring buffer/change detection/quirk tables (IDF Linux target); flash a real S3 board + UPS for HID verification (user hardware needed from milestone 2 on).
- **Server**: `go test ./...`; `docker compose up` locally; feed synthetic batch uploads with a replay tool (`server/cmd/upsim`) so the whole server stack is testable **without hardware**.
- **End-to-end**: device → MQTT → HA discovery check; device → batch → VM → dashboard chart shows sub-second wattage steps.
