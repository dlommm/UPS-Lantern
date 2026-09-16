idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES app_cfg app_log net_wifi net_mqtt net_stream nut_server improv_serial webui ups_core ups_hid esp_netif app_update ota_client
)
