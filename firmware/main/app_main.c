#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "nvs_flash.h"
#include "esp_ota_ops.h"
#include "mdns.h"

#include "app_cfg.h"
#include "app_log.h"
#include "net_wifi.h"
#include "webui.h"
#include "net_mqtt.h"
#include "net_stream.h"
#include "nut_server.h"
#include "improv_serial.h"
#include "ups_core.h"
#include "ups_hid.h"
#include "ota_client.h"

static const char *TAG = "app_main";

static bool s_net_services_started;

static void start_mdns(void)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);

    ESP_ERROR_CHECK(mdns_init());
    mdns_hostname_set(cfg.hostname);
    mdns_instance_name_set(cfg.device_name);
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    ESP_LOGI(TAG, "mDNS: http://%s.local/", cfg.hostname);
}

static void start_sntp(void)
{
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.start = true;
    esp_netif_sntp_init(&cfg);
}

// mDNS/SNTP/MQTT startup is real work — never run it on the sys_evt task's
// small stack (doing so overflowed it; the handler only spawns a worker).
static void net_services_task(void *arg)
{
    start_mdns();
    start_sntp();
    net_mqtt_start();
    vTaskDelete(NULL);
}

static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (s_net_services_started) return;
    s_net_services_started = true;
    if (xTaskCreate(net_services_task, "net_services", 8192, NULL, 5, NULL)
            != pdPASS) {
        s_net_services_started = false; // retry on next IP event
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    app_log_init(); // remote log ring; best-effort
    ESP_ERROR_CHECK(app_cfg_init());

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               on_got_ip, NULL));
    ESP_ERROR_CHECK(ups_core_init());
    ESP_ERROR_CHECK(net_mqtt_init());
    ESP_ERROR_CHECK(net_wifi_start());
    ESP_ERROR_CHECK(webui_start());
    ESP_ERROR_CHECK(ups_hid_start());
    ESP_ERROR_CHECK(net_stream_start());
    ESP_ERROR_CHECK(nut_server_start());
    ESP_ERROR_CHECK(improv_serial_start());

    // All services came up: confirm this image so the bootloader won't roll
    // back to the previous OTA slot on the next reset.
    ESP_ERROR_CHECK(ota_client_start_probation());

    app_cfg_t cfg;
    app_cfg_get(&cfg);
    ESP_LOGI(TAG, "UPS Monitor booted (%s), provisioned=%d",
             cfg.hostname, app_cfg_is_provisioned());
}
