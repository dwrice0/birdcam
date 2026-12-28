idf_component_register(SRCS "birdcam.c"
                       INCLUDE_DIRS "."
                       REQUIRES mqtt nvs_flash esp_wifi esp_event esp_netif esp_timer)
