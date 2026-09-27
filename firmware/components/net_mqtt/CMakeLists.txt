idf_component_register(
    SRCS "net_mqtt.c"
    INCLUDE_DIRS "include"
    REQUIRES mqtt
    PRIV_REQUIRES app_cfg ups_core ups_hid json esp_app_format esp_timer mbedtls
)
