idf_component_register(
    SRCS "ups_hid.c" "hid_rd_parse.c"
    INCLUDE_DIRS "include"
    REQUIRES ups_core
    PRIV_REQUIRES ota_client usb app_cfg esp_timer
)
