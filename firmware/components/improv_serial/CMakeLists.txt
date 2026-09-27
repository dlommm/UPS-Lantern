idf_component_register(
    SRCS "improv_serial.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES app_cfg net_wifi driver esp_app_format esp_wifi json
)
