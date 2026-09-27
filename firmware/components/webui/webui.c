#include "webui.h"

#include <string.h>
#include <stdlib.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "cJSON.h"
#include "mbedtls/base64.h"

#include "app_cfg.h"
#include "app_cfg_json.h"
#include "app_log.h"
#include "net_wifi.h"
#include "net_mqtt.h"
#include "net_stream.h"
#include "ups_core.h"
#include "ups_hid.h"

static const char *TAG = "webui";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static httpd_handle_t s_server;
static esp_timer_handle_t s_reboot_timer;
static esp_timer_handle_t s_wifi_apply_timer;

// ---------- helpers ----------

static void reboot_cb(void *arg) { esp_restart(); }

static void schedule_reboot(void)
{
    if (!s_reboot_timer) {
        const esp_timer_create_args_t args = {.callback = reboot_cb, .name = "reboot"};
        esp_timer_create(&args, &s_reboot_timer);
    }
    esp_timer_start_once(s_reboot_timer, 700 * 1000);
}

static void wifi_apply_cb(void *arg) { net_wifi_apply_credentials(); }

static void schedule_wifi_apply(void)
{
    if (!s_wifi_apply_timer) {
        const esp_timer_create_args_t args = {.callback = wifi_apply_cb, .name = "wifi_apply"};
        esp_timer_create(&args, &s_wifi_apply_timer);
    }
    esp_timer_start_once(s_wifi_apply_timer, 500 * 1000);
}

// HTTP Basic auth against cfg.ui_pass (user is always "admin").
// Returns true when access is allowed (also when no password is configured).
static bool check_auth(httpd_req_t *req)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    if (cfg.ui_pass[0] == '\0') return true;

    char hdr[192];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) {
        goto deny;
    }
    if (strncmp(hdr, "Basic ", 6) != 0) goto deny;

    char expected_plain[64];
    int plain_len = snprintf(expected_plain, sizeof(expected_plain), "admin:%s", cfg.ui_pass);
    unsigned char expected_b64[128];
    size_t b64_len = 0;
    if (mbedtls_base64_encode(expected_b64, sizeof(expected_b64), &b64_len,
                              (const unsigned char *)expected_plain, plain_len) != 0) {
        goto deny;
    }
    expected_b64[b64_len] = '\0';
    if (strcmp(hdr + 6, (char *)expected_b64) == 0) return true;

deny:
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"UPS Monitor\"");
    httpd_resp_sendstr(req, "auth required");
    return false;
}

// CORS: the fleet server's flasher/setup pages talk to the device API
// directly from the browser.
static void set_cors(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
}

// Browsers attach Origin to script-initiated writes. Reject cross-site writes
// once paired, even when the owner has not configured a local UI password.
// Requests without Origin remain available to local CLI/NUT administrators.
static bool same_origin(httpd_req_t *req)
{
    size_t origin_len = httpd_req_get_hdr_value_len(req, "Origin");
    if (origin_len == 0) return true;
    size_t host_len = httpd_req_get_hdr_value_len(req, "Host");
    if (origin_len >= 192 || host_len == 0 || host_len >= 160) return false;
    char origin[192], host[160], expected[192];
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return false;
    snprintf(expected, sizeof(expected), "http://%s", host);
    return strcmp(origin, expected) == 0;
}

static bool check_write_origin(httpd_req_t *req, bool allow_unpaired)
{
    if (same_origin(req)) return true;
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    if (allow_unpaired && cfg.server_token[0] == '\0') return true;
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "cross-origin write denied");
    return false;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, out);
    free(out);
    return err;
}

static esp_err_t options_handler(httpd_req_t *req)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    if (!same_origin(req) && cfg.server_token[0] != '\0') {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "cross-origin write denied");
        return ESP_OK;
    }
    set_cors(req);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers",
                       "Content-Type, Authorization");
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

// ---------- handlers ----------

static esp_err_t index_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html");
    // EMBED_TXTFILES null-terminates; exclude the terminator from the length.
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    app_cfg_t cfg;
    app_cfg_get(&cfg);

    char ip[16];
    net_wifi_ip_str(ip, sizeof(ip));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "fw_version", esp_app_get_description()->version);
    cJSON_AddNumberToObject(root, "uptime_s", esp_timer_get_time() / 1000000);
    cJSON_AddNumberToObject(root, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "heap_min", esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(root, "psram_free",
                            heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(root,"reset_reason",esp_reset_reason());
    cJSON_AddNumberToObject(root,"buffer_capacity",ups_core_capacity());
    cJSON_AddNumberToObject(root,"critical_dropped",ups_core_critical_dropped());
    cJSON_AddNumberToObject(root,"usb_reconnects",ups_core_reconnects());
    cJSON_AddBoolToObject(root,"ups_stale",ups_core_stale());
    int64_t read_us=ups_core_last_read_us();
    cJSON_AddNumberToObject(root,"last_usb_read_age_s",read_us?(esp_timer_get_time()-read_us)/1000000:-1);
    cJSON_AddStringToObject(root, "hostname", cfg.hostname);
    cJSON_AddStringToObject(root, "device_name", cfg.device_name);

    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddBoolToObject(wifi, "connected", net_wifi_is_connected());
    cJSON_AddBoolToObject(wifi, "ap_active", net_wifi_ap_active());
    cJSON_AddBoolToObject(wifi, "provisioned", app_cfg_is_provisioned());
    cJSON_AddStringToObject(wifi, "ssid", cfg.wifi_ssid);
    cJSON_AddStringToObject(wifi, "ip", ip);
    cJSON_AddNumberToObject(wifi, "rssi", net_wifi_rssi());
    cJSON_AddNumberToObject(wifi, "tx_dbm", net_wifi_tx_power_dbm());
    cJSON_AddBoolToObject(wifi, "tx_auto", net_wifi_tx_auto());
    cJSON_AddBoolToObject(wifi, "brownout_boot", net_wifi_boot_brownout());

    net_stream_stats_t link;
    net_stream_get_stats(&link);
    cJSON *srv = cJSON_AddObjectToObject(root, "server");
    cJSON_AddBoolToObject(srv, "configured", link.configured);
    cJSON_AddNumberToObject(srv, "checkins_ok", link.checkins_ok);
    cJSON_AddNumberToObject(srv, "checkins_failed", link.checkins_failed);
    cJSON_AddNumberToObject(srv, "uploads_ok", link.uploads_ok);
    cJSON_AddNumberToObject(srv, "uploads_failed", link.uploads_failed);
    cJSON_AddNumberToObject(srv, "last_http_status", link.last_http_status);
    cJSON_AddBoolToObject(srv,"upload_healthy",link.healthy);
    cJSON_AddNumberToObject(srv,"last_upload_age_s",link.last_ok_us?(esp_timer_get_time()-link.last_ok_us)/1000000:-1);
    cJSON_AddBoolToObject(srv, "mqtt_connected", net_mqtt_connected());

    ups_info_t info;
    ups_core_get_info(&info);
    if (!info.attached) {
        cJSON_AddNullToObject(root, "ups");
    } else {
        cJSON *ups = cJSON_AddObjectToObject(root, "ups");
        cJSON_AddStringToObject(ups, "vendor", info.vendor);
        cJSON_AddStringToObject(ups, "manufacturer", info.manufacturer);
        cJSON_AddStringToObject(ups, "product", info.product);
        cJSON_AddStringToObject(ups, "serial", info.serial);
        char id[10];
        snprintf(id, sizeof(id), "%04x:%04x", info.vid, info.pid);
        cJSON_AddStringToObject(ups, "usb_id", id);

        ups_field_state_t st[UPS_F_MAX];
        ups_core_get_state(st);
        cJSON *vals = cJSON_AddObjectToObject(ups, "values");
        for (int f = 0; f < UPS_F_MAX; f++) {
            if (!st[f].seen) continue;
            cJSON_AddNumberToObject(vals, ups_field_name(f), st[f].value);
        }
        cJSON_AddNumberToObject(ups, "buffered_records", ups_core_pending());
        cJSON_AddNumberToObject(ups, "dropped_records", ups_core_dropped());
        cJSON_AddNumberToObject(ups, "beeper", ups_hid_beeper_state());
    }

    return send_json(req, root);
}

static esp_err_t config_get_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    app_cfg_t cfg;
    app_cfg_get(&cfg);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "wifi_ssid", cfg.wifi_ssid);
    cJSON_AddBoolToObject(root, "wifi_pass_set", cfg.wifi_pass[0] != '\0');
    cJSON_AddNumberToObject(root, "wifi_tx_dbm", cfg.wifi_tx_dbm);
    cJSON_AddStringToObject(root, "hostname", cfg.hostname);
    cJSON_AddStringToObject(root, "device_name", cfg.device_name);
    cJSON_AddStringToObject(root, "mqtt_uri", cfg.mqtt_uri);
    cJSON_AddStringToObject(root, "mqtt_user", cfg.mqtt_user);
    cJSON_AddBoolToObject(root, "mqtt_pass_set", cfg.mqtt_pass[0] != '\0');
    cJSON_AddStringToObject(root, "ha_prefix", cfg.ha_prefix);
    cJSON_AddNumberToObject(root, "mqtt_min_interval_ms", cfg.mqtt_min_interval_ms);
    cJSON_AddStringToObject(root, "server_url", cfg.server_url);
    cJSON_AddBoolToObject(root, "server_token_set", cfg.server_token[0] != '\0');
    cJSON_AddNumberToObject(root, "upload_mode", cfg.upload_mode);
    cJSON_AddNumberToObject(root, "batch_interval_s", cfg.batch_interval_s);
    cJSON_AddNumberToObject(root, "hid_poll_ms", cfg.hid_poll_ms);
    cJSON_AddStringToObject(root,"nut_user",cfg.nut_user);
    cJSON_AddBoolToObject(root,"nut_pass_set",cfg.nut_pass[0]!=0);
    cJSON_AddBoolToObject(root, "nut_enabled", cfg.nut_enabled);
    cJSON_AddBoolToObject(root, "spill_to_flash", cfg.spill_to_flash);
    cJSON_AddBoolToObject(root, "ui_pass_set", cfg.ui_pass[0] != '\0');

    return send_json(req, root);
}

static esp_err_t config_post_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    bool cross_origin = !same_origin(req);
    if (!check_write_origin(req, true)) return ESP_OK;

    int total = req->content_len;
    if (total <= 0 || total > 4096) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad length");
        return ESP_OK;
    }
    char *body = malloc(total + 1);
    if (!body) return httpd_resp_send_500(req);

    int off = 0;
    while (off < total) {
        int r = httpd_req_recv(req, body + off, total - off);
        if (r <= 0) {
            free(body);
            return ESP_FAIL;
        }
        off += r;
    }
    body[total] = '\0';

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
        return ESP_OK;
    }

    app_cfg_changes_t ch;
    esp_err_t err = app_cfg_merge_json(root, &ch);
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "invalid setting: check URLs (mqtt://host:port, http://host:port), "
                            "hostname characters and value ranges");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
        return ESP_OK;
    }

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "wifi_applying", ch.wifi);
    if (cross_origin) set_cors(req); // first-time fleet pairing only
    esp_err_t send_err = send_json(req, resp);

    if (ch.wifi) schedule_wifi_apply();
    if (ch.mqtt) net_mqtt_apply();
    net_wifi_apply_tx_power();
    return send_err;
}

static esp_err_t wifi_scan_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    enum { MAX_APS = 20 };
    wifi_ap_record_t *recs = calloc(MAX_APS, sizeof(wifi_ap_record_t));
    if (!recs) return httpd_resp_send_500(req);
    uint16_t count = MAX_APS;

    esp_err_t err = net_wifi_scan(recs, &count);
    if (err != ESP_OK) {
        free(recs);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan failed");
        return ESP_OK;
    }

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", (const char *)recs[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", recs[i].rssi);
        cJSON_AddBoolToObject(ap, "open", recs[i].authmode == WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(arr, ap);
    }
    free(recs);
    return send_json(req, arr);
}

// Recent device logs as plain text (from the in-memory ring).
static esp_err_t logs_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    size_t cap = 64 * 1024 + 1;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(cap = 16 * 1024 + 1);
    if (!buf) return httpd_resp_send_500(req);
    size_t n = app_log_dump(buf, cap);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    esp_err_t err = httpd_resp_send(req, buf, n);
    free(buf);
    return err;
}

// Raw HID report descriptor as hex — the tool for adding new UPS quirks.
static esp_err_t ups_descriptor_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    char *hex = malloc(4100);
    if (!hex) return httpd_resp_send_500(req);
    size_t n = ups_hid_descriptor_hex(hex, 4100);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "descriptor_hex", n ? hex : "");
    free(hex);
    return send_json(req, root);
}

static esp_err_t ups_test_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    if (!check_write_origin(req, false)) return ESP_OK;
    char body[64] = {0};
    int r = httpd_req_recv(req, body, sizeof(body) - 1);
    bool deep = r > 0 && strstr(body, "\"deep\":true") != NULL;
    esp_err_t err = ups_hid_self_test(deep);
    set_cors(req);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            esp_err_to_name(err));
        return ESP_OK;
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t ups_beeper_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    if (!check_write_origin(req, false)) return ESP_OK;
    char body[64] = {0};
    int r = httpd_req_recv(req, body, sizeof(body) - 1);
    bool enable = r > 0 && strstr(body, "\"enable\":true") != NULL;
    esp_err_t err = ups_hid_set_beeper(enable);
    set_cors(req);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            esp_err_to_name(err));
        return ESP_OK;
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t reboot_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    if (!check_write_origin(req, false)) return ESP_OK;
    ups_core_checkpoint(); // keeps unacknowledged history when spill is enabled
    httpd_resp_sendstr(req, "{\"ok\":true}");
    schedule_reboot();
    return ESP_OK;
}

static esp_err_t factory_reset_handler(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    if (!check_write_origin(req, false)) return ESP_OK;
    app_cfg_reset();
    httpd_resp_sendstr(req, "{\"ok\":true}");
    schedule_reboot();
    return ESP_OK;
}

// Captive-portal probes: redirect everything to the setup page.
static esp_err_t captive_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_sendstr(req, "");
    return ESP_OK;
}

static esp_err_t not_found_handler(httpd_req_t *req, httpd_err_code_t err)
{
    if (net_wifi_ap_active()) return captive_redirect(req);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    return ESP_OK;
}

// ---------- registration ----------

esp_err_t webui_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 20;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = index_handler},
        {.uri = "/api/v1/status", .method = HTTP_GET, .handler = status_handler},
        {.uri = "/api/v1/config", .method = HTTP_GET, .handler = config_get_handler},
        {.uri = "/api/v1/config", .method = HTTP_POST, .handler = config_post_handler},
        {.uri = "/api/*", .method = HTTP_OPTIONS, .handler = options_handler},
        {.uri = "/api/v1/wifi/scan", .method = HTTP_GET, .handler = wifi_scan_handler},
        {.uri = "/api/v1/ups/descriptor", .method = HTTP_GET, .handler = ups_descriptor_handler},
        {.uri = "/api/v1/logs", .method = HTTP_GET, .handler = logs_handler},
        {.uri = "/api/v1/ups/test", .method = HTTP_POST, .handler = ups_test_handler},
        {.uri = "/api/v1/ups/beeper", .method = HTTP_POST, .handler = ups_beeper_handler},
        {.uri = "/api/v1/reboot", .method = HTTP_POST, .handler = reboot_handler},
        {.uri = "/api/v1/factory_reset", .method = HTTP_POST, .handler = factory_reset_handler},
        // Captive portal probes (Android, Apple, Windows)
        {.uri = "/generate_204", .method = HTTP_GET, .handler = captive_redirect},
        {.uri = "/gen_204", .method = HTTP_GET, .handler = captive_redirect},
        {.uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = captive_redirect},
        {.uri = "/ncsi.txt", .method = HTTP_GET, .handler = captive_redirect},
        {.uri = "/connecttest.txt", .method = HTTP_GET, .handler = captive_redirect},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_register_uri_handler(s_server, &routes[i]);
    }
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, not_found_handler);

    ESP_LOGI(TAG, "web UI up on port 80");
    return ESP_OK;
}
