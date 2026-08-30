#include "app_cfg_json.h"

#include <string.h>

static bool copy_str(const cJSON *obj, const char *key, char *dst, size_t cap)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item)) return false;
    if (strncmp(dst, item->valuestring, cap) == 0) return false;
    strlcpy(dst, item->valuestring, cap);
    return true;
}

static bool copy_u16(const cJSON *obj, const char *key, uint16_t *dst,
                     uint16_t lo, uint16_t hi)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item)) return false;
    int v = item->valueint;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    if (*dst == (uint16_t)v) return false;
    *dst = (uint16_t)v;
    return true;
}

static bool copy_bool(const cJSON *obj, const char *key, bool *dst)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsBool(item)) return false;
    bool v = cJSON_IsTrue(item);
    if (*dst == v) return false;
    *dst = v;
    return true;
}

esp_err_t app_cfg_merge_json(const cJSON *root, app_cfg_changes_t *out)
{
    app_cfg_changes_t ch = {0};
    app_cfg_t cfg;
    app_cfg_get(&cfg);

    ch.wifi |= copy_str(root, "wifi_ssid", cfg.wifi_ssid, sizeof(cfg.wifi_ssid));
    ch.wifi |= copy_str(root, "wifi_pass", cfg.wifi_pass, sizeof(cfg.wifi_pass));

    ch.any |= copy_str(root, "hostname", cfg.hostname, sizeof(cfg.hostname));
    ch.any |= copy_str(root, "device_name", cfg.device_name, sizeof(cfg.device_name));
    ch.mqtt |= copy_str(root, "mqtt_uri", cfg.mqtt_uri, sizeof(cfg.mqtt_uri));
    ch.mqtt |= copy_str(root, "mqtt_user", cfg.mqtt_user, sizeof(cfg.mqtt_user));
    ch.mqtt |= copy_str(root, "mqtt_pass", cfg.mqtt_pass, sizeof(cfg.mqtt_pass));
    ch.mqtt |= copy_str(root, "ha_prefix", cfg.ha_prefix, sizeof(cfg.ha_prefix));
    ch.any |= copy_str(root, "server_url", cfg.server_url, sizeof(cfg.server_url));
    ch.any |= copy_str(root, "server_token", cfg.server_token, sizeof(cfg.server_token));
    ch.any |= copy_str(root, "ui_pass", cfg.ui_pass, sizeof(cfg.ui_pass));
    ch.any |= copy_u16(root, "mqtt_min_interval_ms", &cfg.mqtt_min_interval_ms, 0, 60000);
    ch.any |= copy_u16(root, "batch_interval_s", &cfg.batch_interval_s, 5, 600);
    ch.any |= copy_u16(root, "hid_poll_ms", &cfg.hid_poll_ms, 100, 10000);
    ch.any |= copy_bool(root, "nut_enabled", &cfg.nut_enabled);
    ch.any |= copy_bool(root, "spill_to_flash", &cfg.spill_to_flash);

    const cJSON *tx = cJSON_GetObjectItemCaseSensitive(root, "wifi_tx_dbm");
    if (cJSON_IsNumber(tx)) {
        int v = tx->valueint;
        if (v < 0) v = 0;
        if (v > 0 && v < 8) v = 8; // fixed mode floor
        if (v > 20) v = 20;
        if (cfg.wifi_tx_dbm != (uint8_t)v) {
            cfg.wifi_tx_dbm = (uint8_t)v;
            ch.any = true;
        }
    }

    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "upload_mode");
    if (cJSON_IsNumber(mode) && mode->valueint >= UPLOAD_MODE_REALTIME &&
        mode->valueint <= UPLOAD_MODE_AUTO && cfg.upload_mode != mode->valueint) {
        cfg.upload_mode = (uint8_t)mode->valueint;
        ch.any = true;
    }

    ch.any |= ch.wifi | ch.mqtt;
    if (out) *out = ch;
    if (!ch.any) return ESP_OK; // nothing changed, skip the NVS write
    return app_cfg_set(&cfg);
}
