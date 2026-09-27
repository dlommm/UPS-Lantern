#include "ups_hid.h"

#include <math.h>
#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/hid_usage_keyboard.h" // pulls in hid.h report type enums

#include "app_cfg.h"
#include "ups_core.h"
#include "ota_client.h"
#include "hid_rd_parse.h"

static const char *TAG = "ups_hid";

// USB vendor IDs
#define VID_APC        0x051D
#define VID_CYBERPOWER 0x0764
#define VID_EATON_MGE  0x0463
#define VID_TRIPPLITE  0x09AE
#define VID_BELKIN     0x050D
#define VID_LIEBERT    0x10AF

// PDC collection contexts (usage within pages 0x84/0x85)
#define CTX_BATT_SYS 0x10
#define CTX_BATTERY  0x12
#define CTX_INPUT    0x1A
#define CTX_OUTPUT   0x1C
#define CTX_SUMMARY  0x24

#define MAX_RD_LEN 2048

typedef struct {
    hid_host_device_handle_t dev;
    hid_rd_t rd;
    uint8_t raw_rd[MAX_RD_LEN];
    size_t raw_rd_len;
    uint16_t vid, pid;
    bool has_direct_watts; // descriptor exposes ActivePower
    float nominal_w;
    float load_pct;
    bool have_nominal, have_load;
    int beeper; // cached: 1 enabled, 0 disabled, -1 unknown
} ups_dev_t;

static ups_dev_t s_ups;
static SemaphoreHandle_t s_dev_lock;
static TaskHandle_t s_poll_task;

static void beeper_refresh(void);

// Connected-device events are handed to this queue: the HID driver invokes
// its callback from its own task, and opening/descriptor fetches block on
// control transfers serviced by that very task — doing the work inline
// deadlocks. A separate worker task performs the attach.
static QueueHandle_t s_attach_queue;

// ---------- vendor naming + quirks ----------

static const char *vendor_name(uint16_t vid)
{
    switch (vid) {
    case VID_APC: return "APC";
    case VID_CYBERPOWER: return "CyberPower";
    case VID_EATON_MGE: return "Eaton/MGE";
    case VID_TRIPPLITE: return "Tripp Lite";
    case VID_BELKIN: return "Belkin";
    case VID_LIEBERT: return "Liebert";
    default: return "Generic";
    }
}

// Post-scale sanity fixes, modeled on NUT's per-vendor subdriver corrections.
// Mains voltage in wrong decade is the most common defect (bad unit exponent).
static float apply_quirks(uint16_t vid, ups_field_t field, float v)
{
    switch (field) {
    case UPS_F_INPUT_VOLTAGE:
    case UPS_F_OUTPUT_VOLTAGE:
        // Mains is 100–250 V worldwide. CyberPower and some Tripp Lite units
        // misdeclare the exponent by one decade in either direction.
        if (v > 0 && v < 26) return v * 10.0f;
        if (v > 500 && v < 2600) return v / 10.0f;
        return v;
    case UPS_F_TEMPERATURE_C:
        // Reported in Kelvin (per HID unit system) more often than Celsius.
        if (v > 200) return v - 273.15f;
        return v;
    case UPS_F_BATTERY_PCT:
    case UPS_F_LOAD_PCT:
        if (v > 100) return 100.0f;
        if (v < 0) return 0.0f;
        return v;
    default:
        return v;
    }
}

// ---------- usage mapping ----------

// Map (page, usage, context) to a canonical field. Returns UPS_F_MAX for
// usages we don't track.
static ups_field_t map_usage(uint16_t page, uint16_t usage, uint16_t ctx)
{
    if (page == 0x84) {
        switch (usage) {
        case 0x30: // Voltage
            if (ctx == CTX_INPUT) return UPS_F_INPUT_VOLTAGE;
            if (ctx == CTX_OUTPUT) return UPS_F_OUTPUT_VOLTAGE;
            if (ctx == CTX_BATTERY || ctx == CTX_BATT_SYS || ctx == CTX_SUMMARY)
                return UPS_F_BATTERY_VOLTAGE;
            return UPS_F_MAX;
        case 0x32: // Frequency
            if (ctx == CTX_OUTPUT) return UPS_F_OUTPUT_FREQ;
            return UPS_F_INPUT_FREQ;
        case 0x34: return UPS_F_OUTPUT_WATTS;     // ActivePower
        case 0x35: return UPS_F_LOAD_PCT;         // PercentLoad
        case 0x36: return UPS_F_TEMPERATURE_C;
        case 0x44: return UPS_F_NOMINAL_POWER_W;  // ConfigActivePower
        case 0x65: return UPS_F_OVERLOAD;
        case 0x69: return UPS_F_SHUTDOWN_IMMINENT;
        default: return UPS_F_MAX;
        }
    }
    if (page == 0x85) {
        switch (usage) {
        case 0x42: return UPS_F_LOW_BATTERY;   // BelowRemainingCapacityLimit
        case 0x44: return UPS_F_CHARGING;
        case 0x45: return UPS_F_DISCHARGING;
        case 0x4B: return UPS_F_NEED_REPLACEMENT;
        case 0x66: return UPS_F_BATTERY_PCT;   // RemainingCapacity
        case 0x68: return UPS_F_RUNTIME_S;     // RunTimeToEmpty
        case 0xD0: return UPS_F_AC_PRESENT;
        default: return UPS_F_MAX;
        }
    }
    return UPS_F_MAX;
}

static void submit_value(ups_field_t field, float scaled)
{
    scaled = apply_quirks(s_ups.vid, field, scaled);
    ups_core_submit(field, scaled);

    // Derive watts from load% x nominal when the UPS doesn't report power.
    if (!s_ups.has_direct_watts) {
        if (field == UPS_F_NOMINAL_POWER_W) {
            s_ups.nominal_w = scaled;
            s_ups.have_nominal = true;
        } else if (field == UPS_F_LOAD_PCT) {
            s_ups.load_pct = scaled;
            s_ups.have_load = true;
        } else {
            return;
        }
        if (s_ups.have_nominal && s_ups.have_load) {
            ups_core_submit(UPS_F_OUTPUT_WATTS,
                            roundf(s_ups.load_pct * s_ups.nominal_w) / 100.0f);
        }
    }
}

// Parse one report payload (report ID already stripped) against the field table.
static void process_report(uint8_t report_id, hid_rtype_t rtype,
                           const uint8_t *payload, size_t len)
{
    for (size_t i = 0; i < s_ups.rd.nfields; i++) {
        const hid_field_t *f = &s_ups.rd.fields[i];
        if (f->report_id != report_id || f->rtype != rtype) continue;

        ups_field_t field = map_usage(f->usage_page, f->usage, f->parent_usage);
        if (field == UPS_F_MAX) continue;

        int32_t raw;
        if (!hid_field_extract(f, payload, len, &raw)) continue;

        float v;
        if (ups_field_is_flag(field)) {
            v = raw ? 1.0f : 0.0f;
        } else {
            v = (float)raw * powf(10.0f, f->unit_exp);
        }
        submit_value(field, v);
    }
}

// ---------- polling task ----------

// GET_REPORT(Feature) every hid_poll_ms for each feature report that carries a
// mapped field. Values the UPS pushes spontaneously arrive via the interrupt
// endpoint callback in parallel.
static void poll_task(void *arg)
{
    while (true) {
        ota_client_usb_heartbeat();
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        uint32_t interval = cfg.hid_poll_ms;

        // Collect the feature report IDs to poll (lock held briefly). Indexed
        // by the 8-bit report ID, which can exceed the field count (APC uses
        // IDs above 0x80).
        uint8_t report_ids[256];
        uint8_t payload_lens[256];
        size_t n_reports = 0;
        bool uses_ids = false;
        hid_host_device_handle_t dev;

        xSemaphoreTake(s_dev_lock, portMAX_DELAY);
        dev = s_ups.dev;
        if (dev) {
            uses_ids = s_ups.rd.uses_report_ids;
            uint8_t seen[256] = {0};
            for (size_t i = 0; i < s_ups.rd.nfields; i++) {
                const hid_field_t *f = &s_ups.rd.fields[i];
                if (f->rtype != HID_RTYPE_FEATURE) continue;
                if (map_usage(f->usage_page, f->usage, f->parent_usage) == UPS_F_MAX)
                    continue;
                if (seen[f->report_id]) continue;
                seen[f->report_id] = 1;
                size_t plen =
                    hid_rd_report_size(&s_ups.rd, f->report_id, HID_RTYPE_FEATURE);
                if (plen == 0 || plen > 64) continue;
                report_ids[n_reports] = f->report_id;
                payload_lens[n_reports] = (uint8_t)plen;
                n_reports++;
            }
        }
        xSemaphoreGive(s_dev_lock);

        for (size_t i = 0; i < n_reports; i++) {
            uint8_t buf[65];
            size_t len = payload_lens[i] + (uses_ids ? 1 : 0);
            esp_err_t err = hid_class_request_get_report(
                dev, HID_REPORT_TYPE_FEATURE, report_ids[i], buf, &len);
            if (err == ESP_OK) {
                xSemaphoreTake(s_dev_lock, portMAX_DELAY);
                if (s_ups.dev == dev) {
                    const uint8_t *payload = uses_ids && len > 0 ? buf + 1 : buf;
                    size_t plen = uses_ids && len > 0 ? len - 1 : len;
                    process_report(report_ids[i], HID_RTYPE_FEATURE, payload, plen);
                }
                xSemaphoreGive(s_dev_lock);
            }
            // Gentle pacing — some UPS firmwares (CyberPower) choke on
            // back-to-back control requests.
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        vTaskDelay(pdMS_TO_TICKS(dev ? interval : 1000));
    }
}

// ---------- HID host callbacks ----------

static void wchar_to_utf8(char *dst, size_t cap, const wchar_t *src)
{
    size_t i = 0;
    while (src && src[i] && i + 1 < cap) {
        dst[i] = (src[i] < 0x80) ? (char)src[i] : '?';
        i++;
    }
    dst[i] = '\0';
}

static void interface_event_cb(hid_host_device_handle_t dev,
                               const hid_host_interface_event_t event, void *arg)
{
    switch (event) {
    case HID_HOST_INTERFACE_EVENT_INPUT_REPORT: {
        uint8_t buf[65];
        size_t len = 0;
        if (hid_host_device_get_raw_input_report_data(dev, buf, sizeof(buf), &len)
                != ESP_OK || len == 0) {
            return;
        }
        xSemaphoreTake(s_dev_lock, portMAX_DELAY);
        if (s_ups.dev == dev) {
            if (s_ups.rd.uses_report_ids) {
                process_report(buf[0], HID_RTYPE_INPUT, buf + 1, len - 1);
            } else {
                process_report(0, HID_RTYPE_INPUT, buf, len);
            }
        }
        xSemaphoreGive(s_dev_lock);
        break;
    }
    case HID_HOST_INTERFACE_EVENT_DISCONNECTED: {
        ESP_LOGW(TAG, "UPS disconnected");
        xSemaphoreTake(s_dev_lock, portMAX_DELAY);
        if (s_ups.dev == dev) {
            memset(&s_ups, 0, sizeof(s_ups));
        }
        xSemaphoreGive(s_dev_lock);
        hid_host_device_close(dev);
        ups_info_t info = {.attached = false};
        ups_core_set_info(&info);
        break;
    }
    case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
        ESP_LOGW(TAG, "HID transfer error");
        break;
    default:
        break;
    }
}

// Runs in the attach worker task — safe to block on control transfers here.
static void handle_device_connected(hid_host_device_handle_t dev)
{
    const hid_host_device_config_t dev_config = {
        .callback = interface_event_cb,
        .callback_arg = NULL,
    };
    esp_err_t err = hid_host_device_open(dev, &dev_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to open HID device: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "HID device opened, fetching report descriptor");

    size_t rd_len = 0;
    uint8_t *rd = hid_host_get_report_descriptor(dev, &rd_len);
    if (!rd || rd_len == 0) {
        ESP_LOGE(TAG, "no report descriptor");
        hid_host_device_close(dev);
        return;
    }

    hid_host_dev_info_t dev_info = {0};
    hid_host_get_device_info(dev, &dev_info);

    // CyberPower CP1500 (0764:0501) swaps its manufacturer/product string
    // descriptor indexes.
    if (dev_info.VID == VID_CYBERPOWER && dev_info.PID == 0x0501) {
        wchar_t tmp[sizeof(dev_info.iManufacturer) / sizeof(wchar_t)];
        memcpy(tmp, dev_info.iManufacturer, sizeof(tmp));
        memcpy(dev_info.iManufacturer, dev_info.iProduct, sizeof(tmp));
        memcpy(dev_info.iProduct, tmp, sizeof(tmp));
    }

    xSemaphoreTake(s_dev_lock, portMAX_DELAY);
    memset(&s_ups, 0, sizeof(s_ups));
    s_ups.vid = dev_info.VID;
    s_ups.pid = dev_info.PID;
    s_ups.raw_rd_len = rd_len < MAX_RD_LEN ? rd_len : MAX_RD_LEN;
    memcpy(s_ups.raw_rd, rd, s_ups.raw_rd_len);

    int nfields = hid_rd_parse(rd, rd_len, &s_ups.rd);
    for (size_t i = 0; i < s_ups.rd.nfields; i++) {
        const hid_field_t *f = &s_ups.rd.fields[i];
        if (f->usage_page == 0x84 && f->usage == 0x34) s_ups.has_direct_watts = true;
    }
    s_ups.dev = dev;
    xSemaphoreGive(s_dev_lock);

    ups_info_t info = {.attached = true, .vid = dev_info.VID, .pid = dev_info.PID};
    strlcpy(info.vendor, vendor_name(dev_info.VID), sizeof(info.vendor));
    wchar_to_utf8(info.manufacturer, sizeof(info.manufacturer), dev_info.iManufacturer);
    wchar_to_utf8(info.product, sizeof(info.product), dev_info.iProduct);
    wchar_to_utf8(info.serial, sizeof(info.serial), dev_info.iSerialNumber);
    ups_core_set_info(&info);

    ESP_LOGI(TAG, "UPS attached: %04x:%04x %s (%d HID fields, direct watts: %s)",
             dev_info.VID, dev_info.PID, info.vendor, nfields,
             s_ups.has_direct_watts ? "yes" : "derived");

    hid_host_device_start(dev);
    beeper_refresh();
}

static void attach_task(void *arg)
{
    hid_host_device_handle_t dev;
    while (true) {
        if (xQueueReceive(s_attach_queue, &dev, portMAX_DELAY) == pdTRUE) {
            handle_device_connected(dev);
        }
    }
}

// Invoked from the HID driver's own task — must not block; queue and return.
static void device_event_cb(hid_host_device_handle_t dev,
                            const hid_host_driver_event_t event, void *arg)
{
    if (event != HID_HOST_DRIVER_EVENT_CONNECTED) return;
    ESP_LOGI(TAG, "USB HID device connected, queuing attach");
    if (xQueueSend(s_attach_queue, &dev, 0) != pdTRUE) {
        ESP_LOGE(TAG, "attach queue full");
    }
}

// ---------- USB host library plumbing ----------

static void usb_lib_task(void *arg)
{
    while (true) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

esp_err_t ups_hid_start(void)
{
    s_dev_lock = xSemaphoreCreateMutex();
    if (!s_dev_lock) return ESP_ERR_NO_MEM;
    s_attach_queue = xQueueCreate(4, sizeof(hid_host_device_handle_t));
    if (!s_attach_queue) return ESP_ERR_NO_MEM;
    xTaskCreate(attach_task, "ups_attach", 5120, NULL, 9, NULL);

    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    xTaskCreate(usb_lib_task, "usb_events", 4096, NULL, 10, NULL);

    const hid_host_driver_config_t hid_config = {
        .create_background_task = true,
        .task_priority = 9,
        .stack_size = 6144,
        .core_id = tskNO_AFFINITY,
        .callback = device_event_cb,
        .callback_arg = NULL,
    };
    ESP_ERROR_CHECK(hid_host_install(&hid_config));

    xTaskCreate(poll_task, "ups_poll", 6144, NULL, 8, &s_poll_task);
    ESP_LOGI(TAG, "USB host ready, waiting for UPS");
    return ESP_OK;
}

// ---------- UPS control (writable HID Power Device features) ----------

// PDC-defined values for the writable control usages.
#define TEST_QUICK 1
#define TEST_DEEP 2
#define BEEPER_DISABLED 1
#define BEEPER_ENABLED 2

// Find a feature field by (page, usage); returns a copy. Lock held by caller.
static bool find_feature(uint16_t page, uint16_t usage, hid_field_t *out)
{
    for (size_t i = 0; i < s_ups.rd.nfields; i++) {
        const hid_field_t *f = &s_ups.rd.fields[i];
        if (f->rtype == HID_RTYPE_FEATURE && f->usage_page == page &&
            f->usage == usage) {
            *out = *f;
            return true;
        }
    }
    return false;
}

// Read-modify-write a feature report field with an 8-bit value.
static esp_err_t write_feature(uint16_t page, uint16_t usage, uint8_t value)
{
    hid_field_t f;
    hid_host_device_handle_t dev;
    bool uses_ids;
    size_t payload_len;

    xSemaphoreTake(s_dev_lock, portMAX_DELAY);
    dev = s_ups.dev;
    bool found = dev && find_feature(page, usage, &f);
    uses_ids = s_ups.rd.uses_report_ids;
    payload_len = found ? hid_rd_report_size(&s_ups.rd, f.report_id,
                                             HID_RTYPE_FEATURE) : 0;
    xSemaphoreGive(s_dev_lock);

    if (!found) return dev ? ESP_ERR_NOT_FOUND : ESP_ERR_INVALID_STATE;
    if (payload_len == 0 || payload_len > 63) return ESP_ERR_INVALID_SIZE;

    uint8_t buf[65] = {0};
    size_t len = payload_len + (uses_ids ? 1 : 0);
    // Read the current report so sibling fields keep their values.
    if (hid_class_request_get_report(dev, HID_REPORT_TYPE_FEATURE, f.report_id,
                                     buf, &len) != ESP_OK) {
        memset(buf, 0, sizeof(buf));
        len = payload_len + (uses_ids ? 1 : 0);
    }
    uint8_t *payload = uses_ids ? buf + 1 : buf;
    if (uses_ids) buf[0] = f.report_id;

    // Set the field's bits (byte-aligned fields are the norm here).
    for (uint8_t b = 0; b < f.bit_size && b < 8; b++) {
        size_t bit = f.bit_offset + b;
        if (value & (1u << b)) payload[bit / 8] |= (1u << (bit % 8));
        else payload[bit / 8] &= ~(1u << (bit % 8));
    }

    esp_err_t err = hid_class_request_set_report(
        dev, HID_REPORT_TYPE_FEATURE, f.report_id, buf, len);
    ESP_LOGI(TAG, "SET_REPORT usage %02x:%02x = %u -> %s", page, usage, value,
             esp_err_to_name(err));
    return err;
}

// Read a feature field's current value; -1 on failure.
static int read_feature(uint16_t page, uint16_t usage)
{
    hid_field_t f;
    hid_host_device_handle_t dev;
    bool uses_ids;
    size_t payload_len;

    xSemaphoreTake(s_dev_lock, portMAX_DELAY);
    dev = s_ups.dev;
    bool found = dev && find_feature(page, usage, &f);
    uses_ids = s_ups.rd.uses_report_ids;
    payload_len = found ? hid_rd_report_size(&s_ups.rd, f.report_id,
                                             HID_RTYPE_FEATURE) : 0;
    xSemaphoreGive(s_dev_lock);

    if (!found || payload_len == 0 || payload_len > 63) return -1;

    uint8_t buf[65] = {0};
    size_t len = payload_len + (uses_ids ? 1 : 0);
    if (hid_class_request_get_report(dev, HID_REPORT_TYPE_FEATURE, f.report_id,
                                     buf, &len) != ESP_OK) {
        return -1;
    }
    int32_t v;
    const uint8_t *payload = uses_ids && len > 0 ? buf + 1 : buf;
    size_t plen = uses_ids && len > 0 ? len - 1 : len;
    if (!hid_field_extract(&f, payload, plen, &v)) return -1;
    return (int)v;
}

esp_err_t ups_hid_self_test(bool deep)
{
    return write_feature(0x84, 0x58, deep ? TEST_DEEP : TEST_QUICK);
}

esp_err_t ups_hid_set_beeper(bool enable)
{
    esp_err_t err =
        write_feature(0x84, 0x5A, enable ? BEEPER_ENABLED : BEEPER_DISABLED);
    if (err == ESP_OK) s_ups.beeper = enable ? 1 : 0;
    return err;
}

// Cached (refreshed at attach and on set) — a control transfer per status
// poll would hammer the UPS.
int ups_hid_beeper_state(void)
{
    return s_ups.dev ? s_ups.beeper : -1;
}

static void beeper_refresh(void)
{
    int v = read_feature(0x84, 0x5A);
    s_ups.beeper = v < 0 ? -1 : (v == BEEPER_ENABLED ? 1 : 0);
}

size_t ups_hid_descriptor_hex(char *buf, size_t cap)
{
    xSemaphoreTake(s_dev_lock, portMAX_DELAY);
    size_t n = s_ups.raw_rd_len;
    if (n * 2 + 1 > cap) n = (cap - 1) / 2;
    for (size_t i = 0; i < n; i++) {
        sprintf(buf + i * 2, "%02x", s_ups.raw_rd[i]);
    }
    buf[n * 2] = '\0';
    xSemaphoreGive(s_dev_lock);
    return n * 2;
}
