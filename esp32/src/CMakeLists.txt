idf_component_register(
    SRCS "main.c" "bridge_task.cpp" "esp_spi_master.cpp" "a2dp_sink.cpp" "teensy_update.cpp"
         "web_synth.cpp" "web_synth_cmd.cpp"
    PRIV_REQUIRES esp_wifi esp_netif esp_event esp_http_server nvs_flash esp_partition
                  esp_driver_spi esp_driver_gpio esp_timer bt esp_ringbuf
    EMBED_TXTFILES "web/synth.html"
)
