idf_component_register(
    SRCS "ups_core.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer
    PRIV_REQUIRES esp_hw_support nvs_flash spiffs app_cfg
)
