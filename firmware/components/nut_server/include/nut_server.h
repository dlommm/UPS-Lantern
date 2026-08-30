#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Read-only Network UPS Tools (upsd) protocol server on TCP 3493. NUT clients
// (Unraid, Proxmox, Synology, TrueNAS, upsmon) see this device as UPS "ups"
// and can drive graceful shutdowns from its status. Honors cfg.nut_enabled.
esp_err_t nut_server_start(void);

#ifdef __cplusplus
}
#endif
