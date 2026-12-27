idf_component_register(
    SRCS "minaptic_pairing.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server json
    PRIV_REQUIRES nvs_flash esp_timer esp_hw_support
)
