#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UPLOAD_MODE_REALTIME = 0, // push each change as it happens (default)
    UPLOAD_MODE_BATCHED  = 1, // flush every batch_interval_s
    UPLOAD_MODE_AUTO     = 2, // realtime, degrade to batched on poor link
} upload_mode_t;

typedef struct {
    // WiFi
    char wifi_ssid[33];
    char wifi_pass[65];
    uint8_t wifi_tx_dbm; // 0 = auto (back off on brownout, recover when stable);
                         // 8..20 = fixed dBm

    // Identity
    char hostname[32];     // mDNS + DHCP hostname, default ups-monitor-XXXX
    char device_name[49];  // friendly name shown in HA / fleet UI

    // MQTT / Home Assistant
    char mqtt_uri[129];    // e.g. mqtt://192.168.1.10:1883 or mqtts://...
    char mqtt_user[49];
    char mqtt_pass[65];
    char ha_prefix[33];    // HA discovery prefix, default "homeassistant"
    uint16_t mqtt_min_interval_ms; // per-sensor publish rate limit toward HA

    // Fleet server
    char server_url[129];  // e.g. http://192.168.1.10:8080
    char server_token[65]; // pairing token

    // High-res upload
    uint8_t  upload_mode;      // upload_mode_t
    uint16_t batch_interval_s; // used in BATCHED/AUTO modes

    // UPS polling
    uint16_t hid_poll_ms; // feature-report poll interval

    // Feature toggles
    char nut_user[33];
    char nut_pass[65];
    bool nut_enabled;     // NUT protocol server on TCP 3493
    bool spill_to_flash;  // extend outage buffer onto LittleFS

    // Device web UI auth (empty = no auth)
    char ui_pass[49];
} app_cfg_t;

// Load config from NVS (falling back to defaults). Call once at boot,
// after nvs_flash_init().
esp_err_t app_cfg_init(void);

// Thread-safe snapshot of the current config.
void app_cfg_get(app_cfg_t *out);

// Replace the current config and persist it to NVS.
esp_err_t app_cfg_set(const app_cfg_t *cfg);

// Wipe stored config (factory reset). Does not reboot.
esp_err_t app_cfg_reset(void);

// True once a WiFi SSID has been configured.
bool app_cfg_is_provisioned(void);

#ifdef __cplusplus
}
#endif
