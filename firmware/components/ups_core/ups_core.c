#include "ups_core.h"

#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include "esp_spiffs.h"
#include "app_cfg.h"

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
static uint32_t s_dropped, s_critical_dropped, s_reconnects;
static size_t s_leased;
static int64_t s_last_read;
static bool s_flash_ready;
static void history_restore(void);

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
    history_restore();
    ESP_LOGI(TAG, "ring buffer ready: %u records (%u KB), energy=%u Wh",
             (unsigned)s_ring_cap,
             (unsigned)(s_ring_cap * sizeof(ups_record_t) / 1024),
             (unsigned)s_energy_wh);
    return ESP_OK;
}

// Called with the lock held. Overflow policy: decimate the oldest half of the
// backlog by dropping every other record — the buffer never grows, the device
// never OOMs, and long outages retain thinned (not truncated) history.
static bool ring_make_room(void)
{
    // Preserve status transitions and the prefix currently being uploaded.
    // Remove alternating numeric samples in the older backlog first.
    size_t dst = s_leased, removed = 0;
    bool drop_next = true;
    for (size_t i = s_leased; i < s_count; i++) {
        ups_record_t r = s_ring[(s_tail + i) % s_ring_cap];
        bool numeric = !ups_field_is_flag(r.field);
        bool drop = numeric && drop_next && i < s_count * 3 / 4;
        if (numeric) drop_next = !drop_next;
        if (drop) removed++;
        else s_ring[(s_tail + dst++) % s_ring_cap] = r;
    }
    if (!removed) {
        // Bounded storage cannot promise unlimited critical history. Evict the
        // oldest unleased record only as a last resort and expose the loss.
        if (s_leased == s_count) return false;
        size_t victim = s_leased;
        for (size_t i = s_leased; i < s_count; i++) {
            if (!ups_field_is_flag(s_ring[(s_tail+i)%s_ring_cap].field)) {
                victim = i; break;
            }
        }
        if (ups_field_is_flag(s_ring[(s_tail+victim)%s_ring_cap].field)) s_critical_dropped++;
        for (size_t i = victim; i + 1 < s_count; i++)
            s_ring[(s_tail+i)%s_ring_cap] = s_ring[(s_tail+i+1)%s_ring_cap];
        removed = 1;
    }
    s_count -= removed;
    s_dropped += removed;
    s_head = (s_tail + s_count) % s_ring_cap;
    return true;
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
    s_state[field].read_us = now;
    if (field != UPS_F_ENERGY_WH) s_last_read = now;
    bool changed = !s_state[field].seen || s_state[field].value != value;
    if (changed) {
        s_state[field].value = value;
        s_state[field].ts_us = now;
        s_state[field].seen = true;

        if (s_count == s_ring_cap && !ring_make_room()) {
            s_dropped++;
            if (ups_field_is_flag(field)) s_critical_dropped++;
            xSemaphoreGive(s_lock);
            return;
        }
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
    if (info->attached && !s_info.attached) s_reconnects++;
    s_info = *info;
    if (!info->attached) {
        s_last_watts=-1; s_last_watts_us=0;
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
    s_leased = n;
    xSemaphoreGive(s_lock);
    return n;
}

void ups_core_consume(size_t n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (n > s_count) n = s_count;
    s_tail = (s_tail + n) % s_ring_cap;
    s_count -= n;
    s_leased = 0;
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

size_t ups_core_capacity(void) { return s_ring_cap; }
int64_t ups_core_last_read_us(void) { xSemaphoreTake(s_lock,portMAX_DELAY);int64_t v=s_last_read;xSemaphoreGive(s_lock);return v; }
uint32_t ups_core_reconnects(void) { xSemaphoreTake(s_lock,portMAX_DELAY);uint32_t v=s_reconnects;xSemaphoreGive(s_lock);return v; }
uint32_t ups_core_critical_dropped(void) { xSemaphoreTake(s_lock,portMAX_DELAY);uint32_t v=s_critical_dropped;xSemaphoreGive(s_lock);return v; }
bool ups_core_stale(void)
{
    app_cfg_t cfg; app_cfg_get(&cfg);
    int64_t limit = (int64_t)cfg.hid_poll_ms * 10000;
    if (limit < 30000000) limit = 30000000;
    int64_t last = ups_core_last_read_us();
    return !last || esp_timer_get_time() - last > limit;
}

// Two alternating files plus checksum keep the previous checkpoint recoverable
// after interrupted writes. Epoch timestamps are replayed with a zero offset.
#define HISTORY_MAX 8192
#define HISTORY_MAGIC 0x55485332u
typedef struct { uint32_t magic, generation, count, checksum; } history_header_t;
static uint32_t s_history_generation;
static int history_compare(const void *a,const void *b){int64_t x=((const ups_record_t*)a)->ts_us,y=((const ups_record_t*)b)->ts_us;return (x>y)-(x<y); }
static uint32_t history_hash(const void *data, size_t len)
{
    const unsigned char *p = data; uint32_t h = 2166136261u;
    while (len--) h = (h ^ *p++) * 16777619u;
    return h;
}
static void history_restore(void)
{
    esp_vfs_spiffs_conf_t conf = {.base_path="/history", .partition_label="storage", .max_files=3, .format_if_mount_failed=false};
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) return; // never erase existing storage automatically
    s_flash_ready = true;
    app_cfg_t cfg; app_cfg_get(&cfg);
    if (!cfg.spill_to_flash) return;
    ups_record_t *buf = heap_caps_malloc(HISTORY_MAX * sizeof(*buf), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return;
    for (int slot=0; slot<2; slot++) {
        char path[32]; snprintf(path,sizeof(path),"/history/snapshot%d",slot);
        FILE *f=fopen(path,"rb"); if (!f) continue;
        history_header_t h;
        bool ok=fread(&h,sizeof(h),1,f)==1 && h.magic==HISTORY_MAGIC && h.count<=HISTORY_MAX && h.count<=s_ring_cap;
        if (ok) ok=fread(buf,sizeof(*buf),h.count,f)==h.count && history_hash(buf,h.count*sizeof(*buf))==h.checksum;
        fclose(f);
        if (ok && h.generation>=s_history_generation) {
            memcpy(s_ring,buf,h.count*sizeof(*buf)); s_count=h.count;
            s_head=h.count%s_ring_cap; s_history_generation=h.generation;
        }
    }
    free(buf);
}
void ups_core_checkpoint(void)
{
    app_cfg_t cfg; app_cfg_get(&cfg);
    if (!cfg.spill_to_flash) return;
    if (!s_flash_ready) {
        // Formatting is explicitly authorized by enabling the optional history
        // feature, and applies only to the dedicated storage partition.
        esp_vfs_spiffs_conf_t conf={.base_path="/history",.partition_label="storage",.max_files=3,.format_if_mount_failed=true};
        if (esp_vfs_spiffs_register(&conf)!=ESP_OK) return;
        s_flash_ready=true;
    }
    struct timeval tv; gettimeofday(&tv,NULL);
    if (tv.tv_sec<1700000000) return; // cannot invent an epoch across a reboot
    int64_t off=(int64_t)tv.tv_sec*1000000+tv.tv_usec-esp_timer_get_time();
    ups_record_t *buf=heap_caps_malloc(HISTORY_MAX*sizeof(*buf), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); if (!buf) return;
    size_t n=0;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    // Reserve room for transitions before retaining the newest numeric data.
    for(size_t i=0;i<s_count && n<HISTORY_MAX;i++) {
        ups_record_t r=s_ring[(s_tail+i)%s_ring_cap];
        if (ups_field_is_flag(r.field)) buf[n++]=r;
    }
    size_t numeric_room=HISTORY_MAX-n, start=s_count>numeric_room?s_count-numeric_room:0;
    for(size_t i=start;i<s_count && n<HISTORY_MAX;i++) {
        ups_record_t r=s_ring[(s_tail+i)%s_ring_cap];
        if (!ups_field_is_flag(r.field)) buf[n++]=r;
    }
    xSemaphoreGive(s_lock);
    for(size_t i=0;i<n;i++) if (buf[i].ts_us<1700000000000000LL) buf[i].ts_us+=off;
    qsort(buf,n,sizeof(*buf),history_compare);
    history_header_t h={HISTORY_MAGIC,s_history_generation+1,n,history_hash(buf,n*sizeof(*buf))};
    char path[32];snprintf(path,sizeof(path),"/history/snapshot%u",(unsigned)(h.generation%2));
    FILE *f=fopen(path,"wb");
    if(f){bool ok=fwrite(&h,sizeof(h),1,f)==1 && fwrite(buf,sizeof(*buf),n,f)==n; if(fclose(f)==0 && ok)s_history_generation=h.generation;}
    free(buf);
}
