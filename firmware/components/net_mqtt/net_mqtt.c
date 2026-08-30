#include "net_mqtt.h"

#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "mqtt_client.h"
#include "cJSON.h"

#include "app_cfg.h"
#include "ups_core.h"
#include "ups_hid.h"

static const char *TAG = "net_mqtt";

typedef struct {
    const char *name;       // human name suffix
    const char *dev_class;  // HA device_class or NULL
    const char *unit;       // unit_of_measurement or NULL
    const char *state_class;// "measurement" or NULL
    int decimals;
} field_meta_t;

static const field_meta_t s_meta[UPS_F_MAX] = {
    [UPS_F_INPUT_VOLTAGE]   = {"Input Voltage", "voltage", "V", "measurement", 1},
    [UPS_F_OUTPUT_VOLTAGE]  = {"Output Voltage", "voltage", "V", "measurement", 1},
    [UPS_F_INPUT_FREQ]      = {"Input Frequency", "frequency", "Hz", "measurement", 1},
    [UPS_F_OUTPUT_FREQ]     = {"Output Frequency", "frequency", "Hz", "measurement", 1},
    [UPS_F_LOAD_PCT]        = {"Load", NULL, "%", "measurement", 0},
    [UPS_F_OUTPUT_WATTS]    = {"Output Power", "power", "W", "measurement", 0},
    [UPS_F_NOMINAL_POWER_W] = {"Nominal Power", "power", "W", NULL, 0},
    [UPS_F_BATTERY_PCT]     = {"Battery", "battery", "%", "measurement", 0},
    [UPS_F_RUNTIME_S]       = {"Runtime", "duration", "s", "measurement", 0},
    [UPS_F_BATTERY_VOLTAGE] = {"Battery Voltage", "voltage", "V", "measurement", 1},
    [UPS_F_TEMPERATURE_C]   = {"Temperature", "temperature", "°C", "measurement", 1},
    [UPS_F_AC_PRESENT]      = {"AC Power", "power", NULL, NULL, 0},
    [UPS_F_CHARGING]        = {"Charging", "battery_charging", NULL, NULL, 0},
    [UPS_F_DISCHARGING]     = {"On Battery", NULL, NULL, NULL, 0},
    [UPS_F_LOW_BATTERY]     = {"Low Battery", "battery", NULL, NULL, 0},
    [UPS_F_OVERLOAD]        = {"Overload", "problem", NULL, NULL, 0},
    [UPS_F_NEED_REPLACEMENT]= {"Replace Battery", "problem", NULL, NULL, 0},
    [UPS_F_SHUTDOWN_IMMINENT]={"Shutdown Imminent", "problem", NULL, NULL, 0},
    [UPS_F_ENERGY_WH]       = {"Energy", "energy", "Wh", "total_increasing", 0},
};

static esp_mqtt_client_handle_t s_client;
static volatile bool s_connected;
static bool s_discovery_sent;
static bool s_ups_was_attached;
static int64_t s_last_pub_us[UPS_F_MAX];
static char s_devid[32];

static void topic_state(char *buf, size_t cap, ups_field_t f)
{
    snprintf(buf, cap, "upsmon/%s/state/%s", s_devid, ups_field_name(f));
}

static void topic_avail(char *buf, size_t cap)
{
    snprintf(buf, cap, "upsmon/%s/availability", s_devid);
}

static void publish_field(ups_field_t f, float v, bool retained)
{
    if (!s_connected || !s_client) return;
    char topic[96], payload[24];
    topic_state(topic, sizeof(topic), f);
    if (ups_field_is_flag(f)) {
        snprintf(payload, sizeof(payload), "%d", v != 0.0f ? 1 : 0);
    } else {
        snprintf(payload, sizeof(payload), "%.*f", s_meta[f].decimals, v);
    }
    esp_mqtt_client_publish(s_client, topic, payload, 0, 0, retained ? 1 : 0);
}

// ups_core change subscription. Flags publish instantly; numeric sensors obey
// the configured per-sensor rate limit (full resolution goes to the server
// path, not MQTT).
static void on_ups_change(ups_field_t f, float v, int64_t ts_us, void *arg)
{
    if (!s_connected) return;
    if (!ups_field_is_flag(f)) {
        app_cfg_t cfg;
        app_cfg_get(&cfg);
        int64_t min_gap = (int64_t)cfg.mqtt_min_interval_ms * 1000;
        if (ts_us - s_last_pub_us[f] < min_gap) return;
        s_last_pub_us[f] = ts_us;
    }
    publish_field(f, v, true);
}

static void add_device_block(cJSON *root, const app_cfg_t *cfg, const ups_info_t *info)
{
    cJSON *dev = cJSON_AddObjectToObject(root, "dev");
    cJSON *ids = cJSON_AddArrayToObject(dev, "ids");
    cJSON_AddItemToArray(ids, cJSON_CreateString(s_devid));
    cJSON_AddStringToObject(dev, "name", cfg->device_name);
    cJSON_AddStringToObject(dev, "sw", esp_app_get_description()->version);
    if (info->attached) {
        cJSON_AddStringToObject(dev, "mf", info->manufacturer[0] ? info->manufacturer
                                                                 : info->vendor);
        cJSON_AddStringToObject(dev, "mdl", info->product);
    } else {
        cJSON_AddStringToObject(dev, "mf", "ESP32 UPS Monitor");
    }
}

static void publish_discovery(void)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    ups_info_t info;
    ups_core_get_info(&info);

    char avail[64];
    topic_avail(avail, sizeof(avail));

    for (int f = 0; f < UPS_F_MAX; f++) {
        bool flag = ups_field_is_flag(f);
        char obj_id[64], cfg_topic[160], state[96];
        snprintf(obj_id, sizeof(obj_id), "%s_%s", s_devid, ups_field_name(f));
        snprintf(cfg_topic, sizeof(cfg_topic), "%s/%s/%s/config", cfg.ha_prefix,
                 flag ? "binary_sensor" : "sensor", obj_id);
        topic_state(state, sizeof(state), f);

        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "name", s_meta[f].name);
        cJSON_AddStringToObject(root, "uniq_id", obj_id);
        cJSON_AddStringToObject(root, "stat_t", state);
        cJSON_AddStringToObject(root, "avty_t", avail);
        if (s_meta[f].dev_class)
            cJSON_AddStringToObject(root, "dev_cla", s_meta[f].dev_class);
        if (flag) {
            cJSON_AddStringToObject(root, "pl_on", "1");
            cJSON_AddStringToObject(root, "pl_off", "0");
        } else {
            if (s_meta[f].unit)
                cJSON_AddStringToObject(root, "unit_of_meas", s_meta[f].unit);
            if (s_meta[f].state_class)
                cJSON_AddStringToObject(root, "stat_cla", s_meta[f].state_class);
        }
        add_device_block(root, &cfg, &info);

        char *payload = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (payload) {
            esp_mqtt_client_publish(s_client, cfg_topic, payload, 0, 1, 1);
            free(payload);
        }
    }
    // Control entities: self-test button + beeper switch.
    {
        char cfg_topic[160], cmd[96], obj_id[64];

        snprintf(obj_id, sizeof(obj_id), "%s_self_test", s_devid);
        snprintf(cfg_topic, sizeof(cfg_topic), "%s/button/%s/config",
                 cfg.ha_prefix, obj_id);
        snprintf(cmd, sizeof(cmd), "upsmon/%s/cmd/self_test", s_devid);
        cJSON *btn = cJSON_CreateObject();
        cJSON_AddStringToObject(btn, "name", "Self Test");
        cJSON_AddStringToObject(btn, "uniq_id", obj_id);
        cJSON_AddStringToObject(btn, "cmd_t", cmd);
        cJSON_AddStringToObject(btn, "avty_t", avail);
        add_device_block(btn, &cfg, &info);
        char *p = cJSON_PrintUnformatted(btn);
        cJSON_Delete(btn);
        if (p) {
            esp_mqtt_client_publish(s_client, cfg_topic, p, 0, 1, 1);
            free(p);
        }

        snprintf(obj_id, sizeof(obj_id), "%s_beeper", s_devid);
        snprintf(cfg_topic, sizeof(cfg_topic), "%s/switch/%s/config",
                 cfg.ha_prefix, obj_id);
        snprintf(cmd, sizeof(cmd), "upsmon/%s/cmd/beeper", s_devid);
        char state[96];
        snprintf(state, sizeof(state), "upsmon/%s/state/beeper", s_devid);
        cJSON *sw = cJSON_CreateObject();
        cJSON_AddStringToObject(sw, "name", "Beeper");
        cJSON_AddStringToObject(sw, "uniq_id", obj_id);
        cJSON_AddStringToObject(sw, "cmd_t", cmd);
        cJSON_AddStringToObject(sw, "stat_t", state);
        cJSON_AddStringToObject(sw, "avty_t", avail);
        cJSON_AddStringToObject(sw, "pl_on", "1");
        cJSON_AddStringToObject(sw, "pl_off", "0");
        add_device_block(sw, &cfg, &info);
        p = cJSON_PrintUnformatted(sw);
        cJSON_Delete(sw);
        if (p) {
            esp_mqtt_client_publish(s_client, cfg_topic, p, 0, 1, 1);
            free(p);
        }
    }

    s_discovery_sent = true;
    ESP_LOGI(TAG, "HA discovery published (%d entities)", UPS_F_MAX + 2);
}

static void publish_beeper_state(void)
{
    int b = ups_hid_beeper_state();
    if (b < 0 || !s_connected) return;
    char topic[96];
    snprintf(topic, sizeof(topic), "upsmon/%s/state/beeper", s_devid);
    esp_mqtt_client_publish(s_client, topic, b ? "1" : "0", 0, 0, 1);
}

static void publish_all_states(void)
{
    ups_field_state_t st[UPS_F_MAX];
    ups_core_get_state(st);
    for (int f = 0; f < UPS_F_MAX; f++) {
        if (st[f].seen) publish_field(f, st[f].value, true);
    }
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED: {
        s_connected = true;
        char avail[64], cmd_sub[96];
        topic_avail(avail, sizeof(avail));
        esp_mqtt_client_publish(s_client, avail, "online", 0, 1, 1);
        snprintf(cmd_sub, sizeof(cmd_sub), "upsmon/%s/cmd/#", s_devid);
        esp_mqtt_client_subscribe(s_client, cmd_sub, 1);
        publish_discovery();
        publish_all_states();
        publish_beeper_state();
        ESP_LOGI(TAG, "connected to broker");
        break;
    }
    case MQTT_EVENT_DATA: {
        esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
        char topic[128] = {0}, payload[16] = {0};
        if (ev->topic_len < sizeof(topic)) {
            memcpy(topic, ev->topic, ev->topic_len);
        }
        if (ev->data_len < sizeof(payload)) {
            memcpy(payload, ev->data, ev->data_len);
        }
        if (strstr(topic, "/cmd/self_test")) {
            ESP_LOGI(TAG, "HA requested self-test");
            ups_hid_self_test(false);
        } else if (strstr(topic, "/cmd/beeper")) {
            bool on = payload[0] == '1' ||
                      strcasecmp(payload, "on") == 0;
            ESP_LOGI(TAG, "HA requested beeper %s", on ? "on" : "off");
            if (ups_hid_set_beeper(on) == ESP_OK) publish_beeper_state();
        }
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        break;
    case MQTT_EVENT_ERROR:
        break;
    default:
        break;
    }
}

// Detect UPS attach/detach to refresh discovery metadata (mf/mdl fields).
static void attach_watch_task(void *arg)
{
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        ups_info_t info;
        ups_core_get_info(&info);
        if (info.attached != s_ups_was_attached) {
            s_ups_was_attached = info.attached;
            if (s_connected) publish_discovery();
        }
    }
}

static esp_err_t client_start(void)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    if (cfg.mqtt_uri[0] == '\0') {
        ESP_LOGI(TAG, "no broker configured, MQTT idle");
        return ESP_OK;
    }
    strlcpy(s_devid, cfg.hostname, sizeof(s_devid));

    char avail[64];
    topic_avail(avail, sizeof(avail));

    esp_mqtt_client_config_t mc = {
        .broker.address.uri = cfg.mqtt_uri,
        .credentials.username = cfg.mqtt_user[0] ? cfg.mqtt_user : NULL,
        .credentials.authentication.password = cfg.mqtt_pass[0] ? cfg.mqtt_pass : NULL,
        .credentials.client_id = s_devid,
        .session.last_will = {
            .topic = avail,
            .msg = "offline",
            .qos = 1,
            .retain = 1,
        },
        .session.keepalive = 30,
        .network.reconnect_timeout_ms = 5000,
    };
    s_client = esp_mqtt_client_init(&mc);
    if (!s_client) return ESP_FAIL;
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    return esp_mqtt_client_start(s_client);
}

esp_err_t net_mqtt_start(void)
{
    esp_err_t err = client_start();
    if (err != ESP_OK) return err;
    ups_core_subscribe(on_ups_change, NULL);
    xTaskCreate(attach_watch_task, "mqtt_attach", 4096, NULL, 5, NULL);
    return ESP_OK;
}

void net_mqtt_apply(void)
{
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        s_connected = false;
        s_discovery_sent = false;
    }
    client_start();
    ESP_LOGI(TAG, "MQTT settings re-applied");
}

bool net_mqtt_connected(void) { return s_connected; }
