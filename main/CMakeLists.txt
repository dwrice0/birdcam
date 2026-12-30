idf_component_register(SRCS "birdcam.c" "ota_update.c" "birdcam_config.c" "wireless.c" "wireless_halow.c" "wireless_wifi.c"
                       INCLUDE_DIRS "."
                       REQUIRES mqtt nvs_flash esp_wifi esp_event esp_netif esp_timer app_update esp_http_client json mbedtls)
