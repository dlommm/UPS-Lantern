#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_wifi_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Bring up WiFi. With stored credentials: STA with auto-reconnect; if connecting
// keeps failing the provisioning AP is additionally enabled (APSTA) so the user
// can fix the credentials. Without credentials: provisioning AP + captive portal.
esp_err_t net_wifi_start(void);

// Apply (possibly new) credentials from app_cfg and (re)connect STA.
void net_wifi_apply_credentials(void);

bool net_wifi_is_connected(void);
bool net_wifi_ap_active(void);

// Current STA RSSI in dBm, or 0 when not connected.
int net_wifi_rssi(void);

// Current STA IPv4 as string ("0.0.0.0" when not connected). buf >= 16 bytes.
void net_wifi_ip_str(char *buf, size_t cap);

// Blocking scan. recs is caller-allocated, *count is in/out (capacity/found).
esp_err_t net_wifi_scan(wifi_ap_record_t *recs, uint16_t *count);

// Captive-portal DNS responder (answers every A query with the AP's address).
void dns_hijack_start(uint32_t resolve_ip_be); // network byte order
void dns_hijack_stop(void);

#ifdef __cplusplus
}
#endif
