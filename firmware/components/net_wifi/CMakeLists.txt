idf_component_register(
    SRCS "net_wifi.c" "dns_hijack.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_wifi esp_netif esp_event
    PRIV_REQUIRES app_cfg lwip esp_timer nvs_flash
)
