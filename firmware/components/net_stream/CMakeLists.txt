idf_component_register(
    SRCS "net_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES ups_core
    PRIV_REQUIRES app_cfg net_wifi net_mqtt ota_client esp_http_client json esp_timer esp_app_format esp_wifi espcoredump esp_partition ups_hid app_log nvs_flash
)
