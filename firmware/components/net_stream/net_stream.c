#include "net_stream.h"

#include <string.h>
#include <stdio.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_core_dump.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "app_cfg.h"
#include "app_cfg_json.h"
#include "net_wifi.h"
#include "net_mqtt.h"
#include "ota_client.h"
#include "ups_core.h"

static const char *TAG = "net_stream";

// Wire protocol v1 (docs/protocol.md): little-endian binary frame.
#define FRAME_MAGIC 0x4D535055u // "UPSM"
#define FRAME_VERSION 1
#define MAX_RECORDS_PER_FRAME 512

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t version;
    uint8_t flags;       // bit0: epoch offset valid (SNTP synced)
    uint16_t count;
    int64_t epoch_offset_us; // wall-clock µs = record ts_us + this
} frame_header_t;

#define AUTO_FAILS_TO_DEGRADE 3

static net_stream_stats_t s_stats;
static int s_consec_fails;

// Wall-clock epoch µs = esp_timer µs + offset. Valid once SNTP has synced.
static bool epoch_offset(int64_t *out)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (tv.tv_sec < 1700000000) return false; // clock not set yet
    int64_t wall_us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
    *out = wall_us - esp_timer_get_time();
    return true;
}

// Persistent upload connection: realtime mode would otherwise pay a TLS
// handshake per frame. Recreated whenever the URL changes or an error occurs.
static esp_http_client_handle_t s_up_client;
static char s_up_url[192];

static void upload_client_drop(void)
{
    if (s_up_client) {
        esp_http_client_cleanup(s_up_client);
        s_up_client = NULL;
    }
}

static esp_http_client_handle_t upload_client_get(const app_cfg_t *cfg)
{
    char url[192];
    snprintf(url, sizeof(url), "%s/api/v1/ingest", cfg->server_url);
    if (s_up_client && strcmp(url, s_up_url) == 0) return s_up_client;

    upload_client_drop();
    esp_http_client_config_t hc = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 10000,
        .keep_alive_enable = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    s_up_client = esp_http_client_init(&hc);
    if (s_up_client) strlcpy(s_up_url, url, sizeof(s_up_url));
    return s_up_client;
}

// POST one frame of records; returns number acked by the server, -1 on error.
static int upload_frame(const app_cfg_t *cfg, const ups_record_t *recs, size_t n)
{
    size_t body_len = sizeof(frame_header_t) + n * sizeof(ups_record_t);
    uint8_t *body = malloc(body_len);
    if (!body) return -1;

    frame_header_t *hdr = (frame_header_t *)body;
    hdr->magic = FRAME_MAGIC;
    hdr->version = FRAME_VERSION;
    hdr->count = (uint16_t)n;
    int64_t off = 0;
    hdr->flags = epoch_offset(&off) ? 1 : 0;
    hdr->epoch_offset_us = off;
    memcpy(body + sizeof(frame_header_t), recs, n * sizeof(ups_record_t));

    char auth[96];
    snprintf(auth, sizeof(auth), "Bearer %s", cfg->server_token);

    esp_http_client_handle_t client = upload_client_get(cfg);
    if (!client) {
        free(body);
        return -1;
    }
    esp_http_client_set_header(client, "Content-Type", "application/x-upsm-v1");
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "X-Device-Id", cfg->hostname);

    int acked = -1;
    esp_err_t err = esp_http_client_open(client, body_len);
    if (err == ESP_OK &&
        esp_http_client_write(client, (char *)body, body_len) == (int)body_len) {
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        char resp[128] = {0};
        int rlen = esp_http_client_read_response(client, resp, sizeof(resp) - 1);
        if (status == 200 && rlen > 0) {
            cJSON *j = cJSON_Parse(resp);
            const cJSON *a = j ? cJSON_GetObjectItemCaseSensitive(j, "acked") : NULL;
            if (cJSON_IsNumber(a)) acked = a->valueint;
            cJSON_Delete(j);
        } else if (status != 200) {
            ESP_LOGW(TAG, "ingest HTTP %d", status);
        }
    } else {
        ESP_LOGW(TAG, "ingest connect/write failed: %s", esp_err_to_name(err));
    }
    if (acked < 0) upload_client_drop(); // connection state unknown — start fresh
    free(body);
    return acked;
}

// Drain as much of the buffer as possible. Returns true when fully drained or
// nothing to send, false on upload failure.
static bool drain_buffer(const app_cfg_t *cfg)
{
    static ups_record_t recs[MAX_RECORDS_PER_FRAME];

    while (true) {
        size_t n = ups_core_peek(recs, MAX_RECORDS_PER_FRAME);
        if (n == 0) return true;

        int acked = upload_frame(cfg, recs, n);
        if (acked < 0) {
            s_stats.uploads_failed++;
            s_stats.healthy = false;
            s_consec_fails++;
            return false;
        }
        if (acked > (int)n) acked = (int)n;
        ups_core_consume(acked);
        s_stats.uploads_ok++;
        s_stats.healthy = true;
        s_stats.last_ok_us = esp_timer_get_time();
        s_consec_fails = 0;
        if (acked < (int)n) return false; // partial ack: let the server breathe
        if (n < MAX_RECORDS_PER_FRAME) return true;
    }
}

static void upload_task(void *arg)
{
    int backoff_ms = 1000;
    int64_t last_flush_us = 0;

    while (true) {
        app_cfg_t cfg;
        app_cfg_get(&cfg);

        if (cfg.server_url[0] == '\0' || !net_wifi_is_connected()) {
            s_stats.configured = cfg.server_url[0] != '\0';
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        s_stats.configured = true;

        uint8_t mode = cfg.upload_mode;
        if (mode == UPLOAD_MODE_AUTO) {
            mode = (s_consec_fails >= AUTO_FAILS_TO_DEGRADE) ? UPLOAD_MODE_BATCHED
                                                             : UPLOAD_MODE_REALTIME;
        }

        int64_t now = esp_timer_get_time();
        size_t pending = ups_core_pending();
        bool near_full = pending > (64 * 1024 * 3 / 4); // 75% of the PSRAM ring

        bool should_flush = false;
        if (mode == UPLOAD_MODE_REALTIME) {
            should_flush = pending > 0;
        } else {
            should_flush = near_full ||
                (pending > 0 &&
                 now - last_flush_us >= (int64_t)cfg.batch_interval_s * 1000000);
        }

        if (!should_flush) {
            vTaskDelay(pdMS_TO_TICKS(250)); // realtime coalescing window
            continue;
        }

        if (drain_buffer(&cfg)) {
            last_flush_us = now;
            backoff_ms = 1000;
            vTaskDelay(pdMS_TO_TICKS(250));
        } else {
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms = backoff_ms < 60000 ? backoff_ms * 2 : 60000;
        }
    }
}

// ---------- check-in: health telemetry up, config push down ----------

static void apply_pushed_config(const cJSON *config)
{
    app_cfg_changes_t ch;
    if (app_cfg_merge_json(config, &ch) != ESP_OK) return;
    ESP_LOGI(TAG, "server config applied (wifi=%d mqtt=%d)", ch.wifi, ch.mqtt);
    if (ch.mqtt) net_mqtt_apply();
    if (ch.wifi) net_wifi_apply_credentials();
    net_wifi_apply_tx_power();
}

static void do_checkin(const app_cfg_t *cfg, uint32_t *config_rev)
{
    char ip[16];
    net_wifi_ip_str(ip, sizeof(ip));
    ups_info_t info;
    ups_core_get_info(&info);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", cfg->hostname);
    cJSON_AddStringToObject(root, "name", cfg->device_name);
    cJSON_AddStringToObject(root, "fw", esp_app_get_description()->version);
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddNumberToObject(root, "uptime_s", esp_timer_get_time() / 1000000);
    cJSON_AddNumberToObject(root, "heap_free", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "rssi", net_wifi_rssi());
    cJSON_AddNumberToObject(root, "tx_dbm", net_wifi_tx_power_dbm());
    cJSON_AddBoolToObject(root, "tx_auto", net_wifi_tx_auto());
    // Report a brownout-caused boot exactly once (server logs a timeline event).
    static bool s_brownout_reported;
    bool report_brownout = net_wifi_boot_brownout() && !s_brownout_reported;
    if (report_brownout) cJSON_AddBoolToObject(root, "brownout", true);
    cJSON_AddNumberToObject(root, "buffered", ups_core_pending());
    cJSON_AddNumberToObject(root, "dropped", ups_core_dropped());
    cJSON_AddNumberToObject(root, "config_rev", *config_rev);
    cJSON_AddBoolToObject(root, "mqtt_connected", net_mqtt_connected());
    cJSON_AddStringToObject(root, "ota_state", ota_client_state());
    if (info.attached) {
        cJSON *ups = cJSON_AddObjectToObject(root, "ups");
        cJSON_AddStringToObject(ups, "vendor", info.vendor);
        cJSON_AddStringToObject(ups, "product", info.product);
        cJSON_AddStringToObject(ups, "serial", info.serial);
    }
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) return;

    char url[192], auth[96];
    snprintf(url, sizeof(url), "%s/api/v1/checkin", cfg->server_url);
    snprintf(auth, sizeof(auth), "Bearer %s", cfg->server_token);

    esp_http_client_config_t hc = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hc);
    if (!client) {
        free(payload);
        return;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "X-Device-Id", cfg->hostname);

    bool ok = false;
    size_t plen = strlen(payload);
    esp_err_t err = esp_http_client_open(client, plen);
    if (err == ESP_OK &&
        esp_http_client_write(client, payload, plen) == (int)plen) {
        esp_http_client_fetch_headers(client);
        s_stats.last_http_status = esp_http_client_get_status_code(client);
        if (s_stats.last_http_status == 200) {
            ok = true;
            if (report_brownout) s_brownout_reported = true;
            char resp[2048] = {0};
            int rlen = esp_http_client_read_response(client, resp, sizeof(resp) - 1);
            if (rlen > 0) {
                cJSON *j = cJSON_Parse(resp);
                if (j) {
                    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(j, "config_rev");
                    const cJSON *config = cJSON_GetObjectItemCaseSensitive(j, "config");
                    if (cJSON_IsObject(config) && cJSON_IsNumber(rev) &&
                        (uint32_t)rev->valuedouble != *config_rev) {
                        apply_pushed_config(config);
                        *config_rev = (uint32_t)rev->valuedouble;
                    }
                    const cJSON *ota = cJSON_GetObjectItemCaseSensitive(j, "ota");
                    if (cJSON_IsObject(ota)) {
                        const cJSON *ver = cJSON_GetObjectItemCaseSensitive(ota, "version");
                        const cJSON *ourl = cJSON_GetObjectItemCaseSensitive(ota, "url");
                        if (cJSON_IsString(ver) && cJSON_IsString(ourl)) {
                            ota_client_maybe_update(ver->valuestring, ourl->valuestring);
                        }
                    }
                    cJSON_Delete(j);
                }
            }
        }
    } else {
        s_stats.last_http_status = 0;
        ESP_LOGW(TAG, "checkin connect/write failed: %s", esp_err_to_name(err));
    }
    if (ok) {
        s_stats.checkins_ok++;
    } else {
        s_stats.checkins_failed++;
        if (s_stats.checkins_failed <= 3 || s_stats.checkins_failed % 10 == 0) {
            ESP_LOGW(TAG, "checkin failed (http=%d, fails=%u)",
                     s_stats.last_http_status, (unsigned)s_stats.checkins_failed);
        }
    }
    esp_http_client_cleanup(client);
    free(payload);
}

// Upload a stored crash coredump to the server once, then erase it so the
// fleet gets crash forensics without a serial cable.
static void maybe_upload_coredump(const app_cfg_t *cfg)
{
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size == 0) return;

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!part || size > part->size) return;

    uint8_t *buf = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(size);
    if (!buf) return;
    if (esp_partition_read(part, 0, buf, size) != ESP_OK) {
        free(buf);
        return;
    }

    char url[192], auth[96];
    snprintf(url, sizeof(url), "%s/api/v1/coredump", cfg->server_url);
    snprintf(auth, sizeof(auth), "Bearer %s", cfg->server_token);
    esp_http_client_config_t hc = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hc);
    if (!client) {
        free(buf);
        return;
    }
    esp_http_client_set_header(client, "Content-Type", "application/octet-stream");
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "X-Device-Id", cfg->hostname);
    esp_http_client_set_header(client, "X-Firmware-Version",
                               esp_app_get_description()->version);

    if (esp_http_client_open(client, size) == ESP_OK &&
        esp_http_client_write(client, (char *)buf, size) == (int)size) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            ESP_LOGI(TAG, "coredump (%u bytes) uploaded, erasing", (unsigned)size);
            esp_core_dump_image_erase();
        }
    }
    esp_http_client_cleanup(client);
    free(buf);
}

static void checkin_task(void *arg)
{
    uint32_t config_rev = 0;
    bool coredump_checked = false;
    while (true) {
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        if (cfg.server_url[0] != '\0' && net_wifi_is_connected()) {
            do_checkin(&cfg, &config_rev);
            if (!coredump_checked && s_stats.checkins_ok > 0) {
                coredump_checked = true;
                maybe_upload_coredump(&cfg);
            }
            vTaskDelay(pdMS_TO_TICKS(60000));
        } else {
            // Not ready yet — poll cheaply so the first check-in happens
            // seconds after WiFi/pairing come up, not a minute later.
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
    }
}

esp_err_t net_stream_start(void)
{
    // 12 KB stacks: both tasks run TLS handshakes (mbedTLS needs ~10 KB).
    xTaskCreate(upload_task, "ups_upload", 12288, NULL, 7, NULL);
    xTaskCreate(checkin_task, "ups_checkin", 12288, NULL, 5, NULL);
    ESP_LOGI(TAG, "uploader + check-in started");
    return ESP_OK;
}

void net_stream_get_stats(net_stream_stats_t *out)
{
    *out = s_stats;
}
