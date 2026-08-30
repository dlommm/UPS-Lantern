#include "ups_hid.h"

#include <math.h>
#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "usb/usb_host.h"
#include "usb/hid_host.h"
#include "usb/hid_usage_keyboard.h" // pulls in hid.h report type enums

#include "app_cfg.h"
#include "ups_core.h"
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
} ups_dev_t;

static ups_dev_t s_ups;
static SemaphoreHandle_t s_dev_lock;
static TaskHandle_t s_poll_task;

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
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        uint32_t interval = cfg.hid_poll_ms;

        xSemaphoreTake(s_dev_lock, portMAX_DELAY);
        hid_host_device_handle_t dev = s_ups.dev;
        if (dev) {
            uint8_t seen[HID_MAX_FIELDS] = {0};
            for (size_t i = 0; i < s_ups.rd.nfields; i++) {
                const hid_field_t *f = &s_ups.rd.fields[i];
                if (f->rtype != HID_RTYPE_FEATURE) continue;
                if (map_usage(f->usage_page, f->usage, f->parent_usage) == UPS_F_MAX)
                    continue;
                if (seen[f->report_id]) continue;
                seen[f->report_id] = 1;

                size_t payload_len =
                    hid_rd_report_size(&s_ups.rd, f->report_id, HID_RTYPE_FEATURE);
                if (payload_len == 0 || payload_len > 64) continue;

                uint8_t buf[65];
                size_t len = payload_len + (s_ups.rd.uses_report_ids ? 1 : 0);
                esp_err_t err = hid_class_request_get_report(
                    dev, HID_REPORT_TYPE_FEATURE, f->report_id, buf, &len);
                if (err != ESP_OK) continue;

                const uint8_t *payload = buf;
                size_t plen = len;
                if (s_ups.rd.uses_report_ids && len > 0) {
                    payload = buf + 1;
                    plen = len - 1;
                }
                process_report(f->report_id, HID_RTYPE_FEATURE, payload, plen);
            }
        }
        xSemaphoreGive(s_dev_lock);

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

static void device_event_cb(hid_host_device_handle_t dev,
                            const hid_host_driver_event_t event, void *arg)
{
    if (event != HID_HOST_DRIVER_EVENT_CONNECTED) return;

    const hid_host_device_config_t dev_config = {
        .callback = interface_event_cb,
        .callback_arg = NULL,
    };
    if (hid_host_device_open(dev, &dev_config) != ESP_OK) {
        ESP_LOGE(TAG, "failed to open HID device");
        return;
    }

    size_t rd_len = 0;
    uint8_t *rd = hid_host_get_report_descriptor(dev, &rd_len);
    if (!rd || rd_len == 0) {
        ESP_LOGE(TAG, "no report descriptor");
        hid_host_device_close(dev);
        return;
    }

    hid_host_dev_info_t dev_info = {0};
    hid_host_get_device_info(dev, &dev_info);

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
