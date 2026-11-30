idf_component_register(
    SRCS "main.c"
    PRIV_REQUIRES esp_wifi esp_netif esp_event esp_http_server nvs_flash
)
