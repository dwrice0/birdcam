
#pragma once

#include <stdint.h>
#include "esp_err.h"

typedef struct {
    char wifi_ssid[33];
    char wifi_psk[65];
    int32_t pir_gpio;
    char ntp_server[64];
    char mqtt_host[128];
    int32_t mqtt_port;
    char mqtt_user[64];
    char mqtt_pass[128];
} birdcam_config_t;

extern birdcam_config_t birdcam_config;

esp_err_t birdcam_config_init(void);
