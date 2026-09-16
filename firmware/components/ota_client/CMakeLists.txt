idf_component_register(
    SRCS "ota_client.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_https_ota
    PRIV_REQUIRES app_cfg esp_app_format app_update esp_http_client mbedtls esp_timer heap ups_core
)
