#pragma once

#include "esp_err.h"
#include <stdint.h>

esp_err_t connect_wireless(void);
esp_err_t shutdown_wireless(void);

esp_err_t wireless_get_rssi(int32_t *rssi_dbm);