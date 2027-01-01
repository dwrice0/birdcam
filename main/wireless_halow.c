#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>

#include "wireless.h"
#include "birdcam_config.h"

#include "esp_log.h"
#include "esp_wifi.h"
#include "mmhalow.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define HALOW_CONNECT_TIMEOUT_MS 10000

static const char *TAG = "wireless_halow";

static SemaphoreHandle_t mm_sem = NULL;
static bool halow_initialized = false;

static void connect_status_callback(enum mmwlan_sta_state sta_state)
{
    switch (sta_state) {
    case MMWLAN_STA_DISABLED:
        ESP_LOGI(TAG, "WLAN STA disabled");
        break;

    case MMWLAN_STA_CONNECTING:
        ESP_LOGI(TAG, "WLAN STA connecting");
        break;

    case MMWLAN_STA_CONNECTED:
        ESP_LOGI(TAG, "WLAN STA connected");
        if (mm_sem != NULL) {
            xSemaphoreGive(mm_sem);
        }
        break;

    default:
        ESP_LOGW(TAG, "Unrecognized WLAN STA state: %d", (int)sta_state);
        break;
    }
}

esp_err_t wireless_halow_connect(void)
{
    esp_err_t err;

    if (halow_initialized || mm_sem != NULL) {
        ESP_LOGE(TAG, "HaLow backend is already initialized");
        return ESP_ERR_INVALID_STATE;
    }

    const size_t ssid_len = strlen(birdcam_config.wifi_ssid);
    const size_t passphrase_len = strlen(birdcam_config.wifi_psk);

    if (ssid_len == 0 || ssid_len > sizeof(((mmhalow_wifi_config_t *)0)->sta.ssid)) {
        ESP_LOGE(TAG, "Configured HaLow SSID length is invalid");
        return ESP_ERR_INVALID_SIZE;
    }

    if (passphrase_len > sizeof(((mmhalow_wifi_config_t *)0)->sta.passphrase)) {
        ESP_LOGE(TAG, "Configured HaLow passphrase length is invalid");
        return ESP_ERR_INVALID_SIZE;
    }

    mm_sem = xSemaphoreCreateBinary();
    if (mm_sem == NULL) {
        ESP_LOGE(TAG, "Failed to create HaLow connection semaphore");
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t initcfg = WIFI_INIT_CONFIG_DEFAULT();

    err = mmhalow_init(&initcfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HaLow initialization failed: %s", esp_err_to_name(err));
        return err;
    }
    halow_initialized = true;

    mmhalow_wifi_config_t cfg = {
        .sta = MMWLAN_STA_ARGS_INIT,
    };

    memcpy(cfg.sta.ssid, birdcam_config.wifi_ssid, ssid_len);
    cfg.sta.ssid_len = ssid_len;

    memcpy(cfg.sta.passphrase, birdcam_config.wifi_psk, passphrase_len);
    cfg.sta.passphrase_len = passphrase_len;

    cfg.sta.security_type = MMWLAN_SAE;

    err = mmhalow_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HaLow configuration failed: %s", esp_err_to_name(err));
        return err;
    }

    mmwlan_set_power_save_mode(MMWLAN_PS_DISABLED);
    ESP_LOGI(TAG, "HaLow PS disabled");

    ESP_LOGI(TAG, "Connecting to HaLow network");

    err = mmhalow_connect(connect_status_callback);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HaLow connection request failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    if (xSemaphoreTake(
            mm_sem,
            pdMS_TO_TICKS(HALOW_CONNECT_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "HaLow association timed out");
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "HaLow association completed");
    return ESP_OK;
}

esp_err_t wireless_halow_shutdown(void)
{
    esp_err_t result = ESP_OK;

    if (halow_initialized) {
        ESP_LOGI(TAG, "Disconnecting HaLow");

        esp_err_t err = mmhalow_disconnect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HaLow disconnect returned: %s",
                     esp_err_to_name(err));
            result = err;
        }

        err = mmhalow_deinit();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HaLow deinitialization failed: %s",
                     esp_err_to_name(err));
            if (result == ESP_OK) {
                result = err;
            }
        }

        halow_initialized = false;
    }

    if (mm_sem != NULL) {
        vSemaphoreDelete(mm_sem);
        mm_sem = NULL;
    }

    return result;
}

esp_err_t wireless_halow_get_rssi(int32_t *rssi_dbm)
{
    if (rssi_dbm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!halow_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    const int32_t rssi = mmwlan_get_rssi();
    if (rssi == INT32_MIN) {
        return ESP_FAIL;
    }

    *rssi_dbm = rssi;
    return ESP_OK;
}
