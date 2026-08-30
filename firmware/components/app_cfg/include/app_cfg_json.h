#pragma once

// JSON merge layer over app_cfg — shared by the on-device web UI and the
// fleet server's config push. Unknown keys are ignored; absent keys keep
// their current values (so secrets can be omitted).

#include "app_cfg.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool wifi;  // wifi_ssid/wifi_pass changed → reconnect needed
    bool mqtt;  // broker settings changed → MQTT restart needed
    bool any;
} app_cfg_changes_t;

// Merge fields from root into the stored config and persist. Reports which
// subsystems need re-applying.
esp_err_t app_cfg_merge_json(const cJSON *root, app_cfg_changes_t *out);

#ifdef __cplusplus
}
#endif
