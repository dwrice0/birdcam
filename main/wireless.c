#include "wireless.h"

#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>

#include "sdkconfig.h"
#include "birdcam_config.h"

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define IP_CONNECT_TIMEOUT_MS 15000

#define WIRELESS_BAND_NONE   (-1)
#define WIRELESS_BAND_HALOW  0
#define WIRELESS_BAND_WIFI   1

esp_err_t wireless_halow_connect(void);
esp_err_t wireless_halow_shutdown(void);
esp_err_t wireless_halow_get_rssi(int32_t *rssi_dbm);

esp_err_t wireless_wifi_connect(void);
esp_err_t wireless_wifi_shutdown(void);
esp_err_t wireless_wifi_get_rssi(int32_t *rssi_dbm);

static const char *TAG = "wireless";

static SemaphoreHandle_t ip_ready_sem = NULL;
static bool event_loop_created = false;
static bool ip_handler_registered = false;

static int32_t active_band = WIRELESS_BAND_NONE;

static void ip_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data)
{
    (void)arg;

    if (event_base != IP_EVENT || event_id != IP_EVENT_STA_GOT_IP) {
        return;
    }

    const ip_event_got_ip_t *event =
        (const ip_event_got_ip_t *)event_data;

    ESP_LOGI(TAG, "Got IP address: " IPSTR,
             IP2STR(&event->ip_info.ip));

    if (ip_ready_sem != NULL) {
        xSemaphoreGive(ip_ready_sem);
    }
}

esp_err_t connect_wireless(void)
{
    esp_err_t err;

    if (ip_ready_sem != NULL || ip_handler_registered ||
        active_band != WIRELESS_BAND_NONE) {
        ESP_LOGE(TAG, "Wireless connection setup is already active");
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Select the transport using the configuration loaded from NVS.
     */
    active_band = birdcam_config.wifi_band;

    switch (active_band) {
    case WIRELESS_BAND_HALOW:
        ESP_LOGI(TAG, "Selected wireless band: HaLow");
        break;

    case WIRELESS_BAND_WIFI:
        ESP_LOGI(TAG, "Selected wireless band: 2.4 GHz Wi-Fi");
        break;

    default:
        ESP_LOGE(TAG, "Invalid wireless band configuration: %" PRId32,
                 active_band);
        active_band = WIRELESS_BAND_NONE;
        return ESP_ERR_INVALID_ARG;
    }

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "ESP-NETIF initialization failed: %s",
                 esp_err_to_name(err));
        goto cleanup;
    }

    err = esp_event_loop_create_default();

    if (err == ESP_OK) {
        event_loop_created = true;
    } else if (err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Default event-loop creation failed: %s",
                 esp_err_to_name(err));
        goto cleanup;
    }

    ip_ready_sem = xSemaphoreCreateBinary();

    if (ip_ready_sem == NULL) {
        ESP_LOGE(TAG, "Failed to create DHCP/IP semaphore");
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    err = esp_event_handler_register(
        IP_EVENT,
        IP_EVENT_STA_GOT_IP,
        ip_event_handler,
        NULL);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP event registration failed: %s",
                 esp_err_to_name(err));
        goto cleanup;
    }

    ip_handler_registered = true;

    /*
     * Start the selected wireless backend.
     */
    if (active_band == WIRELESS_BAND_HALOW) {
        ESP_LOGI(TAG, "Starting HaLow connection");
        err = wireless_halow_connect();
    } else {
        ESP_LOGI(TAG, "Starting Wi-Fi connection");
        err = wireless_wifi_connect();
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wireless backend connection failed: %s",
                 esp_err_to_name(err));
        goto cleanup;
    }

    ESP_LOGI(TAG, "Waiting for DHCP IP address");

    if (xSemaphoreTake(
            ip_ready_sem,
            pdMS_TO_TICKS(IP_CONNECT_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "DHCP/IP assignment timed out");
        err = ESP_ERR_TIMEOUT;
        goto cleanup;
    }

    ESP_LOGI(TAG, "Wireless connection and DHCP completed");
    return ESP_OK;

cleanup:
    {
        esp_err_t cleanup_err = shutdown_wireless();

        if (cleanup_err != ESP_OK) {
            ESP_LOGW(TAG, "Wireless cleanup also failed: %s",
                     esp_err_to_name(cleanup_err));
        }
    }

    return err;
}

esp_err_t shutdown_wireless(void)
{
    esp_err_t result = ESP_OK;

    /*
     * Stop delivery to our callback before releasing its semaphore.
     */
    if (ip_handler_registered) {
        esp_err_t err = esp_event_handler_unregister(
            IP_EVENT,
            IP_EVENT_STA_GOT_IP,
            ip_event_handler);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "IP event unregistration failed: %s",
                     esp_err_to_name(err));
            result = err;
        }

        ip_handler_registered = false;
    }

    /*
     * Shut down only the backend that was selected for this session.
     */
    if (active_band == WIRELESS_BAND_HALOW) {
        esp_err_t err = wireless_halow_shutdown();

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HaLow shutdown failed: %s",
                     esp_err_to_name(err));

            if (result == ESP_OK) {
                result = err;
            }
        }
    } else if (active_band == WIRELESS_BAND_WIFI) {
        esp_err_t err = wireless_wifi_shutdown();

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi shutdown failed: %s",
                     esp_err_to_name(err));

            if (result == ESP_OK) {
                result = err;
            }
        }
    }

    active_band = WIRELESS_BAND_NONE;

    if (ip_ready_sem != NULL) {
        vSemaphoreDelete(ip_ready_sem);
        ip_ready_sem = NULL;
    }

    if (event_loop_created) {
        esp_err_t err = esp_event_loop_delete_default();

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Default event-loop deletion failed: %s",
                     esp_err_to_name(err));

            if (result == ESP_OK) {
                result = err;
            }
        } else {
            event_loop_created = false;
        }
    }

    return result;
}

esp_err_t wireless_get_rssi(int32_t *rssi_dbm)
{
    if (rssi_dbm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (active_band == WIRELESS_BAND_HALOW) {
        return wireless_halow_get_rssi(rssi_dbm);
    }

    if (active_band == WIRELESS_BAND_WIFI) {
        return wireless_wifi_get_rssi(rssi_dbm);
    }

    return ESP_ERR_INVALID_STATE;
}