#include "wireless.h"

#include <stdbool.h>
#include "sdkconfig.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define IP_CONNECT_TIMEOUT_MS 15000

/*
 * These checks deliberately use the existing project Kconfig symbols.
 * Exactly one transport must be selected for a firmware build.
 */
#if defined(CONFIG_WIFI_BAND_80211AH) && CONFIG_WIFI_BAND_80211AH && \
    defined(CONFIG_WIFI_BAND_80211N) && CONFIG_WIFI_BAND_80211N
#error "Select only one wireless band"
#elif defined(CONFIG_WIFI_BAND_80211AH) && CONFIG_WIFI_BAND_80211AH
#define WIRELESS_USE_HALOW 1
#elif defined(CONFIG_WIFI_BAND_80211N) && CONFIG_WIFI_BAND_80211N
#define WIRELESS_USE_WIFI 1
#else
#error "Select CONFIG_WIFI_BAND_80211AH or CONFIG_WIFI_BAND_80211N"
#endif

#if defined(WIRELESS_USE_HALOW)
esp_err_t wireless_halow_connect(void);
esp_err_t wireless_halow_shutdown(void);
esp_err_t wireless_halow_get_rssi(int32_t *rssi_dbm);
#endif

#if defined(WIRELESS_USE_WIFI)
esp_err_t wireless_wifi_connect(void);
esp_err_t wireless_wifi_shutdown(void);
esp_err_t wireless_wifi_get_rssi(int32_t *rssi_dbm);
#endif

static const char *TAG = "wireless";

static SemaphoreHandle_t ip_ready_sem = NULL;
static bool event_loop_created = false;
static bool ip_handler_registered = false;

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base != IP_EVENT || event_id != IP_EVENT_STA_GOT_IP) {
        return;
    }

    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;

    ESP_LOGI(TAG, "Got IP address: " IPSTR, IP2STR(&event->ip_info.ip));

    if (ip_ready_sem != NULL) {
        xSemaphoreGive(ip_ready_sem);
    }
}

esp_err_t connect_wireless(void)
{
    esp_err_t err;

    if (ip_ready_sem != NULL || ip_handler_registered) {
        ESP_LOGE(TAG, "Wireless connection setup is already active");
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Initialize the shared ESP-NETIF layer. ESP_ERR_INVALID_STATE means
     * it was already initialized, which is acceptable.
     */
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "ESP-NETIF initialization failed: %s", esp_err_to_name(err));
        return err;
    }

    /*
     * Create the default event loop. If another component already created
     * it, use that loop but do not claim ownership of it.
     */
    err = esp_event_loop_create_default();
    if (err == ESP_OK) {
        event_loop_created = true;
    } else if (err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Default event-loop creation failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    ip_ready_sem = xSemaphoreCreateBinary();
    if (ip_ready_sem == NULL) {
        ESP_LOGE(TAG, "Failed to create DHCP/IP semaphore");
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    /*
     * Register before starting the radio connection so a fast DHCP
     * completion cannot be missed.
     */
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_handler, NULL);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP event registration failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    ip_handler_registered = true;

#if defined(WIRELESS_USE_HALOW)
    ESP_LOGI(TAG, "Starting HaLow connection");
    err = wireless_halow_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HaLow connection failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
#elif defined(WIRELESS_USE_WIFI)
    ESP_LOGI(TAG, "Starting Wi-Fi connection");
    err = wireless_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi connection failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
#endif

    ESP_LOGI(TAG, "Waiting for DHCP IP address");
    if (xSemaphoreTake(ip_ready_sem, pdMS_TO_TICKS(IP_CONNECT_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "DHCP/IP assignment timed out");
        err = ESP_ERR_TIMEOUT;
        goto cleanup;
    }

    ESP_LOGI(TAG, "Wireless connection and DHCP completed");
    return ESP_OK;

cleanup:
    /*
     * Preserve the original connection error. shutdown_wireless() may
     * report a separate cleanup error, which is logged but not substituted.
     */
    {
        esp_err_t cleanup_err = shutdown_wireless();
        if (cleanup_err != ESP_OK) {
            ESP_LOGW(TAG, "Wireless cleanup also failed: %s", esp_err_to_name(cleanup_err));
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
        esp_err_t err = esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_handler);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "IP event unregistration failed: %s", esp_err_to_name(err));
            result = err;
        }
        ip_handler_registered = false;
    }

#if defined(WIRELESS_USE_HALOW)
    {
        esp_err_t err = wireless_halow_shutdown();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HaLow shutdown failed: %s", esp_err_to_name(err));
            if (result == ESP_OK) {
                result = err;
            }
        }
    }
#endif

#if defined(WIRELESS_USE_WIFI)
    {
        esp_err_t err = wireless_wifi_shutdown();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi shutdown failed: %s", esp_err_to_name(err));
            if (result == ESP_OK) {
                result = err;
            }
        }
    }
#endif

    if (ip_ready_sem != NULL) {
        vSemaphoreDelete(ip_ready_sem);
        ip_ready_sem = NULL;
    }

    if (event_loop_created) {
        esp_err_t err = esp_event_loop_delete_default();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Default event-loop deletion failed: %s", esp_err_to_name(err));
            if (result == ESP_OK) {
                result = err;
            }
        }
        event_loop_created = false;
    }

    return result;
}

esp_err_t wireless_get_rssi(int32_t *rssi_dbm)
{
    if (rssi_dbm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

#if defined(WIRELESS_USE_HALOW)
    return wireless_halow_get_rssi(rssi_dbm);
#elif defined(WIRELESS_USE_WIFI)
    return wireless_wifi_get_rssi(rssi_dbm);
#endif
}
