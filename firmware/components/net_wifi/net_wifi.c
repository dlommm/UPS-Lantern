#include "net_wifi.h"

#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "nvs.h"

#include "app_cfg.h"

static const char *TAG = "net_wifi";

// After this many consecutive STA failures the provisioning AP is brought up
// alongside STA so the user can reach the device and fix credentials.
#define STA_FAILS_BEFORE_AP 20

// --- TX power auto-management ---
#define TX_MAX_DBM 20
#define TX_MIN_DBM 8
#define TX_STEP_DOWN 4
#define TX_STEP_UP 2
#define TX_RECOVER_US (24LL * 3600 * 1000000) // stable uptime before stepping up

static uint8_t s_auto_dbm = TX_MAX_DBM; // persisted auto level
static uint8_t s_cur_dbm = TX_MAX_DBM;
static bool s_tx_auto = true;
static bool s_boot_brownout;
static esp_timer_handle_t s_tx_recover_timer;

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static volatile bool s_connected;
static volatile bool s_ap_active;
static int s_fail_count;
static bool s_provisioned_mode; // started with credentials

static void start_provisioning_ap(void);
static void schedule_ap_teardown(void);

static void tx_save_auto_level(void)
{
    nvs_handle_t h;
    if (nvs_open("net_wifi", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "auto_dbm", s_auto_dbm);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void tx_load_auto_level(void)
{
    nvs_handle_t h;
    if (nvs_open("net_wifi", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, "auto_dbm", &v) == ESP_OK &&
            v >= TX_MIN_DBM && v <= TX_MAX_DBM) {
            s_auto_dbm = v;
        }
        nvs_close(h);
    }
}

void net_wifi_apply_tx_power(void)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    s_tx_auto = (cfg.wifi_tx_dbm == 0);
    s_cur_dbm = s_tx_auto ? s_auto_dbm : cfg.wifi_tx_dbm;
    esp_wifi_set_max_tx_power(s_cur_dbm * 4); // units of 0.25 dBm
    ESP_LOGI(TAG, "WiFi TX power: %d dBm (%s)", s_cur_dbm,
             s_tx_auto ? "auto" : "fixed");
}

// After 24 h of stable uptime, creep auto power back toward full — a good
// power setup converges to 20 dBm, a marginal one settles where it's stable.
static void tx_recover_cb(void *arg)
{
    if (s_tx_auto && s_auto_dbm < TX_MAX_DBM) {
        s_auto_dbm += TX_STEP_UP;
        if (s_auto_dbm > TX_MAX_DBM) s_auto_dbm = TX_MAX_DBM;
        tx_save_auto_level();
        net_wifi_apply_tx_power();
        ESP_LOGI(TAG, "stable for 24h: TX power raised to %d dBm", s_auto_dbm);
    }
}

static void tx_power_init(void)
{
    tx_load_auto_level();
    if (esp_reset_reason() == ESP_RST_BROWNOUT) {
        s_boot_brownout = true;
        if (s_auto_dbm > TX_MIN_DBM) {
            s_auto_dbm = s_auto_dbm >= TX_MIN_DBM + TX_STEP_DOWN
                             ? s_auto_dbm - TX_STEP_DOWN : TX_MIN_DBM;
            tx_save_auto_level();
        }
        ESP_LOGW(TAG, "last reset was a BROWNOUT — check the power supply; "
                      "auto TX level now %d dBm", s_auto_dbm);
    }
    const esp_timer_create_args_t args = {.callback = tx_recover_cb,
                                          .name = "tx_recover"};
    if (esp_timer_create(&args, &s_tx_recover_timer) == ESP_OK) {
        esp_timer_start_periodic(s_tx_recover_timer, TX_RECOVER_US);
    }
}

int net_wifi_tx_power_dbm(void) { return s_cur_dbm; }
bool net_wifi_tx_auto(void) { return s_tx_auto; }
bool net_wifi_boot_brownout(void) { return s_boot_brownout; }

static esp_timer_handle_t s_reconnect_timer;

static void reconnect_timer_cb(void *arg)
{
    esp_wifi_connect();
}

static void schedule_reconnect(int delay_ms)
{
    if (!s_reconnect_timer) {
        const esp_timer_create_args_t args = {
            .callback = reconnect_timer_cb,
            .name = "wifi_reconnect",
        };
        if (esp_timer_create(&args, &s_reconnect_timer) != ESP_OK) return;
    }
    esp_timer_stop(s_reconnect_timer);
    esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            s_connected = false;
            s_fail_count++;
            if (s_provisioned_mode && !s_ap_active && s_fail_count >= STA_FAILS_BEFORE_AP) {
                ESP_LOGW(TAG, "STA failed %d times, enabling rescue AP", s_fail_count);
                start_provisioning_ap();
            }
            // Bounded backoff: 1s .. 15s. Never delay inside the event loop task.
            int delay_ms = s_fail_count < 5 ? 1000 : (s_fail_count < 15 ? 5000 : 15000);
            schedule_reconnect(delay_ms);
            break;
        }
        case WIFI_EVENT_AP_STACONNECTED:
            ESP_LOGI(TAG, "client joined provisioning AP");
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "connected, ip=" IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;
        s_fail_count = 0;
        if (s_ap_active && s_provisioned_mode) schedule_ap_teardown();
    }
}

static void make_ap_ssid(char *buf, size_t cap)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(buf, cap, "UPS-Monitor-%02X%02X", mac[4], mac[5]);
}

static void start_provisioning_ap(void)
{
    if (s_ap_active) return;
    if (!s_ap_netif) s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_config_t ap_cfg = {0};
    make_ap_ssid((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = strlen((char *)ap_cfg.ap.ssid);
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    wifi_mode_t want = (mode == WIFI_MODE_STA || mode == WIFI_MODE_APSTA)
                           ? WIFI_MODE_APSTA : WIFI_MODE_AP;
    ESP_ERROR_CHECK(esp_wifi_set_mode(want));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    esp_netif_ip_info_t ip_info;
    esp_netif_get_ip_info(s_ap_netif, &ip_info);
    dns_hijack_start(ip_info.ip.addr);

    s_ap_active = true;
    ESP_LOGI(TAG, "provisioning AP '%s' up (192.168.4.1)", (char *)ap_cfg.ap.ssid);
}

// The setup AP is open and hijacks DNS; once the station link works again it
// must go away. Wait while someone is still connected to it (e.g. finishing
// the captive-portal wizard), but not forever.
#define AP_TEARDOWN_DELAY_US (120LL * 1000000)
#define AP_TEARDOWN_MAX_WAITS 5
static esp_timer_handle_t s_ap_teardown_timer;
static int s_ap_teardown_waits;

static void ap_teardown_cb(void *arg)
{
    if (!s_ap_active || !s_connected) return;
    wifi_sta_list_t stations = {0};
    if (esp_wifi_ap_get_sta_list(&stations) == ESP_OK && stations.num > 0 &&
        ++s_ap_teardown_waits < AP_TEARDOWN_MAX_WAITS) {
        esp_timer_start_once(s_ap_teardown_timer, AP_TEARDOWN_DELAY_US);
        return;
    }
    dns_hijack_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_active = false;
    ESP_LOGI(TAG, "WiFi stable again: setup AP closed");
}

static void schedule_ap_teardown(void)
{
    if (!s_ap_teardown_timer) {
        const esp_timer_create_args_t args = {.callback = ap_teardown_cb,
                                              .name = "ap_teardown"};
        if (esp_timer_create(&args, &s_ap_teardown_timer) != ESP_OK) return;
    }
    s_ap_teardown_waits = 0;
    esp_timer_stop(s_ap_teardown_timer);
    esp_timer_start_once(s_ap_teardown_timer, AP_TEARDOWN_DELAY_US);
}

static void configure_sta_from_cfg(void)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);

    wifi_config_t sta_cfg = {0};
    strlcpy((char *)sta_cfg.sta.ssid, cfg.wifi_ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, cfg.wifi_pass, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));

    esp_netif_set_hostname(s_sta_netif, cfg.hostname);
}

esp_err_t net_wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    // Default event loop is created by app_main before this.
    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    s_provisioned_mode = app_cfg_is_provisioned();
    if (s_provisioned_mode) {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        configure_sta_from_cfg();
        ESP_ERROR_CHECK(esp_wifi_start());
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_start());
        start_provisioning_ap();
    }

    // Full-power TX bursts brown out boards on weak USB supplies; auto mode
    // backs off after brownout resets and recovers when the board runs stable.
    tx_power_init();
    net_wifi_apply_tx_power();
    return ESP_OK;
}

void net_wifi_apply_credentials(void)
{
    s_provisioned_mode = app_cfg_is_provisioned();
    if (!s_provisioned_mode) return;

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_AP) {
        // Provisioning-only mode: add STA alongside the AP so the setup page
        // stays reachable until the connection succeeds.
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }
    configure_sta_from_cfg();
    s_fail_count = 0;
    esp_wifi_disconnect();
    esp_wifi_connect();
    ESP_LOGI(TAG, "applying new WiFi credentials");
}

bool net_wifi_is_connected(void) { return s_connected; }
bool net_wifi_ap_active(void) { return s_ap_active; }

int net_wifi_rssi(void)
{
    if (!s_connected) return 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
    return ap.rssi;
}

void net_wifi_ip_str(char *buf, size_t cap)
{
    strlcpy(buf, "0.0.0.0", cap);
    if (!s_sta_netif || !s_connected) return;
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(s_sta_netif, &info) == ESP_OK) {
        snprintf(buf, cap, IPSTR, IP2STR(&info.ip));
    }
}

esp_err_t net_wifi_scan(wifi_ap_record_t *recs, uint16_t *count)
{
    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_AP) {
        // Scanning requires the STA interface.
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }
    wifi_scan_config_t sc = {.show_hidden = false};
    esp_err_t err = esp_wifi_scan_start(&sc, true /* block */);
    if (err != ESP_OK) return err;
    return esp_wifi_scan_get_ap_records(count, recs);
}
