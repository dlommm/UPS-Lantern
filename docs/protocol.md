# Device ↔ Server protocol

All device traffic is HTTP to the fleet server, authenticated with
`Authorization: Bearer <join-token>` and identified by `X-Device-Id: <hostname>`.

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

## POST /api/v1/checkin — health up, config/OTA down (every 60 s)

Request JSON: `device`, `name`, `fw`, `ip`, `uptime_s`, `heap_free`, `rssi`,
`buffered`, `dropped`, `config_rev`, `mqtt_connected`, `ota_state`,
optional `ups {vendor, product, serial}`.

Response JSON (all fields optional):

```json
{
  "config": { "mqtt_uri": "...", "upload_mode": 0 },
  "config_rev": 7,
  "ota": { "version": "0.2.0", "url": "http://server:8080/firmware/0.2.0/ups_monitor.bin" }
}
```

`config` is present only when `config_rev` differs from what the device
reported — the device merges it (same keys as its own `/api/v1/config` API)
and remembers the new revision. `ota` is present when the device's firmware
differs from its target version.

## MQTT topics (device → broker)

- `upsmon/<device>/availability` — `online`/`offline` (retained, LWT)
- `upsmon/<device>/state/<metric>` — retained values, rate-limited per sensor
- `<ha_prefix>/sensor|binary_sensor/<device>_<metric>/config` — HA discovery
