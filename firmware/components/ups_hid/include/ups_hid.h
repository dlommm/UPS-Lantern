#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Start USB host + HID driver and begin monitoring any attached UPS.
// Parsed values flow into ups_core; attach/detach updates ups_core info.
esp_err_t ups_hid_start(void);

// Latest raw report descriptor as hex (for the web UI inspector).
// Returns bytes written into buf (0 when no UPS attached).
size_t ups_hid_descriptor_hex(char *buf, size_t cap);

// --- UPS control (HID Power Device writable features) ---

// Start a battery self-test (deep=false → quick test).
// ESP_ERR_NOT_FOUND when the UPS doesn't expose the Test usage.
esp_err_t ups_hid_self_test(bool deep);

// Enable or disable the audible alarm.
esp_err_t ups_hid_set_beeper(bool enable);

// Current beeper state: 1=enabled, 0=disabled, -1=unknown/unsupported.
int ups_hid_beeper_state(void);

#ifdef __cplusplus
}
#endif
