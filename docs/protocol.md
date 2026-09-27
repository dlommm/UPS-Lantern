# Device ↔ Server protocol

All device traffic is HTTP to the fleet server and identified by `X-Device-Id`
(or the matching `device` field for check-ins). New devices start with
`Authorization: Bearer <join-token>`. On the first authorized check-in the
server returns a random `enrollment.device_token`; the device stores it in NVS
before using it on the next check-in. That request confirms enrollment and
disables the shared join token for that device ID. Credentials are stored
server-side as hashes, bound to one device ID, and can be revoked. Existing
devices migrate on their next check-in. Revoked devices require explicit
re-enrollment from the admin UI and a fresh pairing step.

## POST /api/v1/ingest — high-resolution change records

Binary body (`application/x-upsm-v1`), little-endian:

### Frame header (16 bytes)

| Offset | Size | Field           | Notes                                             |
|-------:|-----:|-----------------|---------------------------------------------------|
| 0      | 4    | magic           | `0x4D535055` ("UPSM")                             |
| 4      | 1    | version         | 1                                                 |
| 5      | 1    | flags           | bit0 = epoch offset valid (device SNTP-synced)    |
| 6      | 2    | count           | number of records                                 |
| 8      | 8    | epoch_offset_us | wall-clock µs = record ts_us + this (when bit0)   |

### Record (16 bytes × count)

| Offset | Size | Field  | Notes                                     |
|-------:|-----:|--------|-------------------------------------------|
| 0      | 8    | ts_us  | device-monotonic µs (esp_timer)           |
| 8      | 4    | value  | float32                                   |
| 12     | 1    | field  | field ID (below)                          |
| 13     | 3    | —      | padding                                   |

Response: `{"acked": N}`. The device frees acked records from its reliability
buffer; anything unacked is retransmitted. When flags bit0 is clear (clock not
yet synced), the server anchors the newest record to arrival time and preserves
relative spacing.

### Field IDs (append-only; must match `ups_field_t` in `ups_core.h`)

| ID | Metric name                | ID | Metric name                  |
|---:|----------------------------|---:|------------------------------|
| 0  | input_voltage              | 9  | battery_voltage              |
| 1  | output_voltage             | 10 | temperature_c                |
| 2  | input_frequency            | 11 | ac_present                   |
| 3  | output_frequency           | 12 | charging                     |
| 4  | load_percent               | 13 | discharging                  |
| 5  | output_watts               | 14 | low_battery                  |
| 6  | nominal_power_watts        | 15 | overload                     |
| 7  | battery_percent            | 16 | battery_needs_replacement    |
| 8  | runtime_seconds            | 17 | shutdown_imminent            |

Stored in VictoriaMetrics as `ups_<metric>{device="<id>"}` with ms timestamps.

## POST /api/v1/checkin — health up, config/OTA down (every 15 s)

Request JSON includes `device`, `name`, `fw`, `ip`, `uptime_s`, `heap_free`,
`rssi`, `buffered`, `dropped`, `config_rev`, `mqtt_connected`, and `ota_state`.
Optional health fields include `ups_attached`, `ups_stale`,
`last_usb_read_age_s`, `usb_reconnects`, `reset_reason`, `buffer_capacity`,
`critical_dropped`, `stack_min_bytes`, `upload_healthy`, and
`last_upload_age_s`; also `stack_min_task` (task owning `stack_min_bytes`, the
lowest stack headroom on the device), `ota_rejected` (a version the bootloader
rolled back; the device never reinstalls it and the server stops offering it),
`config_error`, `command_results`, `brownout`, and `ups {vendor, product, serial}`. The `state` object contains the latest value
for every currently readable UPS field; it restores current dashboard values
after a server restart without creating synthetic historical transitions.
Health report time is tracked separately from
last-seen time so telemetry uploads cannot make an old diagnostic snapshot look
fresh.

The device-local HTTP API accepts browser writes only from its own origin after
fleet pairing. First-time `/api/v1/config` pairing remains cross-origin capable
while no server token is installed. Configure a local UI password for direct
access control in addition to this browser-origin protection.

Response JSON (all fields optional):

```json
{
  "enrollment": { "device_token": "..." },
  "config": { "mqtt_uri": "...", "upload_mode": 0 },
  "config_rev": 7,
  "commands": [{ "id": "...", "kind": "self_test", "args": { "deep": false } }],
  "command_acks": ["..."],
  "ota": { "version": "0.2.0", "url": "http://server:8080/firmware/0.2.0/ups_monitor.bin" }
}
```

Pushed settings are validated by the server with the same rules as the firmware
(`server/internal/api/config.go`); `hostname` and `server_token` are refused
because they are the device's identity and credential.

`config` is present only when `config_rev` differs from what the device
reported — the device validates and applies it, then reports the applied
revision or `config_error` on a later check-in. OTA is issued only to eligible
devices in the rollout phase; canaries must report target firmware as `valid`
before promotion. A failed, rolled-back, timed-out, or lost canary halts the
rollout.

Commands are delivered one at a time and retried until a terminal result is
acknowledged. Commands expire after 15 minutes. Firmware records the command ID
and execution status in NVS before performing side effects, so a reset does not
repeat a self-test or beeper command. Admin command endpoints are under
`/api/v1/admin/devices/{id}/commands`; local browser controls never connect
directly to a device IP.

## Improv serial vendor command (pairing)

Besides standard Improv WiFi provisioning, the firmware accepts RPC command
`0xA0` — payload `[len, server_url..., len, join_token...]`, answered with an
RPC result `["ok"]` or error state `0x01`. The flasher uses it because WebSerial
requires an HTTPS page, and HTTPS pages cannot call the board's plain-HTTP API.

## NUT (TCP 3493)

Read-only `upsd` subset: `LIST UPS|VAR|RW|CMD`, `GET VAR|UPSDESC|NUMLOGINS`,
`USERNAME`/`PASSWORD`/`LOGIN`/`LOGOUT`, `PRIMARY`/`MASTER`, `FSD`, `VER`. The UPS
is named `ups`. `FSD` adds `FSD` to `ups.status` until mains has been back for
60 s. Up to six concurrent clients.

## Simulator

The hardware-free CLI sends timestamped fixture traces to check-in and ingest:

```sh
cd server
go run ./cmd/upsim -server http://upsmond:8080 -token <join-token> -device ups-lab -scenario outage
```

Scenarios are `normal`, `outage`, `low-battery`, and `recovery`.

## MQTT topics (device → broker)

- `upsmon/<device>/availability` — `online`/`offline` (retained, LWT)
- `upsmon/<device>/state/<metric>` — retained values, rate-limited per sensor
- `<ha_prefix>/sensor|binary_sensor/<device>_<metric>/config` — HA discovery
