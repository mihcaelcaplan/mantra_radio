idf_component_register(
    SRCS "main.c" "bridge_task.cpp" "esp_spi_master.cpp"
    PRIV_REQUIRES esp_wifi esp_netif esp_event esp_http_server nvs_flash
                  esp_driver_spi esp_driver_gpio esp_timer
)
