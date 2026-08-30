#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Start the uploader + check-in tasks. Idles quietly until a server URL is
// configured. Upload cadence follows app_cfg.upload_mode:
//   realtime — push change records as they appear (250 ms coalescing)
//   batched  — flush every batch_interval_s (or at 75% buffer)
//   auto     — realtime, degrade to batched after repeated failures
esp_err_t net_stream_start(void);

// Connection health, for the web UI.
typedef struct {
    bool configured;
    bool healthy;          // last upload succeeded
    uint32_t uploads_ok;
    uint32_t uploads_failed;
    uint32_t checkins_ok;
    uint32_t checkins_failed;
    int last_http_status;  // last check-in HTTP status (0 = transport error)
    int64_t last_ok_us;
} net_stream_stats_t;

void net_stream_get_stats(net_stream_stats_t *out);

#ifdef __cplusplus
}
#endif
