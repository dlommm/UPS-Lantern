#include "ota_client.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_https_ota.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_system.h"

static const char *TAG = "ota_client";

static volatile bool s_in_progress;
static const char *s_state = "idle";
static char s_url[192];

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
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
    s_state = "failed";
    s_in_progress = false;
    vTaskDelete(NULL);
}

esp_err_t ota_client_maybe_update(const char *version, const char *url)
{
    if (!version || !url || !url[0]) return ESP_ERR_INVALID_ARG;
    if (s_in_progress) return ESP_ERR_INVALID_STATE;
    if (strcmp(version, esp_app_get_description()->version) == 0) return ESP_OK;

    strlcpy(s_url, url, sizeof(s_url));
    s_in_progress = true;
    if (xTaskCreate(ota_task, "ota", 8192, NULL, 5, NULL) != pdPASS) {
        s_in_progress = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool ota_client_in_progress(void) { return s_in_progress; }
const char *ota_client_state(void) { return s_state; }
