// Improv WiFi serial provisioning (https://www.improv-wifi.com/serial/).
// Shares UART0 with console logging, like ESPHome does: the browser-side
// tooling scans the stream for "IMPROV" frames and ignores log noise.

#include "improv_serial.h"

#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_wifi.h"

#include "cJSON.h"

#include "app_cfg.h"
#include "app_cfg_json.h"
#include "net_wifi.h"

static const char *TAG = "improv";

#define IMPROV_UART UART_NUM_0
#define IMPROV_VERSION 1

// Packet types
#define T_CURRENT_STATE 0x01
#define T_ERROR_STATE 0x02
#define T_RPC_COMMAND 0x03
#define T_RPC_RESULT 0x04

// States
#define STATE_READY 0x02
#define STATE_PROVISIONING 0x03
#define STATE_PROVISIONED 0x04

// Errors
#define ERR_NONE 0x00
#define ERR_INVALID_RPC 0x01
#define ERR_UNKNOWN_CMD 0x02
#define ERR_UNABLE_CONNECT 0x03

// RPC commands
#define CMD_WIFI_SETTINGS 0x01
#define CMD_GET_CURRENT_STATE 0x02
#define CMD_GET_DEVICE_INFO 0x03
#define CMD_GET_WIFI_NETWORKS 0x04
// Vendor extension: fleet-server pairing over the cable. Browsers can only
// use WebSerial from HTTPS pages, and those may not fetch the board's plain
// HTTP API (mixed content) — so the flasher pairs here instead.
// Payload: [len, server_url..., len, join_token...]; result: ["ok"].
#define CMD_SET_SERVER 0xA0

static const uint8_t MAGIC[6] = {'I', 'M', 'P', 'R', 'O', 'V'};

static void send_packet(uint8_t type, const uint8_t *data, uint8_t len)
{
    uint8_t pkt[9 + 256];
    memcpy(pkt, MAGIC, 6);
    pkt[6] = IMPROV_VERSION;
    pkt[7] = type;
    pkt[8] = len;
    memcpy(&pkt[9], data, len);
    uint8_t sum = 0;
    for (int i = 0; i < 9 + len; i++) sum += pkt[i];
    pkt[9 + len] = sum;
    uart_write_bytes(IMPROV_UART, pkt, 10 + len);
}

static void send_state(uint8_t state)
{
    send_packet(T_CURRENT_STATE, &state, 1);
}

static void send_error(uint8_t err)
{
    send_packet(T_ERROR_STATE, &err, 1);
}

// RPC result payload: [cmd, total_len, (len,str)...]
static void send_rpc_result(uint8_t cmd, const char *const *strings, int n)
{
    uint8_t data[256];
    int pos = 2;
    for (int i = 0; i < n; i++) {
        size_t sl = strlen(strings[i]);
        if (pos + 1 + sl > sizeof(data)) break;
        data[pos++] = (uint8_t)sl;
        memcpy(&data[pos], strings[i], sl);
        pos += sl;
    }
    data[0] = cmd;
    data[1] = (uint8_t)(pos - 2);
    send_packet(T_RPC_RESULT, data, pos);
}

static void send_device_url(uint8_t cmd)
{
    char ip[16], url[32];
    net_wifi_ip_str(ip, sizeof(ip));
    snprintf(url, sizeof(url), "http://%s/", ip);
    const char *strs[] = {url};
    send_rpc_result(cmd, strs, 1);
}

static void handle_wifi_settings(const uint8_t *data, uint8_t len)
{
    if (len < 2) {
        send_error(ERR_INVALID_RPC);
        return;
    }
    uint8_t ssid_len = data[0];
    if (1 + ssid_len + 1 > len) {
        send_error(ERR_INVALID_RPC);
        return;
    }
    uint8_t pass_len = data[1 + ssid_len];
    if (2 + ssid_len + pass_len > len) {
        send_error(ERR_INVALID_RPC);
        return;
    }

    app_cfg_t cfg;
    app_cfg_get(&cfg);
    size_t sl = ssid_len < sizeof(cfg.wifi_ssid) - 1 ? ssid_len : sizeof(cfg.wifi_ssid) - 1;
    size_t pl = pass_len < sizeof(cfg.wifi_pass) - 1 ? pass_len : sizeof(cfg.wifi_pass) - 1;
    memcpy(cfg.wifi_ssid, &data[1], sl);
    cfg.wifi_ssid[sl] = '\0';
    memcpy(cfg.wifi_pass, &data[2 + ssid_len], pl);
    cfg.wifi_pass[pl] = '\0';
    app_cfg_set(&cfg);

    ESP_LOGI(TAG, "WiFi credentials received for '%s'", cfg.wifi_ssid);
    send_state(STATE_PROVISIONING);
    net_wifi_apply_credentials();

    // Wait up to 30 s for the connection.
    for (int i = 0; i < 60; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (net_wifi_is_connected()) {
            send_state(STATE_PROVISIONED);
            send_device_url(CMD_WIFI_SETTINGS);
            return;
        }
    }
    send_state(STATE_READY);
    send_error(ERR_UNABLE_CONNECT);
}

static void handle_set_server(const uint8_t *data, uint8_t len)
{
    char url[129], token[65];
    uint8_t url_len = len ? data[0] : 0;
    if (len < 2 || 1 + url_len + 1 > len || url_len >= sizeof(url)) {
        send_error(ERR_INVALID_RPC);
        return;
    }
    uint8_t token_len = data[1 + url_len];
    if (2 + url_len + token_len > len || token_len >= sizeof(token)) {
        send_error(ERR_INVALID_RPC);
        return;
    }
    memcpy(url, &data[1], url_len);
    url[url_len] = '\0';
    memcpy(token, &data[2 + url_len], token_len);
    token[token_len] = '\0';

    cJSON *cfg = cJSON_CreateObject();
    cJSON_AddStringToObject(cfg, "server_url", url);
    cJSON_AddStringToObject(cfg, "server_token", token);
    esp_err_t err = cfg ? app_cfg_merge_json(cfg, NULL) : ESP_ERR_NO_MEM;
    cJSON_Delete(cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "server pairing rejected: %s", esp_err_to_name(err));
        send_error(ERR_INVALID_RPC);
        return;
    }
    ESP_LOGI(TAG, "paired with fleet server %s", url);
    const char *strs[] = {"ok"};
    send_rpc_result(CMD_SET_SERVER, strs, 1);
}

static void handle_get_wifi_networks(void)
{
    enum { MAX_APS = 15 };
    wifi_ap_record_t *recs = calloc(MAX_APS, sizeof(wifi_ap_record_t));
    uint16_t count = MAX_APS;
    if (recs && net_wifi_scan(recs, &count) == ESP_OK) {
        for (int i = 0; i < count; i++) {
            if (!recs[i].ssid[0]) continue;
            char rssi[8];
            snprintf(rssi, sizeof(rssi), "%d", recs[i].rssi);
            const char *strs[] = {
                (const char *)recs[i].ssid, rssi,
                recs[i].authmode == WIFI_AUTH_OPEN ? "NO" : "YES",
            };
            send_rpc_result(CMD_GET_WIFI_NETWORKS, strs, 3);
        }
    }
    free(recs);
    // Empty result terminates the list.
    send_rpc_result(CMD_GET_WIFI_NETWORKS, NULL, 0);
}

static void handle_rpc(const uint8_t *data, uint8_t len)
{
    if (len < 2) {
        send_error(ERR_INVALID_RPC);
        return;
    }
    uint8_t cmd = data[0];
    uint8_t dlen = data[1];
    if (2 + dlen > len) {
        send_error(ERR_INVALID_RPC);
        return;
    }

    switch (cmd) {
    case CMD_WIFI_SETTINGS:
        handle_wifi_settings(&data[2], dlen);
        break;
    case CMD_GET_CURRENT_STATE:
        if (net_wifi_is_connected()) {
            send_state(STATE_PROVISIONED);
            send_device_url(CMD_GET_CURRENT_STATE);
        } else {
            send_state(STATE_READY);
        }
        break;
    case CMD_GET_DEVICE_INFO: {
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        const char *strs[] = {
            "esp32-ups-mon",
            esp_app_get_description()->version,
            "ESP32-S3",
            cfg.device_name,
        };
        send_rpc_result(CMD_GET_DEVICE_INFO, strs, 4);
        break;
    }
    case CMD_GET_WIFI_NETWORKS:
        handle_get_wifi_networks();
        break;
    case CMD_SET_SERVER:
        handle_set_server(&data[2], dlen);
        break;
    default:
        send_error(ERR_UNKNOWN_CMD);
        break;
    }
}

static void improv_task(void *arg)
{
    uint8_t buf[300];
    size_t pos = 0; // bytes matched/collected of the current frame

    while (true) {
        uint8_t b;
        int r = uart_read_bytes(IMPROV_UART, &b, 1, pdMS_TO_TICKS(1000));
        if (r <= 0) continue;

        if (pos < 6) {
            if (b == MAGIC[pos]) {
                buf[pos++] = b;
            } else {
                pos = (b == MAGIC[0]) ? 1 : 0;
            }
            continue;
        }
        buf[pos++] = b;
        if (pos < 9) continue;

        uint8_t dlen = buf[8];
        if (pos < (size_t)(10 + dlen)) {
            if (pos >= sizeof(buf)) pos = 0;
            continue;
        }

        // Full frame: verify checksum.
        uint8_t sum = 0;
        for (int i = 0; i < 9 + dlen; i++) sum += buf[i];
        if (sum == buf[9 + dlen] && buf[6] == IMPROV_VERSION) {
            if (buf[7] == T_RPC_COMMAND) handle_rpc(&buf[9], dlen);
        }
        pos = 0;
    }
}

esp_err_t improv_serial_start(void)
{
    // The console may already have installed the driver; tolerate that.
    esp_err_t err = uart_driver_install(IMPROV_UART, 1024, 1024, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    // Config merges keep an app_cfg_t (~800 B) plus NVS frames on this stack.
    if (xTaskCreate(improv_task, "improv", 6144, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Improv serial provisioning ready");
    return ESP_OK;
}
