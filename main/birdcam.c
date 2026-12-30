#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <limits.h>
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "sdkconfig.h"
#include "mmhalow.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <string.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_camera.h"
#include "mqtt_client.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "esp_timer.h"
#include "esp_event.h"
#include <time.h>
#include <sys/time.h>
#include "esp_netif_sntp.h"
#include "esp_attr.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "ota_update.h"
#include "birdcam_config.h"

#define WIFI_CONNECT_TIMEOUT_MS 10000
#define PIR_ACTIVE_LEVEL 0
#define MQTT_TIMEOUT_MS 15000
// XIAO ESP32-S3 Sense Camera Pinout
#define CAM_PIN_PWDN    -1
#define CAM_PIN_RESET   -1
#define CAM_PIN_XCLK    10
#define CAM_PIN_SIOD    40
#define CAM_PIN_SIOC    39
#define CAM_PIN_D7      48
#define CAM_PIN_D6      11
#define CAM_PIN_D5      12
#define CAM_PIN_D4      14
#define CAM_PIN_D3      16
#define CAM_PIN_D2      18
#define CAM_PIN_D1      17
#define CAM_PIN_D0      15
#define CAM_PIN_VSYNC   38
#define CAM_PIN_HREF    47
#define CAM_PIN_PCLK    13
#define BURST_COUNT  3
#define MQTT_PUBLISH_TIMEOUT_MS 15000
#define BURST_QUEUE_LENGTH 5
#define CAPTURE_DONE_BIT BIT0

typedef struct {
    uint8_t *data;
    size_t length;
    uint16_t width;
    uint16_t height;
    int64_t capture_time_ms;
} bird_image_t;

typedef struct {
    uint32_t session_id;
    uint32_t burst_number;
    bird_image_t images[BURST_COUNT];
} bird_burst_t;

RTC_DATA_ATTR static int64_t boot_timestamp_s = 0;
static EventGroupHandle_t capture_event_group = NULL;
static QueueHandle_t burst_queue = NULL;
static QueueHandle_t mqtt_pub_ack_queue = NULL;
static const char *TAG = "birdcam";
static SemaphoreHandle_t mm_sem = NULL;
static SemaphoreHandle_t mqtt_connected_sem = NULL;
static SemaphoreHandle_t ip_ready_sem = NULL;
bool event_loop_created = false;
bool ip_handler_registered = false;
bool halow_initialized = false;
static esp_mqtt_client_handle_t mqtt_client = NULL;

static uint64_t get_uptime_seconds(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);

    if (boot_timestamp_s == 0 ||
        tv.tv_sec < boot_timestamp_s) {
        return 0;
    }

    return (uint64_t)(tv.tv_sec - boot_timestamp_s);
}

static void initialize_uptime(void)
{
    esp_sleep_wakeup_cause_t wake_cause =
        esp_sleep_get_wakeup_cause();

    if (wake_cause != ESP_SLEEP_WAKEUP_TIMER &&
        wake_cause != ESP_SLEEP_WAKEUP_EXT1) {

        struct timeval tv;
        gettimeofday(&tv, NULL);

        boot_timestamp_s = tv.tv_sec;

        ESP_LOGI(TAG, "New uptime epoch initialized");
    }
}

static uint64_t time_until_next_hour_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);

    const int64_t hour_us = 3600LL * 1000000LL;

    int64_t current_us =
        ((int64_t)tv.tv_sec * 1000000LL) + tv.tv_usec;

    int64_t next_hour_us =
        ((current_us / hour_us) + 1) * hour_us;

    return (uint64_t)(next_hour_us - current_us);
}

static bool sync_clock_with_ntp(void)
{
    ESP_LOGI(TAG, "Starting NTP synchronization");

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(birdcam_config.ntp_server);

    esp_err_t err = esp_netif_sntp_init(&config);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SNTP initialization failed: %s",
                 esp_err_to_name(err));
        return false;
    }

    err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000));

    esp_netif_sntp_deinit();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NTP synchronization timed out or failed");
        return false;
    }

    struct timeval tv;
    gettimeofday(&tv, NULL);

    ESP_LOGI(TAG, "NTP synchronized: %lld.%06ld", (long long)tv.tv_sec, (long)tv.tv_usec);

    return true;
}

static esp_err_t mqtt_publish_wait(const char *topic, const void *data, size_t length)
{
    if (length > INT_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }

    int msg_id = esp_mqtt_client_publish(
        mqtt_client,
        topic,
        data,
        (int)length,
        1,      // QoS 1
        0       // Not retained
    );

    if (msg_id < 0) {
        ESP_LOGE(TAG, "MQTT publish failed: %s", topic);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Published %s (message ID %d)", topic, msg_id);

    int ack_id;
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(MQTT_PUBLISH_TIMEOUT_MS);

    while (1) {
        TickType_t elapsed = xTaskGetTickCount() - start;

        if (elapsed >= timeout) {
            ESP_LOGE(TAG, "MQTT acknowledgment timeout: %s", topic);
            return ESP_ERR_TIMEOUT;
        }

        if (xQueueReceive(
                mqtt_pub_ack_queue,
                &ack_id,
                timeout - elapsed) != pdTRUE) {

            ESP_LOGE(TAG, "MQTT acknowledgment timeout: %s", topic);
            return ESP_ERR_TIMEOUT;
        }

        if (ack_id == msg_id) {
            ESP_LOGI(TAG, "Broker acknowledged: %s", topic);
            return ESP_OK;
        }
    }
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == IP_EVENT &&
        event_id == IP_EVENT_STA_GOT_IP) {

        ip_event_got_ip_t *event =
            (ip_event_got_ip_t *)event_data;

        ESP_LOGI(TAG, "Got IP address: " IPSTR,
                 IP2STR(&event->ip_info.ip));

        xSemaphoreGive(ip_ready_sem);
    }
}

static void log_error_if_nonzero(const char *message, int error_code)
{
    if (error_code != 0) {
        ESP_LOGE(TAG, "Last error %s: 0x%x", message, error_code);
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGD(TAG, "Event dispatched from event loop base=%s, event_id=%" PRIi32 "", base, event_id);
    esp_mqtt_event_handle_t event = event_data;
//    esp_mqtt_client_handle_t client = event->client;
//    int msg_id;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
    {
        ESP_LOGI(TAG, "MQTT connected");
        xSemaphoreGive(mqtt_connected_sem);
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
    {
        ESP_LOGI(TAG, "MQTT disconnected");
        break;
    }
    case MQTT_EVENT_SUBSCRIBED:
    {
        ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    }
    case MQTT_EVENT_UNSUBSCRIBED:
    {
        ESP_LOGI(TAG, "MQTT_EVENT_UNSUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    }
    case MQTT_EVENT_PUBLISHED:
    {
        int msg_id = event->msg_id;

        ESP_LOGI(TAG, "MQTT publish acknowledged: %d", msg_id);

        if (mqtt_pub_ack_queue != NULL) {
            xQueueSend(mqtt_pub_ack_queue, &msg_id, 0);
        }

        break;
    }
    case MQTT_EVENT_DATA:
    {
        ESP_LOGI(TAG, "MQTT_EVENT_DATA");
        printf("TOPIC=%.*s\r\n", event->topic_len, event->topic);
        printf("DATA=%.*s\r\n", event->data_len, event->data);
        break;
    }
    case MQTT_EVENT_ERROR:
    {
        ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            log_error_if_nonzero("reported from esp-tls", event->error_handle->esp_tls_last_esp_err);
            log_error_if_nonzero("reported from tls stack", event->error_handle->esp_tls_stack_err);
            log_error_if_nonzero("captured as transport's socket errno",  event->error_handle->esp_transport_sock_errno);
            ESP_LOGI(TAG, "Last errno string (%s)", strerror(event->error_handle->esp_transport_sock_errno));

        }
        break;
    }
    default:
    {
        ESP_LOGI(TAG, "Other event id:%d", event->event_id);
        break;
    }
    }
}

static esp_err_t mqtt_app_start(void)
{
    mqtt_connected_sem = xSemaphoreCreateBinary();

    if (!mqtt_connected_sem) {
        return ESP_ERR_NO_MEM;
    }

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.hostname = birdcam_config.mqtt_host,
        .broker.address.transport = MQTT_TRANSPORT_OVER_TCP,
        .broker.address.port = birdcam_config.mqtt_port,
        .credentials.authentication.password = birdcam_config.mqtt_pass,
        .credentials.username = birdcam_config.mqtt_user,
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);

    if (!mqtt_client) {
        return ESP_FAIL;
    }

    ESP_ERROR_CHECK(
        esp_mqtt_client_register_event(
            mqtt_client,
            ESP_EVENT_ANY_ID,
            mqtt_event_handler,
            NULL
        )
    );

    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt_client));

    if (xSemaphoreTake(
            mqtt_connected_sem,
            pdMS_TO_TICKS(MQTT_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "MQTT connection timed out");
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}


static esp_err_t publish_heartbeat(const char *event_name, bool time_synced)
{
    if (event_name == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /*
     * Collect system information.
     */
    struct timeval tv;
    gettimeofday(&tv, NULL);

    int64_t timestamp_ms =
        ((int64_t)tv.tv_sec * 1000) + (tv.tv_usec / 1000);

    uint32_t free_heap =
        (uint32_t)esp_get_free_heap_size();

    uint32_t free_psram =
        (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    uint32_t awake_seconds =
        (uint32_t)(esp_timer_get_time() / 1000000ULL);

    uint64_t uptime_seconds = get_uptime_seconds();

    /*
     * Read HaLow signal strength.
     */
    char rssi_string[16];

    int32_t rssi_dbm = mmwlan_get_rssi();

    if (rssi_dbm != INT32_MIN) {
        ESP_LOGI(TAG, "HaLow AP RSSI: %" PRId32 " dBm", rssi_dbm);
        snprintf(rssi_string, sizeof(rssi_string),
                 "%" PRId32, rssi_dbm);
    } else {
        ESP_LOGW(TAG, "Failed to read HaLow AP RSSI");
        snprintf(rssi_string, sizeof(rssi_string), "N/A");
    }

    const esp_app_desc_t *app_desc = esp_app_get_description();

    /*
     * Construct heartbeat JSON.
     */
    char payload[320];

    int payload_len = snprintf(
        payload,
        sizeof(payload),
        "{"
            "\"event\":\"%s\","
            "\"firmware_version\":\"%s\","
            "\"timestamp_ms\":%" PRId64 ","
            "\"uptime_seconds\":%" PRIu64 ","
            "\"time_synced\":%s,"
            "\"awake_seconds\":%" PRIu32 ","
            "\"free_heap\":%" PRIu32 ","
            "\"free_psram\":%" PRIu32 ","
            "\"rssi_dbm\":%s"
        "}",
        event_name,
        app_desc->version,
        timestamp_ms,
        uptime_seconds,
        time_synced ? "true" : "false",
        awake_seconds,
        free_heap,
        free_psram,
        rssi_string
    );

    if (payload_len < 0 || payload_len >= sizeof(payload)) {
        ESP_LOGE(TAG, "Heartbeat payload formatting failed");
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "Publishing heartbeat event: %s", event_name);

    /*
     * Publish and wait for broker acknowledgment.
     */
    esp_err_t err = mqtt_publish_wait(
        "birdcam/status/heartbeat",
        payload,
        (size_t)payload_len
    );

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Heartbeat '%s' successfully delivered",
                 event_name);
    } else {
        ESP_LOGE(TAG, "Heartbeat '%s' publication failed: %s",
                 event_name, esp_err_to_name(err));
    }

    return err;
}

static esp_err_t init_xiao_camera(void)
{
    camera_config_t config = {
        .pin_pwdn     = CAM_PIN_PWDN,
        .pin_reset    = CAM_PIN_RESET,
        .pin_xclk     = CAM_PIN_XCLK,
        .pin_sccb_sda = CAM_PIN_SIOD,
        .pin_sccb_scl = CAM_PIN_SIOC,

        .pin_d7       = CAM_PIN_D7,
        .pin_d6       = CAM_PIN_D6,
        .pin_d5       = CAM_PIN_D5,
        .pin_d4       = CAM_PIN_D4,
        .pin_d3       = CAM_PIN_D3,
        .pin_d2       = CAM_PIN_D2,
        .pin_d1       = CAM_PIN_D1,
        .pin_d0       = CAM_PIN_D0,
        .pin_vsync    = CAM_PIN_VSYNC,
        .pin_href     = CAM_PIN_HREF,
        .pin_pclk     = CAM_PIN_PCLK,

        .xclk_freq_hz = 20000000,
        .ledc_timer   = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,

        .pixel_format = PIXFORMAT_JPEG,
//        .frame_size   = FRAMESIZE_SVGA,   // 800x600 (fast over HaLow; try UXGA later)
        .frame_size   = FRAMESIZE_UXGA,   // 1600x1200
        .jpeg_quality = 12,               // 0-63 (lower = higher quality)
        .fb_count     = 2,                // 2 buffers in PSRAM prevents stale frames
        .fb_location  = CAMERA_FB_IN_PSRAM,
        .grab_mode    = CAMERA_GRAB_LATEST
    };

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera init failed with error 0x%x", err);
        return err;
    }

    sensor_t *s = esp_camera_sensor_get();
    ESP_LOGI(TAG, "Camera initialized! Sensor PID: 0x%02x", s->id.PID);
    return ESP_OK;
}

static void shutdown_mqtt(void)
{
    if (mqtt_client) {
        esp_mqtt_client_stop(mqtt_client);
        esp_mqtt_client_destroy(mqtt_client);
        mqtt_client = NULL;
    }

    if (mqtt_connected_sem) {
        vSemaphoreDelete(mqtt_connected_sem);
        mqtt_connected_sem = NULL;
    }
}

static void shutdown_camera(void)
{
    esp_camera_deinit();
}

static void shutdown_halow(void)
{
    ESP_LOGI(TAG, "Disconnecting HaLow");

    esp_err_t err = mmhalow_disconnect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HaLow disconnect returned 0x%x", err);
    }

    err = mmhalow_deinit();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HaLow deinit failed: 0x%x", err);
    }
}

static void connect_status_callback(enum mmwlan_sta_state sta_state)
{
    switch (sta_state)
    {
        case MMWLAN_STA_DISABLED:
            ESP_LOGI(TAG, "WLAN STA disabled");
            break;

        case MMWLAN_STA_CONNECTING:
            ESP_LOGI(TAG, "WLAN STA connecting");
            break;

        case MMWLAN_STA_CONNECTED:
            ESP_LOGI(TAG, "WLAN STA connected");
            xSemaphoreGive(mm_sem);
            break;
    }
}

static void enter_deep_sleep(void)
{
    ESP_LOGI(TAG, "Preparing for deep sleep");

    gpio_num_t pir_gpio = (gpio_num_t)birdcam_config.pir_gpio;

    // Configure GPIO6 as an input with internal pull-up.
    ESP_ERROR_CHECK(gpio_reset_pin(pir_gpio));
    ESP_ERROR_CHECK(gpio_set_direction(pir_gpio, GPIO_MODE_INPUT));
    ESP_ERROR_CHECK(gpio_set_pull_mode(pir_gpio, GPIO_PULLUP_ONLY));

    // Wait for PIR to become inactive.
    // With the S8050D inverter:
    // LOW  = motion detected
    // HIGH = no motion
    while (gpio_get_level(pir_gpio) == 0) {
        ESP_LOGI(TAG, "Waiting for PIR to become inactive");
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    // Configure GPIO6 for RTC operation during deep sleep.
    ESP_ERROR_CHECK(rtc_gpio_init(pir_gpio));
    ESP_ERROR_CHECK(
        rtc_gpio_set_direction(pir_gpio, RTC_GPIO_MODE_INPUT_ONLY)
    );
    ESP_ERROR_CHECK(rtc_gpio_pullup_en(pir_gpio));
    ESP_ERROR_CHECK(rtc_gpio_pulldown_dis(pir_gpio));

    // Wake when GPIO6 goes LOW.
    ESP_ERROR_CHECK(
        esp_sleep_enable_ext1_wakeup(
            1ULL << pir_gpio,
            ESP_EXT1_WAKEUP_ANY_LOW
        )
    );

    ESP_LOGI(TAG, "PIR GPIO before sleep: %d",
             gpio_get_level(pir_gpio));

    // Also wake at the next hourly boundary
    uint64_t sleep_time_us = time_until_next_hour_us();
    uint64_t nextwake_s = sleep_time_us / 1000000ULL;
    if (nextwake_s < 120) {
        ESP_LOGI(TAG, "After NTP sync clock actually before top of the hour, waiting %llu seconds until top of the hour", nextwake_s);
        vTaskDelay((nextwake_s + 1) * 1000 / portTICK_PERIOD_MS);
        sleep_time_us = time_until_next_hour_us();
    }
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(sleep_time_us));
    ESP_LOGI(TAG, "Entering deep sleep; next hourly wake in %llu seconds", sleep_time_us / 1000000ULL);
    ESP_LOGI(TAG, "Entering deep sleep now");

    esp_deep_sleep_start();
}

static void camera_warmup(int frame_count)
{
    ESP_LOGI(TAG, "Warming up camera...");

    for (int i = 0; i < frame_count; i++) {
        camera_fb_t *fb = esp_camera_fb_get();

        if (fb != NULL) {
            esp_camera_fb_return(fb);
        }

        ESP_LOGI(TAG, "Warm-up frame %d/%d",
                 i + 1, frame_count);
    }

    ESP_LOGI(TAG, "Camera warm-up complete");
}

static void free_burst(bird_burst_t *burst)
{
    if (burst == NULL) {
        return;
    }

    for (int i = 0; i < BURST_COUNT; i++) {

        heap_caps_free(burst->images[i].data);

        memset(&burst->images[i], 0, sizeof(bird_image_t));
    }
}

static esp_err_t capture_burst(bird_burst_t *burst)
{
    if (burst == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // Initialize image storage.
    memset(burst->images, 0, sizeof(burst->images));

    for (int i = 0; i < BURST_COUNT; i++) {

        camera_fb_t *fb = esp_camera_fb_get();

        if (fb == NULL) {
            ESP_LOGE(TAG, "Capture %d failed", i + 1);
            free_burst(burst);
            return ESP_FAIL;
        }

        bird_image_t *image = &burst->images[i];

        image->data = heap_caps_malloc(
            fb->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

        if (image->data == NULL) {
            esp_camera_fb_return(fb);
            ESP_LOGE(TAG, "PSRAM allocation failed");
            free_burst(burst);
            return ESP_ERR_NO_MEM;
        }

        memcpy(image->data, fb->buf, fb->len);

        image->length = fb->len;
        image->width = fb->width;
        image->height = fb->height;

        struct timeval tv;
        gettimeofday(&tv, NULL);
        image->capture_time_ms = ((int64_t)tv.tv_sec * 1000) + (tv.tv_usec / 1000);

        ESP_LOGI(TAG, "Image %d captured: %u bytes",
                 i + 1, (unsigned)image->length);

        esp_camera_fb_return(fb);

        if (i < BURST_COUNT - 1) {
            vTaskDelay(pdMS_TO_TICKS(300));
        }
    }

    return ESP_OK;
}

static esp_err_t publish_burst(const bird_burst_t *burst)
{
    if (burst == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    char metadata[1024];
    char image_topic[96];

    size_t used = 0;

    ESP_LOGI(TAG,
             "Publishing session %" PRIu32 ", burst %" PRIu32,
             burst->session_id,
             burst->burst_number);

    // Build JSON manifest.
    int n = snprintf(
        metadata,
        sizeof(metadata),
        "{\"session_id\":%" PRIu32
        ",\"burst_number\":%" PRIu32
        ",\"image_count\":%d,\"images\":[",
        burst->session_id,
        burst->burst_number,
        BURST_COUNT
    );

    if (n < 0 || (size_t)n >= sizeof(metadata)) {
        return ESP_ERR_INVALID_SIZE;
    }

    used = (size_t)n;

    // Describe every image.
    for (int i = 0; i < BURST_COUNT; i++) {

        const bird_image_t *image = &burst->images[i];

        if (image->data == NULL || image->length == 0) {
            ESP_LOGE(TAG, "Image %d is invalid", i + 1);
            return ESP_ERR_INVALID_STATE;
        }

        snprintf(
            image_topic,
            sizeof(image_topic),
            "birdcam/session/%" PRIu32
            "/burst/%" PRIu32 "/image/%d",
            burst->session_id,
            burst->burst_number,
            i + 1
        );

        n = snprintf(
            metadata + used,
            sizeof(metadata) - used,
            "%s{\"index\":%d,\"topic\":\"%s\","
            "\"width\":%u,\"height\":%u,\"bytes\":%u,"
            "\"capture_time_ms\":%" PRId64 "}",
            i == 0 ? "" : ",",
            i + 1,
            image_topic,
            image->width,
            image->height,
            (unsigned)image->length,
            image->capture_time_ms
        );

        if (n < 0 || (size_t)n >= sizeof(metadata) - used) {
            ESP_LOGE(TAG, "Metadata buffer too small");
            return ESP_ERR_INVALID_SIZE;
        }

        used += (size_t)n;
    }

    // Finish JSON document.
    if (used + 3 > sizeof(metadata)) {
        return ESP_ERR_INVALID_SIZE;
    }

    metadata[used++] = ']';
    metadata[used++] = '}';
    metadata[used] = '\0';

    // Publish manifest first.
    snprintf(
        image_topic,
        sizeof(image_topic),
        "birdcam/session/%" PRIu32
        "/burst/%" PRIu32 "/metadata",
        burst->session_id,
        burst->burst_number
    );

    ESP_LOGI(TAG, "Publishing burst metadata");

    esp_err_t err = mqtt_publish_wait(
        image_topic,
        metadata,
        used
    );

    if (err != ESP_OK) {
        return err;
    }

    // Publish JPEG images sequentially.
    for (int i = 0; i < BURST_COUNT; i++) {

        const bird_image_t *image = &burst->images[i];

        snprintf(
            image_topic,
            sizeof(image_topic),
            "birdcam/session/%" PRIu32
            "/burst/%" PRIu32 "/image/%d",
            burst->session_id,
            burst->burst_number,
            i + 1
        );

        ESP_LOGI(TAG, "Publishing image %d/%d (%u bytes)",
                 i + 1,
                 BURST_COUNT,
                 (unsigned)image->length);

        err = mqtt_publish_wait(
            image_topic,
            image->data,
            image->length
        );

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed publishing image %d", i + 1);
            return err;
        }
    }

    ESP_LOGI(TAG,
             "Session %" PRIu32 ", burst %" PRIu32
             " published successfully",
             burst->session_id,
             burst->burst_number);

    return ESP_OK;
}

static esp_err_t get_next_session_id(uint32_t *session_id)
{
    nvs_handle_t nvs_handle;
    esp_err_t err;

    err = nvs_open("birdcam", NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        return err;
    }

    uint32_t previous_id = 0;

    err = nvs_get_u32(nvs_handle, "session_id", &previous_id);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        // First session.
        previous_id = 0;
    } else if (err != ESP_OK) {
        nvs_close(nvs_handle);
        return err;
    }

    // Unsigned arithmetic naturally wraps at UINT32_MAX.
    *session_id = previous_id + 1U;

    err = nvs_set_u32(nvs_handle, "session_id", *session_id);

    if (err == ESP_OK) {
        err = nvs_commit(nvs_handle);
    }

    nvs_close(nvs_handle);

    return err;
}

static void capture_task(void *arg)
{
    uint32_t session_id = *(uint32_t *)arg;
    uint32_t burst_number = 0;
    bool first_burst = true;

    ESP_LOGI(TAG, "Capture task started for session %" PRIu32,
             session_id);

    while (first_burst ||
           gpio_get_level(birdcam_config.pir_gpio) == PIR_ACTIVE_LEVEL) {

        first_burst = false;

        bird_burst_t burst = {0};

        burst.session_id = session_id;
        burst.burst_number = ++burst_number;

        ESP_LOGI(TAG, "Capturing burst %" PRIu32, burst_number);

        esp_err_t err = capture_burst(&burst);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Burst %" PRIu32 " capture failed: %s",
                     burst_number, esp_err_to_name(err));

            free_burst(&burst);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        if (xQueueSend(
                burst_queue,
                &burst,
                pdMS_TO_TICKS(100)) == pdTRUE) {

            ESP_LOGI(TAG, "Burst %" PRIu32 " queued",
                     burst_number);
            ESP_LOGI(TAG,
                    "Burst queue: %u/%u, free PSRAM: %u bytes",
                    (unsigned)uxQueueMessagesWaiting(burst_queue),
                    BURST_QUEUE_LENGTH,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        } else {
            ESP_LOGW(TAG, "Burst queue full; dropping burst %" PRIu32,
                     burst_number);

            free_burst(&burst);
        }
    }

    ESP_LOGI(TAG, "PIR inactive; capture task finished");

    xEventGroupSetBits(capture_event_group, CAPTURE_DONE_BIT);

    vTaskDelete(NULL);
}

static esp_err_t shutdown_wireless(void)
{
    /*
     * Unregister IP event handler.
     */
    if (ip_handler_registered) {
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &ip_event_handler);
    }

    /*
     * Release synchronization objects.
     */
    if (ip_ready_sem != NULL) {
        vSemaphoreDelete(ip_ready_sem);
        ip_ready_sem = NULL;
    }

    if (birdcam_config.wifi_band == BIRDCAM_WIFI_BAND_80211AH) {
        if (mm_sem != NULL) {
            vSemaphoreDelete(mm_sem);
            mm_sem = NULL;
        }

        /*
         * Shut down HaLow.
         */
        if (halow_initialized) {
            shutdown_halow();
        }
    } else if (birdcam_config.wifi_band == BIRDCAM_WIFI_BAND_80211N) {
        //TODO: Implement 802.11N connectivity
        ESP_LOGI(TAG, "802.11N");
    } else {
        //No other bands yet
        ESP_LOGE(TAG, "802.11 other band");
        return ESP_FAIL;
    }

    if (event_loop_created) {
        esp_event_loop_delete_default();
    }

    return ESP_OK;
}

static esp_err_t connect_wireless(void)
{
    esp_err_t err;

    /*
     * Initialize networking infrastructure.
     */
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Network interface initialization failed: %s",
                 esp_err_to_name(err));
        goto cleanup;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Event loop creation failed: %s",
                 esp_err_to_name(err));
        goto cleanup;
    }
    event_loop_created = true;

    /*
     * Create synchronization object for IP assignment.
     */
    ip_ready_sem = xSemaphoreCreateBinary();

    if (ip_ready_sem == NULL) {
        ESP_LOGE(TAG, "Failed to create IP assignment semaphore");
        goto cleanup;
    }

    /*
     * Register for DHCP completion before connecting.
     */
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &ip_event_handler, NULL);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP event registration failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    ip_handler_registered = true;

    if (birdcam_config.wifi_band == BIRDCAM_WIFI_BAND_80211AH) {
        /*
         * Create HaLow synchronization object.
         */
        mm_sem = xSemaphoreCreateBinary();

        if (mm_sem == NULL) {
            ESP_LOGE(TAG, "Failed to create HaLow semaphore");
            goto cleanup;
        }

        /*
         * Initialize and connect HaLow.
         */

        wifi_init_config_t initcfg = WIFI_INIT_CONFIG_DEFAULT();

        err = mmhalow_init(&initcfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HaLow initialization failed: %s", esp_err_to_name(err));
            goto cleanup;
        }
        halow_initialized = true;

        mmhalow_wifi_config_t cfg = {
            .sta = MMWLAN_STA_ARGS_INIT,
        };

        memcpy(cfg.sta.ssid, birdcam_config.wifi_ssid, strlen(birdcam_config.wifi_ssid));
        cfg.sta.ssid_len = strlen(birdcam_config.wifi_ssid);

        memcpy(cfg.sta.passphrase, birdcam_config.wifi_psk, strlen(birdcam_config.wifi_psk));
        cfg.sta.passphrase_len = strlen(birdcam_config.wifi_psk);

        cfg.sta.security_type = MMWLAN_SAE;

        err = mmhalow_set_config(WIFI_IF_STA, &cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HaLow configuration failed: %s", esp_err_to_name(err));
            goto cleanup;
        }

        ESP_LOGI(TAG, "Connecting to HaLow network");

        err = mmhalow_connect(connect_status_callback);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HaLow connection request failed: %s", esp_err_to_name(err));
            goto cleanup;
        }

        if (xSemaphoreTake(mm_sem, pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGE(TAG, "HaLow connection timed out");
            goto cleanup;
        }

        ESP_LOGI(TAG, "HaLow connected");
    } else if (birdcam_config.wifi_band == BIRDCAM_WIFI_BAND_80211N) {

        ESP_LOGE(TAG, "802.11n selected, but 2.4 GHz connection support has not been implemented");
        goto cleanup;
    } else {
        ESP_LOGE(TAG, "Invalid Wi-Fi band setting: %" PRId32, birdcam_config.wifi_band);
        goto cleanup;
    }

    /*
     * Wait for DHCP.
     */
    ESP_LOGI(TAG, "Waiting for DHCP IP address");

    if (xSemaphoreTake(ip_ready_sem, pdMS_TO_TICKS(15000)) != pdTRUE) {
        ESP_LOGE(TAG, "DHCP timed out");
        goto cleanup;
    }

    return ESP_OK;

cleanup:
    err = shutdown_wireless();
    return ESP_FAIL;
}

static void handle_hourly_wakeup(void)
{
    esp_err_t err;
    bool mqtt_start_attempted = false;

    ESP_LOGI(TAG, "Starting hourly check-in");

    err = connect_wireless();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wireless connection failed");
        goto cleanup;
    } else {
        ESP_LOGI(TAG, "Wireless connected.");
    }

    /*
     * Synchronize the clock.
     * If NTP fails, continue using the retained RTC time.
     */
    bool time_synced = sync_clock_with_ntp();

    if (time_synced) {
        ESP_LOGI(TAG, "Clock synchronized with NTP");

        /*
         * OTA is intentionally limited to hourly check-ins. Do not update
         * during motion-triggered capture sessions, and do not use HTTPS
         * until the system clock has been synchronized.
         */
        bool update_installed = false;
        esp_err_t ota_err = ota_check_and_update(&update_installed);

        if (ota_err != ESP_OK) {
            ESP_LOGW(TAG, "OTA check did not complete: %s",
                     esp_err_to_name(ota_err));
        }

        if (update_installed) {
            ESP_LOGW(TAG, "New firmware selected; shutting down HaLow and rebooting");
            shutdown_wireless();
            esp_restart();
            return;
        }
    } else {
        ESP_LOGW(TAG, "NTP synchronization failed; using existing clock");
    }

    /*
     * Create MQTT acknowledgment queue before starting MQTT.
     */
    mqtt_pub_ack_queue = xQueueCreate(8, sizeof(int));

    if (mqtt_pub_ack_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create MQTT acknowledgment queue");
        goto cleanup;
    }

    /*
     * Connect to MQTT.
     */
    mqtt_start_attempted = true;

    err = mqtt_app_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT connection failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    ESP_LOGI(TAG, "MQTT connected; publishing heartbeat");

    err = publish_heartbeat("hourly_checkin", time_synced);

cleanup:

    /*
     * Shut down MQTT before disconnecting HaLow.
     */
    if (mqtt_start_attempted) {
        shutdown_mqtt();
    }

    if (mqtt_pub_ack_queue != NULL) {
        vQueueDelete(mqtt_pub_ack_queue);
        mqtt_pub_ack_queue = NULL;
    }

    err = shutdown_wireless();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wireless shutdown");
    } else {
        ESP_LOGW(TAG, "Failure shutting down wireless");
    }

    ESP_LOGI(TAG, "Hourly check-in complete");
}

static void initial_boot_time_sync_and_sleep(void)
{
    esp_err_t err;
    bool sntp_initialized = false;
    bool mqtt_start_attempted = false;
    bool time_synced = false;

    ESP_LOGI(TAG, "Initial boot: connecting to HaLow for time sync");

    err = connect_wireless();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to connect to wireless");
        goto cleanup;
    } else {
        ESP_LOGI(TAG, "Wireless connected");
    }

    /*
     * Initialize and synchronize SNTP.
     */
    ESP_LOGI(TAG, "Starting NTP synchronization");

    esp_sntp_config_t sntp_config = ESP_NETIF_SNTP_DEFAULT_CONFIG(birdcam_config.ntp_server);

    err = esp_netif_sntp_init(&sntp_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SNTP initialization failed: %s", esp_err_to_name(err));
    } else {
        sntp_initialized = true;

        err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000));

        if (err == ESP_OK) {
            struct timeval tv;
            struct tm utc_time;
            char time_string[32];

            gettimeofday(&tv, NULL);
            gmtime_r(&tv.tv_sec, &utc_time);

            strftime(time_string, sizeof(time_string), "%Y-%m-%d %H:%M:%S", &utc_time);

            ESP_LOGI(TAG, "NTP synchronization successful");
            ESP_LOGI(TAG, "UTC time: %s.%03ld", time_string, (long)(tv.tv_usec / 1000));

            time_synced = true;
        } else {
            ESP_LOGW(TAG, "NTP synchronization failed: %s", esp_err_to_name(err));
        }
    }

    initialize_uptime();

    /*
    * Create MQTT acknowledgment queue.
    */
    mqtt_pub_ack_queue = xQueueCreate(8, sizeof(int));

    if (mqtt_pub_ack_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create MQTT acknowledgment queue");
        goto cleanup;
    }

    /*
    * Connect to MQTT.
    */
    mqtt_start_attempted = true;

    err = mqtt_app_start();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT connection failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    /*
    * Publish cold-boot heartbeat.
    */
    ESP_LOGI(TAG, "MQTT connected; publishing cold-boot heartbeat");

    err = publish_heartbeat("cold_boot", time_synced);

cleanup:

    if (sntp_initialized) {
        esp_netif_sntp_deinit();
    }

    if (mqtt_start_attempted) {
        shutdown_mqtt();
    }

    if (mqtt_pub_ack_queue != NULL) {
        vQueueDelete(mqtt_pub_ack_queue);
        mqtt_pub_ack_queue = NULL;
    }

    err = shutdown_wireless();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failure shutting down wireless");
    }

    ESP_LOGI(TAG, "Initial boot check-in complete.");

    ESP_LOGI(TAG, "Initial boot time synchronization complete.");

    enter_deep_sleep();
}

void app_main(void)
{
    esp_err_t err;
    bool camera_initialized = false;
    bool capture_task_started = false;
    bool mqtt_start_attempted = false;
    bool mqtt_ready = false;

    /*
     * Initialize NVS on every boot before doing application work. A pending
     * OTA image is confirmed only after this basic persistent-storage check.
     */
    ESP_ERROR_CHECK(nvs_flash_init());

    ESP_ERROR_CHECK(birdcam_config_init());

    const esp_partition_t *running_partition = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running_partition, &ota_state) == ESP_OK &&
        ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "New OTA image passed initial NVS startup; confirming image");
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
    }

    esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();

    ESP_LOGI(TAG, "Wake-up cause: %d", wake_cause);

    switch(wake_cause) {
        case ESP_SLEEP_WAKEUP_TIMER:
            ESP_LOGI(TAG, "Woken by hourly timer");
            if (esp_sleep_get_ext1_wakeup_status() & (1ULL << birdcam_config.pir_gpio)) {
                ESP_LOGI(TAG, "PIR also fired, proceeding with image capture");
                goto motion;
            }
            handle_hourly_wakeup();
            enter_deep_sleep();
            return;
        case ESP_SLEEP_WAKEUP_UNDEFINED:
            // Don't take a picture on initial power-up.
            ESP_LOGI(TAG, "Initial boot. Synchronizing clock.");
            initial_boot_time_sync_and_sleep();
            return;
        case ESP_SLEEP_WAKEUP_EXT1:
        default:
    }
    ESP_LOGI(TAG, "Motion wake-up detected!");
motion:

    uint32_t session_id;
    ESP_ERROR_CHECK(get_next_session_id(&session_id));

    ESP_LOGI(TAG, "Starting session: %" PRIu32, session_id);

    // Create the burst queue.
    burst_queue = xQueueCreate(
        BURST_QUEUE_LENGTH,
        sizeof(bird_burst_t));

    if (burst_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create burst queue");
        enter_deep_sleep();
        return;
    }

    // Create capture completion event group.
    capture_event_group = xEventGroupCreate();

    if (capture_event_group == NULL) {
        ESP_LOGE(TAG, "Failed to create capture event group");
        goto cleanup;
    }

    // Initialize camera.
    err = init_xiao_camera();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera initialization failed: %s",
                 esp_err_to_name(err));
        goto cleanup;
    }

    camera_initialized = true;

    // Restore GPIO6 from RTC mode to normal digital GPIO mode.
    ESP_ERROR_CHECK(rtc_gpio_deinit(birdcam_config.pir_gpio));
    ESP_ERROR_CHECK(gpio_reset_pin(birdcam_config.pir_gpio));
    ESP_ERROR_CHECK(gpio_set_direction(birdcam_config.pir_gpio, GPIO_MODE_INPUT));
    ESP_ERROR_CHECK(gpio_set_pull_mode(birdcam_config.pir_gpio, GPIO_PULLUP_ONLY));

    ESP_LOGI(TAG, "PIR GPIO level: %d", gpio_get_level(birdcam_config.pir_gpio));

    // Give the camera a moment to initialize.
    //vTaskDelay(pdMS_TO_TICKS(300));
    camera_warmup(9);

    // Start capturing immediately, independently of networking.
    if (xTaskCreate(capture_task, "capture_task", 4096, &session_id, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create capture task");
        goto cleanup;
    }

    capture_task_started = true;

    err = connect_wireless();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to connect to wireless");
        goto cleanup;
    } else {
        ESP_LOGI(TAG, "Wireless connected");
    }

    // Create MQTT acknowledgment queue before starting MQTT.
    mqtt_pub_ack_queue = xQueueCreate(8, sizeof(int));

    if (mqtt_pub_ack_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create MQTT acknowledgment queue");
        goto cleanup;
    }

    mqtt_start_attempted = true;
    err = mqtt_app_start();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT connection failed");
        goto cleanup;
    }

    mqtt_ready = true;

    // MQTT is ready. Drain the burst queue until capture is finished.
    ESP_LOGI(TAG, "Starting burst publishing");

    while (true) {

        bird_burst_t burst = {0};

        if (xQueueReceive(burst_queue, &burst, pdMS_TO_TICKS(250)) == pdTRUE) {
            err = publish_burst(&burst);

            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Session %" PRIu32", burst %" PRIu32" delivered to broker", burst.session_id, burst.burst_number);
            } else {
                ESP_LOGE(TAG,"Session %" PRIu32", burst %" PRIu32" publication failed: %s", burst.session_id, burst.burst_number, esp_err_to_name(err));
            }

            // Always release the JPEG buffers.
            free_burst(&burst);
        }

        // Exit only after capture has finished AND the queue is empty.
        EventBits_t bits = xEventGroupGetBits(capture_event_group);

        if ((bits & CAPTURE_DONE_BIT) &&
            uxQueueMessagesWaiting(burst_queue) == 0) {

            break;
        }
    }

    ESP_LOGI(TAG, "All queued bursts processed");

cleanup:

    // Do not deinitialize the camera while the capture task is running.
    if (capture_task_started) {
        ESP_LOGI(TAG, "Waiting for capture task to finish");

        xEventGroupWaitBits(capture_event_group, CAPTURE_DONE_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    }

    // Free any bursts remaining in the queue.
    if (burst_queue != NULL) {
        bird_burst_t burst;

        while (xQueueReceive(burst_queue, &burst, 0) == pdTRUE) {
            if (mqtt_ready) {
                ESP_LOGW(TAG, "Unexpected queued burst during cleanup");
            }
            free_burst(&burst);
        }
    }

    // Camera can now be safely shut down.
    if (camera_initialized) {
        shutdown_camera();
    }

    // Stop MQTT before disconnecting HaLow.
    if (mqtt_start_attempted) {
        shutdown_mqtt();
    }

    if (mqtt_pub_ack_queue != NULL) {
        vQueueDelete(mqtt_pub_ack_queue);
        mqtt_pub_ack_queue = NULL;
    }

    err = shutdown_wireless();

    if (burst_queue != NULL) {
        vQueueDelete(burst_queue);
        burst_queue = NULL;
    }

    if (capture_event_group != NULL) {
        vEventGroupDelete(capture_event_group);
        capture_event_group = NULL;
    }

    ESP_LOGI(TAG, "All peripherals shut down");

    enter_deep_sleep();
}