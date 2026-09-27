#include "ota_client.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_https_ota.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "ups_core.h"

static const char *TAG = "ota_client";

static volatile bool s_in_progress;
static const char * volatile s_state = "idle";
static char s_url[192];
static char s_version[32];

// An image the bootloader rolled back (crash or failed probation) is never
// installed again automatically — otherwise a bad build would re-flash and
// roll back forever. A newer target version clears the block.
static char s_rejected[32];
// Failed downloads back off per version instead of retrying every check-in.
static char s_failed_version[32];
static int64_t s_retry_after_us;
static int s_fail_count;

static void ota_task(void *arg)
{
    ESP_LOGI(TAG, "starting OTA from %s", s_url);
    s_state = "updating";

    esp_http_client_config_t http = {
        .url = s_url,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t ota = {
        .http_config = &http,
    };

    esp_err_t err = esp_https_ota(&ota);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "OTA complete, rebooting");
        ups_core_checkpoint(); // keep unacknowledged history when enabled
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
    if (strcmp(s_failed_version, s_version) != 0) s_fail_count = 0;
    strlcpy(s_failed_version, s_version, sizeof(s_failed_version));
    s_fail_count++;
    int64_t backoff_s = 60LL << (s_fail_count < 6 ? s_fail_count - 1 : 5); // 1..32 min
    s_retry_after_us = esp_timer_get_time() + backoff_s * 1000000;
    s_state = "failed";
    s_in_progress = false;
    vTaskDelete(NULL);
}

esp_err_t ota_client_maybe_update(const char *version, const char *url)
{
    if (!version || !url || !url[0]) return ESP_ERR_INVALID_ARG;
    if (s_in_progress || strcmp(s_state,"probation")==0) return ESP_ERR_INVALID_STATE;
    if (strcmp(version, esp_app_get_description()->version) == 0) return ESP_OK;
    if (s_rejected[0] && strcmp(version, s_rejected) == 0) return ESP_ERR_INVALID_VERSION;
    if (strcmp(version, s_failed_version) == 0 && esp_timer_get_time() < s_retry_after_us)
        return ESP_ERR_INVALID_STATE;

    strlcpy(s_url, url, sizeof(s_url));
    strlcpy(s_version, version, sizeof(s_version));
    s_in_progress = true;
    if (xTaskCreate(ota_task, "ota", 8192, NULL, 5, NULL) != pdPASS) {
        s_in_progress = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool ota_client_in_progress(void) { return s_in_progress; }
const char *ota_client_rejected_version(void) { return s_rejected; }
const char *ota_client_state(void) { return s_state; }

static volatile uint32_t s_heartbeat,s_usb_heartbeat;
void ota_client_health_heartbeat(void) { s_heartbeat=(uint32_t)(esp_timer_get_time()/1000000); }
void ota_client_usb_heartbeat(void) { s_usb_heartbeat=(uint32_t)(esp_timer_get_time()/1000000); }
static void probation_task(void *arg)
{
    int64_t start=esp_timer_get_time();
    bool healthy=true;
    while (esp_timer_get_time()-start < 120000000) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        uint32_t now=(uint32_t)(esp_timer_get_time()/1000000);
        if (!heap_caps_check_integrity_all(false) || esp_get_free_heap_size()<12000) healthy=false;
        if (now>30 && (now-s_heartbeat>30 || now-s_usb_heartbeat>30)) healthy=false;
        ups_info_t info;ups_core_get_info(&info);
        if(now>60 && info.attached && ups_core_stale())healthy=false;
    }
    if (healthy && esp_ota_mark_app_valid_cancel_rollback()==ESP_OK) s_state="valid";
    else { s_state="failed"; esp_ota_mark_app_invalid_rollback_and_reboot(); }
    vTaskDelete(NULL);
}
esp_err_t ota_client_start_probation(void)
{
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    esp_app_desc_t desc;
    if (invalid && esp_ota_get_partition_description(invalid, &desc) == ESP_OK &&
        strcmp(desc.version, esp_app_get_description()->version) != 0) {
        strlcpy(s_rejected, desc.version, sizeof(s_rejected));
        ESP_LOGW(TAG, "firmware %s was rolled back; it will not be reinstalled", s_rejected);
    }
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(),&state)!=ESP_OK || state!=ESP_OTA_IMG_PENDING_VERIFY) {
        s_state="valid"; return ESP_OK;
    }
    s_state="probation";
    return xTaskCreate(probation_task,"ota_health",4096,NULL,5,NULL)==pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
