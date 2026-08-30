#pragma once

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

#ifdef __cplusplus
}
#endif
