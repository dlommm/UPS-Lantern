#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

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
