#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Improv WiFi (serial) provisioning on UART0 — the same port used for
// flashing. Lets ESP Web Tools set WiFi credentials from the browser right
// after install, making first-time setup plug-and-play.
// Spec: https://www.improv-wifi.com/serial/
esp_err_t improv_serial_start(void);

#ifdef __cplusplus
}
#endif
