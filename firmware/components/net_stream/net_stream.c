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
#include "ups_hid.h"
#include "app_log.h"
#include "nvs.h"
#include "esp_system.h"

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
    hdr->flags = recs[0].ts_us >= 1700000000000000LL ? 1 : (epoch_offset(&off) ? 1 : 0);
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
        ota_client_health_heartbeat();
        // Never mix restored epoch records and this boot monotonic records.
        bool absolute = recs[0].ts_us >= 1700000000000000LL;
        for (size_t i=1;i<n;i++) if ((recs[i].ts_us>=1700000000000000LL)!=absolute) { n=i; break; }

        int acked = upload_frame(cfg, recs, n);
        if (acked < 0) {
            ups_core_consume(0); // release the upload lease without consuming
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
    int64_t last_flush_us = 0, last_checkpoint_us = 0;

    while (true) {
        ota_client_health_heartbeat();
        if (esp_timer_get_time()-last_checkpoint_us >= 60000000) {
            ups_core_checkpoint(); last_checkpoint_us=esp_timer_get_time();
        }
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
        bool near_full = pending > ups_core_capacity() * 3 / 4; // 75% of the PSRAM ring

        bool should_flush = false;
        if (mode == UPLOAD_MODE_REALTIME) {
            // Records are already coalesced into one frame by the 250 ms task
            // cadence. Flush immediately so the live stream stays sub-second;
            // every original device timestamp remains intact.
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

static esp_err_t apply_pushed_config(const cJSON *config)
{
    app_cfg_changes_t ch;
    esp_err_t err=app_cfg_merge_json(config, &ch);
    if (err != ESP_OK) return err;
    ESP_LOGI(TAG, "server config applied (wifi=%d mqtt=%d)", ch.wifi, ch.mqtt);
    if (ch.mqtt) net_mqtt_apply();
    if (ch.wifi) net_wifi_apply_credentials();
    net_wifi_apply_tx_power();
    return ESP_OK;
}

// A single durable command ledger prevents replaying side effects after resets.
// The server delivers one command at a time until it receives a terminal result.
static char s_command_id[65], s_command_status[16], s_command_error[96];
static cJSON *s_command_result;
static bool s_reboot_pending;
static char s_config_error[96];
static bool command_save(void)
{
    nvs_handle_t h; if(nvs_open("commands",NVS_READWRITE,&h)!=ESP_OK)return false;
    cJSON *j=cJSON_CreateObject();
    cJSON_AddStringToObject(j,"id",s_command_id); cJSON_AddStringToObject(j,"status",s_command_status);
    cJSON_AddStringToObject(j,"error",s_command_error);
    char *str=cJSON_PrintUnformatted(j); cJSON_Delete(j);
    esp_err_t err=str?nvs_set_str(h,"last",str):ESP_ERR_NO_MEM;
    if(err==ESP_OK) { err=nvs_commit(h); }
    free(str);nvs_close(h);return err==ESP_OK;
}
static void command_restore(void)
{
    nvs_handle_t h;if(nvs_open("commands",NVS_READONLY,&h)!=ESP_OK)return;
    char buf[256];size_t n=sizeof(buf);esp_err_t err=nvs_get_str(h,"last",buf,&n);nvs_close(h);
    if(err!=ESP_OK)return;
    cJSON *j=cJSON_Parse(buf);if(!j)return;
    const cJSON *id=cJSON_GetObjectItem(j,"id"),*st=cJSON_GetObjectItem(j,"status"),*er=cJSON_GetObjectItem(j,"error");
    if(cJSON_IsString(id))strlcpy(s_command_id,id->valuestring,sizeof(s_command_id));
    if(cJSON_IsString(st))strlcpy(s_command_status,st->valuestring,sizeof(s_command_status));
    if(cJSON_IsString(er))strlcpy(s_command_error,er->valuestring,sizeof(s_command_error));
    cJSON_Delete(j);
    if(strcmp(s_command_status,"executing")==0){strlcpy(s_command_status,"failed",sizeof(s_command_status));strlcpy(s_command_error,"Interrupted by reset; command was not repeated",sizeof(s_command_error));command_save();}
}
static void execute_command(const cJSON *cmd)
{
    const cJSON *id=cJSON_GetObjectItem(cmd,"id"),*kind=cJSON_GetObjectItem(cmd,"kind"),*args=cJSON_GetObjectItem(cmd,"args");
    if(!cJSON_IsString(id)||!cJSON_IsString(kind)||strlen(id->valuestring)>=sizeof(s_command_id))return;
    if(strcmp(id->valuestring,s_command_id)==0)return;
    strlcpy(s_command_id,id->valuestring,sizeof(s_command_id));strlcpy(s_command_status,"executing",sizeof(s_command_status));s_command_error[0]=0;
    if(!command_save()){strlcpy(s_command_status,"failed",sizeof(s_command_status));strlcpy(s_command_error,"Could not persist command ledger",sizeof(s_command_error));return;}
    esp_err_t err=ESP_ERR_NOT_SUPPORTED;
    cJSON_Delete(s_command_result);s_command_result=NULL;
    if(strcmp(kind->valuestring,"self_test")==0)err=ups_hid_self_test(cJSON_IsTrue(cJSON_GetObjectItem(args,"deep")));
    else if(strcmp(kind->valuestring,"beeper")==0){const cJSON *en=cJSON_GetObjectItem(args,"enable");err=cJSON_IsBool(en)?ups_hid_set_beeper(cJSON_IsTrue(en)):ESP_ERR_INVALID_ARG;}
    else if(strcmp(kind->valuestring,"reboot")==0){s_reboot_pending=true;err=ESP_OK;}
    else if(strcmp(kind->valuestring,"diagnostics")==0){
        s_command_result=cJSON_CreateObject();char *hex=malloc(4100);
        if(hex){ups_hid_descriptor_hex(hex,4100);cJSON_AddStringToObject(s_command_result,"descriptor_hex",hex);free(hex);}
        cJSON_AddNumberToObject(s_command_result,"reset_reason",esp_reset_reason());
        cJSON_AddNumberToObject(s_command_result,"heap_min",esp_get_minimum_free_heap_size());
        // Raw logs can contain configuration/URLs: export a redacted summary.
        cJSON_AddNumberToObject(s_command_result,"log_bytes",app_log_total());
        cJSON_AddStringToObject(s_command_result,"logs","Log text omitted to protect credentials; use the authenticated local log viewer.");err=ESP_OK;
    }
    strlcpy(s_command_status,err==ESP_OK?"succeeded":"failed",sizeof(s_command_status));
    if(err!=ESP_OK)strlcpy(s_command_error,esp_err_to_name(err),sizeof(s_command_error));
    if(!command_save()) {s_reboot_pending=false;strlcpy(s_command_status,"failed",sizeof(s_command_status));strlcpy(s_command_error,"Result persistence failed",sizeof(s_command_error));}
}
// Least remaining stack across every task (bytes) and which task it is, so the
// fleet sees an overflow coming before a coredump arrives.
static void add_stack_headroom(cJSON *root)
{
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *tasks = malloc(n * sizeof(*tasks));
    if (!tasks) return;
    n = uxTaskGetSystemState(tasks, n, NULL);
    const TaskStatus_t *worst = NULL;
    for (UBaseType_t i = 0; i < n; i++) {
        // IDLE/timer tasks are sized by IDF and never run our code.
        if (strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) continue;
        if (!worst || tasks[i].usStackHighWaterMark < worst->usStackHighWaterMark)
            worst = &tasks[i];
    }
    if (worst) {
        // ESP-IDF reports the high-water mark in bytes (StackType_t is uint8_t).
        cJSON_AddNumberToObject(root, "stack_min_bytes",
                                worst->usStackHighWaterMark * sizeof(StackType_t));
        cJSON_AddStringToObject(root, "stack_min_task", worst->pcTaskName);
    }
    free(tasks);
}

static void do_checkin(const app_cfg_t *cfg, uint32_t *config_rev)
{
    char ip[16];
    net_wifi_ip_str(ip, sizeof(ip));
    ups_info_t info;
    ups_core_get_info(&info);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", cfg->hostname);
    cJSON_AddBoolToObject(root,"ups_attached",info.attached);
    cJSON_AddBoolToObject(root,"ups_stale",ups_core_stale());
    int64_t read=ups_core_last_read_us();
    cJSON_AddNumberToObject(root,"last_usb_read_age_s",read?(esp_timer_get_time()-read)/1000000:-1);
    cJSON_AddNumberToObject(root,"usb_reconnects",ups_core_reconnects());
    cJSON_AddNumberToObject(root,"reset_reason",esp_reset_reason());
    cJSON_AddNumberToObject(root,"buffer_capacity",ups_core_capacity());
    cJSON_AddNumberToObject(root,"critical_dropped",ups_core_critical_dropped());
    add_stack_headroom(root);
    cJSON_AddBoolToObject(root,"upload_healthy",s_stats.healthy);
    cJSON_AddNumberToObject(root,"last_upload_age_s",s_stats.last_ok_us?(esp_timer_get_time()-s_stats.last_ok_us)/1000000:-1);
    if(s_config_error[0])cJSON_AddStringToObject(root,"config_error",s_config_error);
    if(s_command_id[0] && strcmp(s_command_status,"executing")!=0){
        cJSON *arr=cJSON_AddArrayToObject(root,"command_results"),*r=cJSON_CreateObject();
        cJSON_AddStringToObject(r,"id",s_command_id);cJSON_AddStringToObject(r,"status",s_command_status);
        if(s_command_error[0])cJSON_AddStringToObject(r,"error",s_command_error);
        if(s_command_result)cJSON_AddItemToObject(r,"result",cJSON_Duplicate(s_command_result,true));
        cJSON_AddItemToArray(arr,r);
    }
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
    if (ota_client_rejected_version()[0])
        cJSON_AddStringToObject(root, "ota_rejected", ota_client_rejected_version());
    ups_field_state_t state[UPS_F_MAX];
    ups_core_get_state(state);
    cJSON *snapshot = cJSON_AddObjectToObject(root, "state");
    for (int field = 0; field < UPS_F_MAX; field++) {
        const char *field_name = ups_field_name((ups_field_t)field);
        if (state[field].seen && field_name) {
            cJSON_AddNumberToObject(snapshot, field_name, state[field].value);
        }
    }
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
            char resp[8192] = {0};
            int rlen = esp_http_client_read_response(client, resp, sizeof(resp) - 1);
            if (rlen > 0) {
                cJSON *j = cJSON_Parse(resp);
                if (j) {
                    const cJSON *enroll=cJSON_GetObjectItem(j,"enrollment");
                    const cJSON *token=cJSON_GetObjectItem(enroll,"device_token");
                    if(cJSON_IsString(token)&&strlen(token->valuestring)<sizeof(cfg->server_token)){
                        app_cfg_t next;app_cfg_get(&next);strlcpy(next.server_token,token->valuestring,sizeof(next.server_token));app_cfg_set(&next);
                    }
                    const cJSON *acks=cJSON_GetObjectItem(j,"command_acks"),*ack;
                    cJSON_ArrayForEach(ack,acks)if(cJSON_IsString(ack)&&strcmp(ack->valuestring,s_command_id)==0 && s_reboot_pending){ups_core_checkpoint();esp_restart();}
                    const cJSON *commands=cJSON_GetObjectItem(j,"commands");
                    if(cJSON_IsArray(commands)&&cJSON_GetArraySize(commands)>0)execute_command(cJSON_GetArrayItem(commands,0));
                    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(j, "config_rev");
                    const cJSON *config = cJSON_GetObjectItemCaseSensitive(j, "config");
                    if (cJSON_IsObject(config) && cJSON_IsNumber(rev) &&
                        (uint32_t)rev->valuedouble != *config_rev) {
                        esp_err_t applied=apply_pushed_config(config);
                        if(applied==ESP_OK){*config_rev=(uint32_t)rev->valuedouble;s_config_error[0]=0;}
                        else strlcpy(s_config_error,esp_err_to_name(applied),sizeof(s_config_error));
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
    command_restore();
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
            vTaskDelay(pdMS_TO_TICKS(15000));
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
    if(xTaskCreate(upload_task, "ups_upload", 12288, NULL, 7, NULL)!=pdPASS)return ESP_ERR_NO_MEM;
    if(xTaskCreate(checkin_task, "ups_checkin", 20480, NULL, 5, NULL)!=pdPASS)return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "uploader + check-in started");
    return ESP_OK;
}

void net_stream_get_stats(net_stream_stats_t *out)
{
    *out = s_stats;
}
