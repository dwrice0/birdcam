

#include <string.h>
#include <stdbool.h>
#include <inttypes.h>

#include "sdkconfig.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"

#include "birdcam_config.h"

static const char *TAG = "birdcam_config";

#define CONFIG_NAMESPACE "birdcam_cfg"

birdcam_config_t birdcam_config;

static esp_err_t load_string(nvs_handle_t handle, const char *key, const char *default_value, char *destination, size_t destination_size, bool *changed)
{
    size_t required_size = destination_size;

    esp_err_t err = nvs_get_str(handle, key, destination, &required_size);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "Initializing missing NVS string: %s", key);
    } else if (err != ESP_OK) {
        return err;
    } else {
        /*
         * Existing NVS value found.
         * Compare it against the current Kconfig value.
         */
        if (strcmp(destination, default_value) == 0) {
            return ESP_OK;
        }

        ESP_LOGI(TAG, "Kconfig value changed for %s; updating NVS", key);
    }

    /*
     * Initialize missing values or replace values that differ
     * from the current Kconfig configuration.
     */
    if (strlen(default_value) + 1 > destination_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    strlcpy(destination, default_value, destination_size);

    err = nvs_set_str(handle, key, destination);

    if (err == ESP_OK) {
        *changed = true;
    }

    return err;
}

static esp_err_t load_i32(nvs_handle_t handle, const char *key, int32_t default_value, int32_t *destination, bool *changed)
{
    esp_err_t err = nvs_get_i32(handle, key, destination);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "Initializing missing NVS integer: %s", key);
    } else if (err != ESP_OK) {
        return err;
    } else {
        /*
         * Existing NVS value found.
         * Compare it against the current Kconfig value.
         */
        if (*destination == default_value) {
            return ESP_OK;
        }

        ESP_LOGI(TAG, "Kconfig value changed for %s; updating NVS", key);
    }

    *destination = default_value;

    err = nvs_set_i32(handle, key, default_value);

    if (err == ESP_OK) {
        *changed = true;
    }

    return err;
}

esp_err_t birdcam_config_init(void)
{
    nvs_handle_t handle;
    esp_err_t err;
    bool changed = false;

    ESP_LOGI(TAG, "Opening configuration namespace");

    err = nvs_open(CONFIG_NAMESPACE, NVS_READWRITE, &handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
        return err;
    }

#define LOAD_STRING(key, def, field) \
    do { \
        err = load_string(handle, key, def, birdcam_config.field, sizeof(birdcam_config.field), &changed); \
        if (err != ESP_OK) goto cleanup; \
    } while (0)

#define LOAD_I32(key, def, field) \
    do { \
        err = load_i32(handle, key, def, &birdcam_config.field, &changed); \
        if (err != ESP_OK) goto cleanup; \
    } while (0)

    LOAD_STRING("wifi_ssid", CONFIG_WIFI_SSID, wifi_ssid);
    LOAD_STRING("wifi_psk", CONFIG_WIFI_PSK, wifi_psk);
    LOAD_I32("pir_gpio", CONFIG_PIR_GPIO, pir_gpio);
    LOAD_STRING("ntp_server", CONFIG_NTP_SERVER, ntp_server);
    LOAD_STRING("mqtt_host", CONFIG_BROKER_HOSTNAME, mqtt_host);
    LOAD_I32("mqtt_port", CONFIG_BROKER_PORT, mqtt_port);
    LOAD_STRING("mqtt_user", CONFIG_BROKER_USERNAME, mqtt_user);
    LOAD_STRING("mqtt_pass", CONFIG_BROKER_PASSWORD, mqtt_pass);

#undef LOAD_STRING
#undef LOAD_I32

    /*
     * Commit all missing or updated configuration values together.
     */
    if (changed) {
        err = nvs_commit(handle);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "NVS commit failed: %s", esp_err_to_name(err));
            goto cleanup;
        }

        ESP_LOGI(TAG, "Configuration synchronized with current Kconfig values");
    }

    ESP_LOGI(TAG, "Configuration loaded successfully");
    ESP_LOGI(TAG, "PIR GPIO: %" PRId32, birdcam_config.pir_gpio);

cleanup:
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Configuration initialization failed: %s", esp_err_to_name(err));
    }

    return err;
}
