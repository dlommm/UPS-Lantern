idf_component_register(
    SRCS "webui.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server
    PRIV_REQUIRES app_cfg app_log net_wifi net_mqtt net_stream ups_core ups_hid json esp_wifi esp_app_format esp_timer mbedtls
    EMBED_TXTFILES "assets/index.html"
)
