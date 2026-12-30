#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "birdcam_config.h"
#include "wireless.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"

static const char *TAG = "wireless_wifi";

static esp_netif_t *wifi_sta_netif = NULL;
static bool wifi_initialized = false;
static bool wifi_started = false;

esp_err_t wireless_wifi_shutdown(void)
{
    esp_err_t result = ESP_OK;

    if (wifi_started) {
        esp_err_t err = esp_wifi_disconnect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_CONNECT) {
            ESP_LOGW(TAG, "Wi-Fi disconnect returned: %s", esp_err_to_name(err));
            result = err;
        }

        err = esp_wifi_stop();
        if (err != ESP_OK && result == ESP_OK) {
            ESP_LOGW(TAG, "Stopping Wi-Fi failed: %s", esp_err_to_name(err));
            result = err;
        }

        wifi_started = false;
    }

    if (wifi_initialized) {
        esp_err_t err = esp_wifi_deinit();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi deinitialization failed: %s", esp_err_to_name(err));
            if (result == ESP_OK) {
                result = err;
            }
        }
        wifi_initialized = false;
    }

    if (wifi_sta_netif != NULL) {
        esp_netif_destroy_default_wifi(wifi_sta_netif);
        wifi_sta_netif = NULL;
    }

    return result;
}

esp_err_t wireless_wifi_connect(void)
{
    esp_err_t err;

    if (wifi_initialized || wifi_started || wifi_sta_netif != NULL) {
        ESP_LOGE(TAG, "Wi-Fi backend is already initialized");
        return ESP_ERR_INVALID_STATE;
    }

    const size_t ssid_len = strnlen(birdcam_config.wifi_ssid, sizeof(birdcam_config.wifi_ssid));
    const size_t password_len = strnlen(birdcam_config.wifi_psk, sizeof(birdcam_config.wifi_psk));

    if (ssid_len == 0 || ssid_len > 32) {
        ESP_LOGE(TAG, "Invalid Wi-Fi SSID length: %u", (unsigned)ssid_len);
        return ESP_ERR_INVALID_ARG;
    }

    if (password_len > 64 || (password_len > 0 && password_len < 8)) {
        ESP_LOGE(TAG, "Invalid Wi-Fi password length: %u", (unsigned)password_len);
        return ESP_ERR_INVALID_ARG;
    }

    wifi_sta_netif = esp_netif_create_default_wifi_sta();
    if (wifi_sta_netif == NULL) {
        ESP_LOGE(TAG, "Failed to create default Wi-Fi station netif");
        return ESP_FAIL;
    }

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();

    err = esp_wifi_init(&init_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi initialization failed: %s", esp_err_to_name(err));
        goto fail;
    }
    wifi_initialized = true;

    wifi_config_t wifi_config = {0};

    memcpy(wifi_config.sta.ssid, birdcam_config.wifi_ssid, ssid_len);
    memcpy(wifi_config.sta.password, birdcam_config.wifi_psk, password_len);

    /*
     * An empty password selects an open network. Otherwise require at
     * least WPA2-PSK; ESP-IDF will negotiate a stronger compatible mode
     * when supported by both the AP and station.
     */
    wifi_config.sta.threshold.authmode = (password_len == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Setting station mode failed: %s", esp_err_to_name(err));
        goto fail;
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Applying station configuration failed: %s", esp_err_to_name(err));
        goto fail;
    }

    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Starting Wi-Fi failed: %s", esp_err_to_name(err));
        goto fail;
    }
    wifi_started = true;

    ESP_LOGI(TAG, "Connecting to 2.4 GHz Wi-Fi network: %s", birdcam_config.wifi_ssid);

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi connection request failed: %s", esp_err_to_name(err));
        goto fail;
    }

    return ESP_OK;

fail:
    {
        esp_err_t cleanup_err = wireless_wifi_shutdown();
        if (cleanup_err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi cleanup also failed: %s", esp_err_to_name(cleanup_err));
        }
    }

    return err;
}

esp_err_t wireless_wifi_get_rssi(int32_t *rssi_dbm)
{
    if (rssi_dbm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!wifi_started) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_ap_record_t ap_info = {0};
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap_info);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Reading Wi-Fi AP information failed: %s", esp_err_to_name(err));
        return err;
    }

    *rssi_dbm = (int32_t)ap_info.rssi;
    return ESP_OK;
}
