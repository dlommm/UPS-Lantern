idf_component_register(
    SRCS "app_cfg.c" "app_cfg_json.c"
    INCLUDE_DIRS "include"
    REQUIRES nvs_flash json
    PRIV_REQUIRES esp_netif
)
