#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Create the publisher task and change subscription. Call once at boot, before
// anything can call net_mqtt_start()/net_mqtt_apply().
esp_err_t net_mqtt_init(void);

// Start the MQTT client (no-op when no broker is configured). Publishes Home
// Assistant discovery on connect and streams state changes with per-sensor
// rate limiting. Critical status flags always publish immediately.
esp_err_t net_mqtt_start(void);

// Re-read broker settings from app_cfg and reconnect (after a config change).
void net_mqtt_apply(void);

bool net_mqtt_connected(void);

#ifdef __cplusplus
}
#endif
