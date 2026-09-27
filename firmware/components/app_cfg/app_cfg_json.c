#include "app_cfg_json.h"

#include <string.h>
#include <math.h>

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

// Browser autofill once put a hostname into mqtt_uri; reject anything that
// is not an explicit URL with a host so the mistake surfaces at save time.
static bool valid_url(const char *v, const char *const *schemes)
{
    if (!v[0]) return true; // empty = feature off
    for (; *schemes; schemes++) {
        size_t n = strlen(*schemes);
        if (strncmp(v, *schemes, n) == 0) {
            const char *host = v + n;
            return host[0] && host[0] != '/' && host[0] != ':' && !strpbrk(v, " \t\r\n");
        }
    }
    return false;
}

static bool valid_config(const cJSON *root)
{
    static const char *const mqtt_schemes[] = {"mqtt://", "mqtts://", "ws://", "wss://", NULL};
    static const char *const http_schemes[] = {"http://", "https://", NULL};
    if(!cJSON_IsObject(root))return false;
    const cJSON *v;
    cJSON_ArrayForEach(v,root){
        const char *k=v->string; size_t cap=0; int lo=0,hi=-1; bool boolean=false;
#define STR(key,field) if(strcmp(k,key)==0)cap=sizeof(((app_cfg_t*)0)->field)
        STR("wifi_ssid",wifi_ssid);else STR("wifi_pass",wifi_pass);
        else STR("hostname",hostname);else STR("device_name",device_name);
        else STR("mqtt_uri",mqtt_uri);else STR("mqtt_user",mqtt_user);else STR("mqtt_pass",mqtt_pass);
        else STR("ha_prefix",ha_prefix);else STR("server_url",server_url);else STR("server_token",server_token);
        else STR("ui_pass",ui_pass);else STR("nut_user",nut_user);else STR("nut_pass",nut_pass);
        else if(strcmp(k,"mqtt_min_interval_ms")==0){hi=60000;}
        else if(strcmp(k,"batch_interval_s")==0){lo=5;hi=600;}
        else if(strcmp(k,"hid_poll_ms")==0){lo=100;hi=10000;}
        else if(strcmp(k,"upload_mode")==0){hi=2;}
        else if(strcmp(k,"wifi_tx_dbm")==0){hi=20;}
        else if(strcmp(k,"nut_enabled")==0 || strcmp(k,"spill_to_flash")==0){boolean=true;}
        else return false;
#undef STR
        if(cap && (!cJSON_IsString(v)||strlen(v->valuestring)>=cap))return false;
        if(hi>=0 && (!cJSON_IsNumber(v)||!isfinite(v->valuedouble)||v->valuedouble!=v->valueint||v->valueint<lo||v->valueint>hi))return false;
        if(strcmp(k,"wifi_tx_dbm")==0 && v->valueint>0 && v->valueint<8)return false;
        if(boolean && !cJSON_IsBool(v))return false;
        if(strcmp(k,"mqtt_uri")==0 && !valid_url(v->valuestring,mqtt_schemes))return false;
        if(strcmp(k,"server_url")==0 && !valid_url(v->valuestring,http_schemes))return false;
        if(strcmp(k,"hostname")==0 && (!v->valuestring[0] || strspn(v->valuestring,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-")!=strlen(v->valuestring)))return false;
    }
    return true;
}

esp_err_t app_cfg_merge_json(const cJSON *root, app_cfg_changes_t *out)
{
    if(!valid_config(root))return ESP_ERR_INVALID_ARG;
    app_cfg_changes_t ch = {0};
    app_cfg_t cfg;
    app_cfg_get(&cfg);

    ch.wifi |= copy_str(root, "wifi_ssid", cfg.wifi_ssid, sizeof(cfg.wifi_ssid));
    ch.wifi |= copy_str(root, "wifi_pass", cfg.wifi_pass, sizeof(cfg.wifi_pass));

    // The hostname is also the MQTT client ID and topic prefix.
    ch.mqtt |= copy_str(root, "hostname", cfg.hostname, sizeof(cfg.hostname));
    // Device name appears in HA discovery; reconnecting republishes it.
    ch.mqtt |= copy_str(root, "device_name", cfg.device_name, sizeof(cfg.device_name));
    ch.mqtt |= copy_str(root, "mqtt_uri", cfg.mqtt_uri, sizeof(cfg.mqtt_uri));
    ch.mqtt |= copy_str(root, "mqtt_user", cfg.mqtt_user, sizeof(cfg.mqtt_user));
    ch.mqtt |= copy_str(root, "mqtt_pass", cfg.mqtt_pass, sizeof(cfg.mqtt_pass));
    ch.mqtt |= copy_str(root, "ha_prefix", cfg.ha_prefix, sizeof(cfg.ha_prefix));
    ch.any |= copy_str(root, "server_url", cfg.server_url, sizeof(cfg.server_url));
    ch.any |= copy_str(root, "server_token", cfg.server_token, sizeof(cfg.server_token));
    ch.any |= copy_str(root, "nut_user", cfg.nut_user, sizeof(cfg.nut_user));
    ch.any |= copy_str(root, "nut_pass", cfg.nut_pass, sizeof(cfg.nut_pass));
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
