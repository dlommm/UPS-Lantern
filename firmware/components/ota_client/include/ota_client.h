#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Start an OTA update from the given URL if `version` differs from the
// running firmware. Runs in its own task; reboots into the new image on
// success (rollback on boot failure is handled by the bootloader).
esp_err_t ota_client_maybe_update(const char *version, const char *url);

// True while an update is downloading/flashing.
bool ota_client_in_progress(void);

// Current state string for status APIs: "idle" | "updating" | "failed".
const char *ota_client_state(void);

#ifdef __cplusplus
}
#endif
