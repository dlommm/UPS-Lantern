#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Canonical UPS fields. Order is part of the upload wire protocol — append only.
typedef enum {
    UPS_F_INPUT_VOLTAGE = 0,
    UPS_F_OUTPUT_VOLTAGE,
    UPS_F_INPUT_FREQ,
    UPS_F_OUTPUT_FREQ,
    UPS_F_LOAD_PCT,
    UPS_F_OUTPUT_WATTS,     // derived: load% x nominal W when not reported directly
    UPS_F_NOMINAL_POWER_W,  // ConfigActivePower
    UPS_F_BATTERY_PCT,
    UPS_F_RUNTIME_S,
    UPS_F_BATTERY_VOLTAGE,
    UPS_F_TEMPERATURE_C,
    // Status flags (0/1)
    UPS_F_AC_PRESENT,
    UPS_F_CHARGING,
    UPS_F_DISCHARGING,
    UPS_F_LOW_BATTERY,
    UPS_F_OVERLOAD,
    UPS_F_NEED_REPLACEMENT,
    UPS_F_SHUTDOWN_IMMINENT,
    // Derived on-device: integral of output watts (persisted across reboots).
    UPS_F_ENERGY_WH,
    UPS_F_MAX,
} ups_field_t;

// One recorded change, as stored in the high-res ring buffer.
typedef struct {
    int64_t ts_us;    // esp_timer time; epoch mapping is handled by net_stream
    float value;
    uint8_t field;    // ups_field_t
    uint8_t _pad[3];
} ups_record_t;

typedef struct {
    float value;
    int64_t ts_us;   // when it last changed (0 = never seen)
    bool seen;
    int64_t read_us; // last successful reading, including unchanged values
} ups_field_state_t;

// Descriptive info about the attached UPS.
typedef struct {
    bool attached;
    uint16_t vid;
    uint16_t pid;
    char vendor[13];      // resolved from quirks table
    char manufacturer[64];
    char product[64];
    char serial[64];
} ups_info_t;

typedef void (*ups_change_cb_t)(ups_field_t field, float value, int64_t ts_us, void *arg);

// Allocate the ring buffer (PSRAM when available) and reset state.
esp_err_t ups_core_init(void);

// Submit a value read from the UPS. Records + notifies only on change.
void ups_core_submit(ups_field_t field, float value);

// Attach/detach bookkeeping (called by ups_hid).
void ups_core_set_info(const ups_info_t *info);
void ups_core_get_info(ups_info_t *out);

// Snapshot of one field / all fields.
void ups_core_get_state(ups_field_state_t out[UPS_F_MAX]);

// Subscribe to change notifications (MQTT, web UI SSE). Max 4 subscribers.
esp_err_t ups_core_subscribe(ups_change_cb_t cb, void *arg);

// --- Ring buffer access (consumed by net_stream) ---

// Number of records currently buffered (unconsumed).
size_t ups_core_pending(void);

// Copy up to cap records starting at the read cursor WITHOUT consuming them.
size_t ups_core_peek(ups_record_t *out, size_t cap);

// Consume n records (after the server acked them).
void ups_core_consume(size_t n);

// Lease is released by consume (including consume(0)); compaction never moves it.
size_t ups_core_capacity(void);
int64_t ups_core_last_read_us(void);
bool ups_core_stale(void);
uint32_t ups_core_reconnects(void);
uint32_t ups_core_critical_dropped(void);
// Persist a bounded snapshot with clock provenance; called by uploader task.
void ups_core_checkpoint(void);

// Total records dropped due to overflow since boot (decimation counter).
uint32_t ups_core_dropped(void);

// Canonical metric name for a field ("output_watts", ...). NULL if out of range.
const char *ups_field_name(ups_field_t field);

// True for 0/1 status fields.
bool ups_field_is_flag(ups_field_t field);

#ifdef __cplusplus
}
#endif
