#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Start the on-device web UI + REST API (port 80).
esp_err_t webui_start(void);

#ifdef __cplusplus
}
#endif
