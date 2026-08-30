#include "ups_core.h"

#include <math.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "ups_core";

// ~64k records ≈ 768 KB of PSRAM ≈ many hours of change history at realistic
// UPS change rates. Falls back to a small internal-RAM buffer without PSRAM.
#define RING_CAP_PSRAM (64 * 1024)
#define RING_CAP_INTERNAL 2048

#define MAX_SUBS 4

static const char *s_field_names[UPS_F_MAX] = {
    [UPS_F_INPUT_VOLTAGE] = "input_voltage",
    [UPS_F_OUTPUT_VOLTAGE] = "output_voltage",
    [UPS_F_INPUT_FREQ] = "input_frequency",
    [UPS_F_OUTPUT_FREQ] = "output_frequency",
    [UPS_F_LOAD_PCT] = "load_percent",
    [UPS_F_OUTPUT_WATTS] = "output_watts",
    [UPS_F_NOMINAL_POWER_W] = "nominal_power_watts",
    [UPS_F_BATTERY_PCT] = "battery_percent",
    [UPS_F_RUNTIME_S] = "runtime_seconds",
    [UPS_F_BATTERY_VOLTAGE] = "battery_voltage",
    [UPS_F_TEMPERATURE_C] = "temperature_c",
    [UPS_F_AC_PRESENT] = "ac_present",
    [UPS_F_CHARGING] = "charging",
    [UPS_F_DISCHARGING] = "discharging",
    [UPS_F_LOW_BATTERY] = "low_battery",
    [UPS_F_OVERLOAD] = "overload",
    [UPS_F_NEED_REPLACEMENT] = "battery_needs_replacement",
    [UPS_F_SHUTDOWN_IMMINENT] = "shutdown_imminent",
    [UPS_F_ENERGY_WH] = "energy_wh",
};

static ups_field_state_t s_state[UPS_F_MAX];
static ups_info_t s_info;
static SemaphoreHandle_t s_lock;

static ups_record_t *s_ring;
static size_t s_ring_cap;
static size_t s_head; // next write slot
static size_t s_tail; // next unconsumed record
static size_t s_count;
static uint32_t s_dropped;

static ups_change_cb_t s_subs[MAX_SUBS];
static void *s_sub_args[MAX_SUBS];
static int s_nsubs;

static void energy_restore(void);
static void energy_integrate(float watts, int64_t now_us);
static double s_energy_wh;
static double s_energy_saved_wh;
static float s_last_watts = -1;
static int64_t s_last_watts_us;

esp_err_t ups_core_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    s_ring_cap = RING_CAP_PSRAM;
    s_ring = heap_caps_malloc(s_ring_cap * sizeof(ups_record_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring) {
        s_ring_cap = RING_CAP_INTERNAL;
        s_ring = heap_caps_malloc(s_ring_cap * sizeof(ups_record_t), MALLOC_CAP_8BIT);
        ESP_LOGW(TAG, "no PSRAM; using small internal ring (%u records)",
                 (unsigned)s_ring_cap);
    }
    if (!s_ring) return ESP_ERR_NO_MEM;

    memset(s_state, 0, sizeof(s_state));
    energy_restore();
    ESP_LOGI(TAG, "ring buffer ready: %u records (%u KB), energy=%u Wh",
             (unsigned)s_ring_cap,
             (unsigned)(s_ring_cap * sizeof(ups_record_t) / 1024),
             (unsigned)s_energy_wh);
    return ESP_OK;
}

// Called with the lock held. Overflow policy: decimate the oldest half of the
// backlog by dropping every other record — the buffer never grows, the device
// never OOMs, and long outages retain thinned (not truncated) history.
static void ring_make_room(void)
{
    size_t to_scan = s_count / 2;
    size_t kept = 0;
    size_t src = s_tail;
    size_t dst = s_tail;
    for (size_t i = 0; i < to_scan; i++) {
        if (i % 2 == 0) { // keep even-indexed records
            if (src != dst) s_ring[dst] = s_ring[src];
            dst = (dst + 1) % s_ring_cap;
            kept++;
        }
        src = (src + 1) % s_ring_cap;
    }
    // Shift the untouched newer half down to stay contiguous.
    size_t remaining = s_count - to_scan;
    for (size_t i = 0; i < remaining; i++) {
        if (src != dst) s_ring[dst] = s_ring[src];
        src = (src + 1) % s_ring_cap;
        dst = (dst + 1) % s_ring_cap;
    }
    size_t removed = to_scan - kept;
    s_dropped += removed;
    s_count -= removed;
    s_head = (s_tail + s_count) % s_ring_cap;
    ESP_LOGW(TAG, "ring full: decimated %u old records (total dropped %u)",
             (unsigned)removed, (unsigned)s_dropped);
}

// --- Energy accumulation: Wh = ∫ watts dt, integrated on every watts
// reading (not only changes), persisted to NVS every 10 Wh. ---
static void energy_persist(void)
{
    nvs_handle_t h;
    if (nvs_open("ups_energy", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, "wh", (uint32_t)s_energy_wh);
        nvs_commit(h);
        nvs_close(h);
    }
    s_energy_saved_wh = s_energy_wh;
}

static void energy_restore(void)
{
    nvs_handle_t h;
    if (nvs_open("ups_energy", NVS_READONLY, &h) == ESP_OK) {
        uint32_t wh;
        if (nvs_get_u32(h, "wh", &wh) == ESP_OK) {
            s_energy_wh = s_energy_saved_wh = wh;
        }
        nvs_close(h);
    }
}

// Called (outside the state lock) for every OUTPUT_WATTS reading.
static void energy_integrate(float watts, int64_t now_us)
{
    if (s_last_watts >= 0 && now_us > s_last_watts_us) {
        int64_t dt = now_us - s_last_watts_us;
        if (dt < 3600LL * 1000000) { // ignore absurd gaps (clock issues)
            s_energy_wh += (double)s_last_watts * dt / 3.6e9;
        }
    }
    s_last_watts = watts;
    s_last_watts_us = now_us;

    float whole = (float)(uint64_t)s_energy_wh;
    ups_core_submit(UPS_F_ENERGY_WH, whole);
    if (s_energy_wh - s_energy_saved_wh >= 10.0) energy_persist();
}

void ups_core_submit(ups_field_t field, float value)
{
    if (field >= UPS_F_MAX) return;
    int64_t now = esp_timer_get_time();

    ups_change_cb_t subs[MAX_SUBS];
    void *sub_args[MAX_SUBS];
    int nsubs = 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = !s_state[field].seen || s_state[field].value != value;
    if (changed) {
        s_state[field].value = value;
        s_state[field].ts_us = now;
        s_state[field].seen = true;

        if (s_count == s_ring_cap) ring_make_room();
        s_ring[s_head] = (ups_record_t){.ts_us = now, .value = value,
                                        .field = (uint8_t)field};
        s_head = (s_head + 1) % s_ring_cap;
        s_count++;

        nsubs = s_nsubs;
        memcpy(subs, s_subs, sizeof(subs));
        memcpy(sub_args, s_sub_args, sizeof(sub_args));
    }
    xSemaphoreGive(s_lock);

    // Notify outside the lock.
    for (int i = 0; i < nsubs; i++) {
        subs[i](field, value, now, sub_args[i]);
    }

    // Energy integrates on every watts reading (safe here: lock released,
    // and the recursive submit targets a different field).
    if (field == UPS_F_OUTPUT_WATTS) energy_integrate(value, now);
}

void ups_core_set_info(const ups_info_t *info)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_info = *info;
    if (!info->attached) {
        // Values are stale once the UPS is gone.
        for (int i = 0; i < UPS_F_MAX; i++) s_state[i].seen = false;
    }
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "UPS %s: %s %s", info->attached ? "attached" : "detached",
             info->manufacturer, info->product);
}

void ups_core_get_info(ups_info_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_info;
    xSemaphoreGive(s_lock);
}

void ups_core_get_state(ups_field_state_t out[UPS_F_MAX])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out, s_state, sizeof(s_state));
    xSemaphoreGive(s_lock);
}

esp_err_t ups_core_subscribe(ups_change_cb_t cb, void *arg)
{
    esp_err_t err = ESP_ERR_NO_MEM;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_nsubs < MAX_SUBS) {
        s_subs[s_nsubs] = cb;
        s_sub_args[s_nsubs] = arg;
        s_nsubs++;
        err = ESP_OK;
    }
    xSemaphoreGive(s_lock);
    return err;
}

size_t ups_core_pending(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_count;
    xSemaphoreGive(s_lock);
    return n;
}

size_t ups_core_peek(ups_record_t *out, size_t cap)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_count < cap ? s_count : cap;
    for (size_t i = 0; i < n; i++) {
        out[i] = s_ring[(s_tail + i) % s_ring_cap];
    }
    xSemaphoreGive(s_lock);
    return n;
}

void ups_core_consume(size_t n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (n > s_count) n = s_count;
    s_tail = (s_tail + n) % s_ring_cap;
    s_count -= n;
    xSemaphoreGive(s_lock);
}

uint32_t ups_core_dropped(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t d = s_dropped;
    xSemaphoreGive(s_lock);
    return d;
}

const char *ups_field_name(ups_field_t field)
{
    if (field >= UPS_F_MAX) return NULL;
    return s_field_names[field];
}

bool ups_field_is_flag(ups_field_t field)
{
    return field >= UPS_F_AC_PRESENT && field <= UPS_F_SHUTDOWN_IMMINENT;
}
