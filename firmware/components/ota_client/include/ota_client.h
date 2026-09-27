#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Start probation for a pending image; confirm only after sustained health.
esp_err_t ota_client_start_probation(void);
void ota_client_health_heartbeat(void);
void ota_client_usb_heartbeat(void);

// Start an OTA update from the given URL if `version` differs from the
// running firmware. Runs in its own task; reboots into the new image on
// success (rollback on boot failure is handled by the bootloader).
esp_err_t ota_client_maybe_update(const char *version, const char *url);

// Version the bootloader rolled back from ("" when none). Never reinstalled.
const char *ota_client_rejected_version(void);

// True while an update is downloading/flashing.
bool ota_client_in_progress(void);

// Current state string for status APIs: "idle" | "probation" | "valid" |
// "updating" | "failed".
const char *ota_client_state(void);

#ifdef __cplusplus
}
#endif
