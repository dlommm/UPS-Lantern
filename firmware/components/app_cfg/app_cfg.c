#include "app_cfg.h"

#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_mac.h"

static const char *TAG = "app_cfg";
#define NVS_NAMESPACE "upsmon"

static app_cfg_t s_cfg;
static SemaphoreHandle_t s_lock;

static void set_defaults(app_cfg_t *c)
{
    memset(c, 0, sizeof(*c));

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(c->hostname, sizeof(c->hostname), "ups-monitor-%02x%02x", mac[4], mac[5]);
    snprintf(c->device_name, sizeof(c->device_name), "UPS Monitor %02X%02X", mac[4], mac[5]);

    strlcpy(c->ha_prefix, "homeassistant", sizeof(c->ha_prefix));
    c->mqtt_min_interval_ms = 1000;
    c->upload_mode = UPLOAD_MODE_REALTIME;
    c->batch_interval_s = 60;
    c->hid_poll_ms = 500;
    c->nut_enabled = true;
    c->spill_to_flash = false;
}

static void load_str(nvs_handle_t h, const char *key, char *dst, size_t cap)
{
    size_t len = cap;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        // keep the default already in dst
    }
}

static void load_u16(nvs_handle_t h, const char *key, uint16_t *dst)
{
    uint16_t v;
    if (nvs_get_u16(h, key, &v) == ESP_OK) *dst = v;
}

static void load_u8(nvs_handle_t h, const char *key, uint8_t *dst)
{
    uint8_t v;
    if (nvs_get_u8(h, key, &v) == ESP_OK) *dst = v;
}

static void load_bool(nvs_handle_t h, const char *key, bool *dst)
{
    uint8_t v;
    if (nvs_get_u8(h, key, &v) == ESP_OK) *dst = (v != 0);
}

esp_err_t app_cfg_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    set_defaults(&s_cfg);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no stored config, using defaults");
        return ESP_OK;
    }
    if (err != ESP_OK) return err;

    load_str(h, "wifi_ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
    load_str(h, "wifi_pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
    load_u8(h, "tx_dbm", &s_cfg.wifi_tx_dbm);
    load_str(h, "hostname", s_cfg.hostname, sizeof(s_cfg.hostname));
    load_str(h, "dev_name", s_cfg.device_name, sizeof(s_cfg.device_name));
    load_str(h, "mqtt_uri", s_cfg.mqtt_uri, sizeof(s_cfg.mqtt_uri));
    load_str(h, "mqtt_user", s_cfg.mqtt_user, sizeof(s_cfg.mqtt_user));
    load_str(h, "mqtt_pass", s_cfg.mqtt_pass, sizeof(s_cfg.mqtt_pass));
    load_str(h, "ha_prefix", s_cfg.ha_prefix, sizeof(s_cfg.ha_prefix));
    load_str(h, "server_url", s_cfg.server_url, sizeof(s_cfg.server_url));
    load_str(h, "server_token", s_cfg.server_token, sizeof(s_cfg.server_token));
    load_str(h, "nut_user", s_cfg.nut_user, sizeof(s_cfg.nut_user));
    load_str(h, "nut_pass", s_cfg.nut_pass, sizeof(s_cfg.nut_pass));
    load_str(h, "ui_pass", s_cfg.ui_pass, sizeof(s_cfg.ui_pass));
    load_u16(h, "mqtt_min_ms", &s_cfg.mqtt_min_interval_ms);
    load_u8(h, "upload_mode", &s_cfg.upload_mode);
    load_u16(h, "batch_int_s", &s_cfg.batch_interval_s);
    load_u16(h, "hid_poll_ms", &s_cfg.hid_poll_ms);
    load_bool(h, "nut_en", &s_cfg.nut_enabled);
    load_bool(h, "spill_en", &s_cfg.spill_to_flash);

    nvs_close(h);
    ESP_LOGI(TAG, "config loaded (ssid=%s host=%s)",
             s_cfg.wifi_ssid[0] ? s_cfg.wifi_ssid : "<unset>", s_cfg.hostname);
    return ESP_OK;
}

void app_cfg_get(app_cfg_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

esp_err_t app_cfg_set(const app_cfg_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    app_cfg_t previous = s_cfg;
    s_cfg = *cfg;

    if (err == ESP_OK) err = nvs_set_str(h, "wifi_ssid", s_cfg.wifi_ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "wifi_pass", s_cfg.wifi_pass);
    if (err == ESP_OK) err = nvs_set_u8(h, "tx_dbm", s_cfg.wifi_tx_dbm);
    if (err == ESP_OK) err = nvs_set_str(h, "hostname", s_cfg.hostname);
    if (err == ESP_OK) err = nvs_set_str(h, "dev_name", s_cfg.device_name);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_uri", s_cfg.mqtt_uri);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_user", s_cfg.mqtt_user);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_pass", s_cfg.mqtt_pass);
    if (err == ESP_OK) err = nvs_set_str(h, "ha_prefix", s_cfg.ha_prefix);
    if (err == ESP_OK) err = nvs_set_str(h, "server_url", s_cfg.server_url);
    if (err == ESP_OK) err = nvs_set_str(h, "server_token", s_cfg.server_token);
    if (err == ESP_OK) err = nvs_set_str(h, "nut_user", s_cfg.nut_user);
    if (err == ESP_OK) err = nvs_set_str(h, "nut_pass", s_cfg.nut_pass);
    if (err == ESP_OK) err = nvs_set_str(h, "ui_pass", s_cfg.ui_pass);
    if (err == ESP_OK) err = nvs_set_u16(h, "mqtt_min_ms", s_cfg.mqtt_min_interval_ms);
    if (err == ESP_OK) err = nvs_set_u8(h, "upload_mode", s_cfg.upload_mode);
    if (err == ESP_OK) err = nvs_set_u16(h, "batch_int_s", s_cfg.batch_interval_s);
    if (err == ESP_OK) err = nvs_set_u16(h, "hid_poll_ms", s_cfg.hid_poll_ms);
    if (err == ESP_OK) err = nvs_set_u8(h, "nut_en", s_cfg.nut_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(h, "spill_en", s_cfg.spill_to_flash ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) s_cfg = previous;
    xSemaphoreGive(s_lock);
    nvs_close(h);
    ESP_LOGI(TAG, "config saved");
    return err;
}

esp_err_t app_cfg_reset(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_erase_all(h);
    err = nvs_commit(h);
    nvs_close(h);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    set_defaults(&s_cfg);
    xSemaphoreGive(s_lock);
    ESP_LOGW(TAG, "config factory-reset");
    return err;
}

bool app_cfg_is_provisioned(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool p = s_cfg.wifi_ssid[0] != '\0';
    xSemaphoreGive(s_lock);
    return p;
}
