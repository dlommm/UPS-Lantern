# Reliability and fleet management implementation

Scope: implement the firmware, server, and web improvements agreed on September 15, 2026. Existing installations must remain upgradeable. No hardware flashing or deployment is part of this local implementation.

## Phase 0 — discovered APIs and patterns

- Firmware: `ups_core.c` owns state and the bounded ring; `net_stream.c` owns binary uploads and JSON check-ins; `app_cfg_json.c` merges configuration; `webui.c` exposes local diagnostics. Use their existing FreeRTOS locking, cJSON, ESP HTTP client, and NVS patterns.
- SDK: local ESP-IDF `/home/dlomm/esp/esp-idf`; OTA confirmation uses `esp_ota_mark_app_valid_cancel_rollback()` after diagnostics, per the SDK OTA API. Use the existing storage partition without changing deployed partition offsets.
- Server: `store.go` owns registry/event persistence; `api.go` owns authenticated handlers; `alerts.go` owns notification delivery; `frame.go` decodes the existing v1 wire format. Follow existing `httptest` fixtures and standard-library APIs.
- UI: `server/web/static/app.js` has hash routing, page-scoped timers, authenticated `api()`, and uPlot. Extend these patterns and the existing stylesheet.
- Protocol: `docs/protocol.md` is the baseline. New fields are additive, with explicit credential migration, command acknowledgment, and configuration application semantics.

## Phase 1 — firmware correctness and recovery

Implement independent read freshness, NUT disconnected/stale reporting and authentication/parser hardening; preserve critical records under pressure and pin in-flight upload records; optional bounded flash persistence with reboot-safe timestamps; reset/reconnect/buffer/stack diagnostics; OTA probation with rollback on failed health checks.

Verify: firmware build, meaningful host tests for buffer/recovery invariants and parser behavior, documented hardware failure matrix. Guard against acknowledging different records after compaction, treating unchanged values as stale, restoring old monotonic timestamps into a new boot, and confirming OTA merely because tasks started.

## Phase 2 — durable fleet control

Implement individual revocable credentials with staged shared-token migration; identity-bound device authentication; bounded expiring commands with durable execution/results; configuration preview and applied revision; staged canary OTA and automatic halt on unhealthy reports; durable alert rules, retries, maintenance, and delivery history; ingest-backed incident reports and redacted support exports.

Verify: Go tests and race detector covering identity spoofing/revocation, restarts, lost responses, command retries/expiry, config acknowledgment, canary failure, incident grouping, and notification retry. Guard against exposing secrets, replaying side effects, silently ignoring persistence failures, and depending on MQTT for outage event history.

## Phase 3 — coherent web workflows

Implement component health/freshness, server-mediated commands with progress, outage reports/export/comparison, load-aware battery trends with confidence and replacement metadata, alert/delivery controls, configuration diff/acknowledgment, canary management, credential lifecycle controls, and support export. Preserve responsive layout and accessible controls.

Verify: JavaScript syntax and helper tests, API/UI contract review, browser smoke testing when tooling permits. Guard against direct private-IP control requests, ambiguous stale readings, load-confounded battery replacement advice, and secrets in exports.

## Phase 4 — simulator, documentation, integration verification

Add a hardware-free simulator for telemetry, outages, low battery, recovery, reconnects, credential migration, and command/config acknowledgment. Update protocol and operations documentation, CI checks, and a reproducible hardware validation checklist.

Verify full Go suite/vet/race, JavaScript checks, host firmware tests and ESP-IDF build; run simulator through an isolated server with fake metrics backend and exercise new admin endpoints. Review changes for regressions and record hardware-only checks explicitly.

## Delivery status

- Phase 0: complete; component implementations were inspected and additive contracts documented.
- Phases 1–3: implemented and verified with Go unit/integration tests, race detector, `go vet`, JavaScript checks/helper tests, and an ESP-IDF build.
- Phase 4: simulator and protocol/architecture docs added. Simulator scenarios cover normal operation, outage, low battery, and recovery; it was compile-tested, but a full simulator-to-running-server exercise remains outstanding.
- Hardware-only checks remain: USB/UPS fault injection, prolonged outage/recovery, NUT client interoperability, and OTA rollback on a physical board. No firmware was flashed and no service was deployed.
