idf_component_register(
    SRCS "nut_server.c"
    INCLUDE_DIRS "include"
    REQUIRES ups_core
    PRIV_REQUIRES app_cfg lwip esp_app_format
)
