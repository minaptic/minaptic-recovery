idf_component_register(
    SRCS "minaptic_recovery.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_wifi esp_http_server app_update nvs_flash esp_netif esp_event driver
)
