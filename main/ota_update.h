#pragma once

#include <stdbool.h>
#include "esp_err.h"

/*
 * Checks the latest public GitHub release and installs it into the inactive
 * OTA slot when a newer, valid firmware image is available.
 *
 * Returns ESP_OK whether an update was installed or no update was needed.
 * *update_installed is true only after the new boot partition was selected.
 * On true, the caller must shut down networking and restart immediately.
 */
esp_err_t ota_check_and_update(bool *update_installed);
