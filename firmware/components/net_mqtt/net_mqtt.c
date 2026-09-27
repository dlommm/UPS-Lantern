#include "net_mqtt.h"

#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_crt_bundle.h"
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

// Publishing never happens on the caller's task: ups_core notifies from the
// USB/HID tasks, and a slow broker must not stall UPS polling. Changes are
// parked here and a dedicated task publishes them. Numeric sensors are
// rate-limited with a trailing edge, so the latest value always reaches HA.
static esp_mqtt_client_handle_t s_client; // guarded by s_client_lock
static SemaphoreHandle_t s_client_lock;
static TaskHandle_t s_pub_task;
static volatile bool s_connected;
static volatile bool s_need_sync;      // after (re)connect: discovery + all states
static volatile bool s_need_discovery; // UPS attach/detach changed metadata
static bool s_ups_was_attached;
static char s_devid[32];

static portMUX_TYPE s_pend_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_pending[UPS_F_MAX];
static float s_pending_val[UPS_F_MAX];
static int64_t s_last_pub_us[UPS_F_MAX];

#define CMD_SELF_TEST  (1u << 0)
#define CMD_BEEPER_ON  (1u << 1)
#define CMD_BEEPER_OFF (1u << 2)
static uint32_t s_cmds; // CMD_* bits, set by the MQTT task; atomics only

static void topic_state(char *buf, size_t cap, ups_field_t f)
{
    snprintf(buf, cap, "upsmon/%s/state/%s", s_devid, ups_field_name(f));
}

static void topic_avail(char *buf, size_t cap)
{
    snprintf(buf, cap, "upsmon/%s/availability", s_devid);
}

// Publisher task only (s_client_lock held).
static void publish_field(ups_field_t f, float v)
{
    char topic[96], payload[24];
    topic_state(topic, sizeof(topic), f);
    if (ups_field_is_flag(f)) {
        snprintf(payload, sizeof(payload), "%d", v != 0.0f ? 1 : 0);
    } else {
        snprintf(payload, sizeof(payload), "%.*f", s_meta[f].decimals, v);
    }
    esp_mqtt_client_publish(s_client, topic, payload, 0, 0, 1);
}

// ups_core change subscription: record only, never block.
static void on_ups_change(ups_field_t f, float v, int64_t ts_us, void *arg)
{
    portENTER_CRITICAL(&s_pend_mux);
    s_pending[f] = true;
    s_pending_val[f] = v;
    portEXIT_CRITICAL(&s_pend_mux);
    if (ups_field_is_flag(f) && s_pub_task) xTaskNotifyGive(s_pub_task);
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

    ESP_LOGI(TAG, "HA discovery published (%d entities)", UPS_F_MAX + 2);
}

static void publish_beeper_state(void)
{
    int b = ups_hid_beeper_state();
    if (b < 0) return;
    char topic[96];
    snprintf(topic, sizeof(topic), "upsmon/%s/state/beeper", s_devid);
    esp_mqtt_client_publish(s_client, topic, b ? "1" : "0", 0, 0, 1);
}

static void publish_all_states(void)
{
    ups_field_state_t st[UPS_F_MAX];
    ups_core_get_state(st);
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_pend_mux);
    memset(s_pending, 0, sizeof(s_pending)); // superseded by the snapshot
    portEXIT_CRITICAL(&s_pend_mux);
    for (int f = 0; f < UPS_F_MAX; f++) {
        if (st[f].seen) {
            publish_field(f, st[f].value);
            s_last_pub_us[f] = now;
        }
    }
}

// Publish parked changes: flags at once, numerics once their per-sensor
// interval has elapsed (the parked value is always the newest).
static void flush_pending(void)
{
    app_cfg_t cfg;
    app_cfg_get(&cfg);
    int64_t min_gap = (int64_t)cfg.mqtt_min_interval_ms * 1000;
    int64_t now = esp_timer_get_time();
    for (int f = 0; f < UPS_F_MAX; f++) {
        bool due = false;
        float v = 0;
        portENTER_CRITICAL(&s_pend_mux);
        if (s_pending[f] &&
            (ups_field_is_flag(f) || now - s_last_pub_us[f] >= min_gap)) {
            due = true;
            v = s_pending_val[f];
            s_pending[f] = false;
        }
        portEXIT_CRITICAL(&s_pend_mux);
        if (due) {
            publish_field(f, v);
            s_last_pub_us[f] = now;
        }
    }
}

// Runs on the esp-mqtt task. It must not take s_client_lock: net_mqtt_apply()
// holds that lock while esp_mqtt_client_stop() waits for this task.
static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED: {
        char avail[64], cmd_sub[96];
        topic_avail(avail, sizeof(avail));
        esp_mqtt_client_publish(ev->client, avail, "online", 0, 1, 1);
        snprintf(cmd_sub, sizeof(cmd_sub), "upsmon/%s/cmd/#", s_devid);
        esp_mqtt_client_subscribe(ev->client, cmd_sub, 1);
        s_connected = true;
        s_need_sync = true;
        if (s_pub_task) xTaskNotifyGive(s_pub_task);
        ESP_LOGI(TAG, "connected to broker");
        break;
    }
    case MQTT_EVENT_DATA: {
        char topic[128] = {0}, payload[16] = {0};
        if (ev->topic_len < (int)sizeof(topic)) memcpy(topic, ev->topic, ev->topic_len);
        if (ev->data_len < (int)sizeof(payload)) memcpy(payload, ev->data, ev->data_len);
        // USB control transfers block; hand commands to the publisher task.
        if (strstr(topic, "/cmd/self_test")) {
            ESP_LOGI(TAG, "HA requested self-test");
            __atomic_fetch_or(&s_cmds, CMD_SELF_TEST, __ATOMIC_SEQ_CST);
        } else if (strstr(topic, "/cmd/beeper")) {
            bool on = payload[0] == '1' || strcasecmp(payload, "on") == 0;
            ESP_LOGI(TAG, "HA requested beeper %s", on ? "on" : "off");
            __atomic_fetch_or(&s_cmds, on ? CMD_BEEPER_ON : CMD_BEEPER_OFF, __ATOMIC_SEQ_CST);
        }
        if (s_pub_task) xTaskNotifyGive(s_pub_task);
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        break;
    default:
        break;
    }
}

static void publisher_task(void *arg)
{
    int64_t last_attach_check = 0;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));

        uint32_t cmds = __atomic_exchange_n(&s_cmds, 0, __ATOMIC_SEQ_CST);
        if (cmds & CMD_SELF_TEST) ups_hid_self_test(false);
        bool beeper_changed = false;
        if (cmds & (CMD_BEEPER_ON | CMD_BEEPER_OFF))
            beeper_changed = ups_hid_set_beeper(cmds & CMD_BEEPER_ON) == ESP_OK;

        int64_t now = esp_timer_get_time();
        if (now - last_attach_check > 10000000) {
            last_attach_check = now;
            ups_info_t info;
            ups_core_get_info(&info);
            if (info.attached != s_ups_was_attached) {
                s_ups_was_attached = info.attached;
                s_need_discovery = true; // refresh mf/mdl metadata
            }
        }

        xSemaphoreTake(s_client_lock, portMAX_DELAY);
        if (s_client && s_connected) {
            if (s_need_sync) {
                s_need_sync = s_need_discovery = false;
                publish_discovery();
                publish_all_states();
                publish_beeper_state();
            } else if (s_need_discovery) {
                s_need_discovery = false;
                publish_discovery();
            }
            if (beeper_changed) publish_beeper_state();
            flush_pending();
        }
        xSemaphoreGive(s_client_lock);
    }
}

// Called with s_client_lock held.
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
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
    };
    s_client = esp_mqtt_client_init(&mc);
    if (!s_client) {
        ESP_LOGE(TAG, "invalid broker settings (uri '%s')", cfg.mqtt_uri);
        return ESP_FAIL;
    }
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_err_t err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    return err;
}

esp_err_t net_mqtt_init(void)
{
    s_client_lock = xSemaphoreCreateMutex();
    if (!s_client_lock) return ESP_ERR_NO_MEM;
    // Publishes write to the socket on this task — including the TLS record
    // encryption for mqtts:// — on top of discovery JSON and app_cfg_t copies.
    if (xTaskCreate(publisher_task, "mqtt_pub", 8192, NULL, 5, &s_pub_task) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ups_core_subscribe(on_ups_change, NULL);
}

esp_err_t net_mqtt_start(void)
{
    xSemaphoreTake(s_client_lock, portMAX_DELAY);
    esp_err_t err = s_client ? ESP_OK : client_start();
    xSemaphoreGive(s_client_lock);
    return err;
}

void net_mqtt_apply(void)
{
    xSemaphoreTake(s_client_lock, portMAX_DELAY);
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    s_connected = false;
    client_start();
    xSemaphoreGive(s_client_lock);
    ESP_LOGI(TAG, "MQTT settings re-applied");
}

bool net_mqtt_connected(void) { return s_connected; }
