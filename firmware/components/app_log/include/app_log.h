#pragma once

// In-memory log ring: everything ESP_LOG* prints also lands in a PSRAM ring
// buffer so logs can be read remotely (device web UI /api/v1/logs) without a
// serial cable — the tool we wished we had while debugging in the field.

#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Install the log hook. Call early in app_main.
esp_err_t app_log_init(void);

// Copy up to cap-1 bytes of the most recent log text into out (NUL-terminated).
// Returns bytes written.
size_t app_log_dump(char *out, size_t cap);

// Total bytes ever logged (for the UI to show truncation).
size_t app_log_total(void);

#ifdef __cplusplus
}
#endif
