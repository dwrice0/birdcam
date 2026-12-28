#include "ota_update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <strings.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "cJSON.h"
#include "mbedtls/sha256.h"

#define TAG "birdcam_ota"

#define MANIFEST_URL \
    "https://github.com/dwrice0/birdcam/releases/latest/download/manifest.json"
#define ALLOWED_FIRMWARE_PREFIX \
    "https://github.com/dwrice0/birdcam/releases/download/"
#define MANIFEST_MAX_BYTES 4096
#define HTTP_TIMEOUT_MS 20000
#define DOWNLOAD_BUFFER_SIZE 4096
#define SHA256_HEX_LENGTH 64

typedef struct {
    char version[32];
    char firmware_url[512];
    char sha256[SHA256_HEX_LENGTH + 1];
    size_t firmware_size;
} ota_manifest_t;

static bool is_hex_sha256(const char *value)
{
    if (value == NULL || strlen(value) != SHA256_HEX_LENGTH) {
        return false;
    }

    for (size_t i = 0; i < SHA256_HEX_LENGTH; i++) {
        if (!isxdigit((unsigned char)value[i])) {
            return false;
        }
    }
    return true;
}

/* Accept the simple MAJOR.MINOR.PATCH form used by release tags. */
static bool parse_semver(const char *version, unsigned long parts[3])
{
    if (version == NULL) {
        return false;
    }

    const char *p = version;
    for (int i = 0; i < 3; i++) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }

        char *end = NULL;
        parts[i] = strtoul(p, &end, 10);
        if (end == p || (i < 2 && *end != '.') ||
            (i == 2 && *end != '\0')) {
            return false;
        }
        p = (i < 2) ? end + 1 : end;
    }
    return true;
}

static int compare_versions(const char *candidate, const char *running)
{
    unsigned long a[3], b[3];

    /* An unparseable local version (for example an older git hash) is
       considered older than a valid release version. */
    if (!parse_semver(candidate, a)) {
        return 0;
    }
    if (!parse_semver(running, b)) {
        return 1;
    }

    for (int i = 0; i < 3; i++) {
        if (a[i] > b[i]) return 1;
        if (a[i] < b[i]) return -1;
    }
    return 0;
}

typedef struct {
    char *data;
    size_t capacity;
    size_t length;
    esp_err_t error;
} manifest_stream_t;

static esp_err_t manifest_http_event(esp_http_client_event_t *event)
{
    manifest_stream_t *stream = (manifest_stream_t *)event->user_data;

    if (event->event_id == HTTP_EVENT_ON_DATA) {
        if (event->data_len < 0 ||
            (size_t)event->data_len > stream->capacity - stream->length - 1) {
            stream->error = ESP_ERR_INVALID_SIZE;
            return ESP_FAIL;
        }

        memcpy(stream->data + stream->length, event->data,
               (size_t)event->data_len);
        stream->length += (size_t)event->data_len;
        stream->data[stream->length] = '\0';
    }
    return ESP_OK;
}

static esp_err_t fetch_manifest(ota_manifest_t *manifest)
{
    manifest_stream_t stream = {
        .data = calloc(1, MANIFEST_MAX_BYTES + 1),
        .capacity = MANIFEST_MAX_BYTES,
        .length = 0,
        .error = ESP_OK,
    };

    if (stream.data == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_config_t config = {
        .url = MANIFEST_URL,
        .method = HTTP_METHOD_GET,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = DOWNLOAD_BUFFER_SIZE,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = false,
        .max_redirection_count = 8,
        .event_handler = manifest_http_event,
        .user_data = &stream,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        free(stream.data);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err == ESP_OK && stream.error != ESP_OK) {
        err = stream.error;
    }
    if (err == ESP_OK && status != 200) {
        ESP_LOGE(TAG, "Manifest HTTP status %d", status);
        err = ESP_FAIL;
    }

    if (err == ESP_OK) {
        cJSON *root = cJSON_ParseWithLength(stream.data, stream.length);
        if (root == NULL) {
            err = ESP_ERR_INVALID_RESPONSE;
        } else {
            const cJSON *project = cJSON_GetObjectItemCaseSensitive(root, "project");
            const cJSON *version = cJSON_GetObjectItemCaseSensitive(root, "version");
            const cJSON *chip = cJSON_GetObjectItemCaseSensitive(root, "chip");
            const cJSON *idf = cJSON_GetObjectItemCaseSensitive(root, "idf_version");
            const cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "firmware_url");
            const cJSON *size = cJSON_GetObjectItemCaseSensitive(root, "firmware_size");
            const cJSON *sha = cJSON_GetObjectItemCaseSensitive(root, "sha256");

            if (!cJSON_IsString(project) || strcmp(project->valuestring, "birdcam") != 0 ||
                !cJSON_IsString(chip) || strcmp(chip->valuestring, "esp32s3") != 0 ||
                !cJSON_IsString(idf) || strcmp(idf->valuestring, "5.5.7") != 0 ||
                !cJSON_IsString(version) || strlen(version->valuestring) >= sizeof(manifest->version) ||
                !cJSON_IsString(url) || strlen(url->valuestring) >= sizeof(manifest->firmware_url) ||
                !cJSON_IsNumber(size) || size->valuedouble <= 0 ||
                size->valuedouble > (double)SIZE_MAX ||
                (double)(size_t)size->valuedouble != size->valuedouble ||
                !cJSON_IsString(sha) || !is_hex_sha256(sha->valuestring)) {
                err = ESP_ERR_INVALID_RESPONSE;
            } else if (strncmp(url->valuestring, ALLOWED_FIRMWARE_PREFIX,
                               strlen(ALLOWED_FIRMWARE_PREFIX)) != 0) {
                ESP_LOGE(TAG, "Manifest firmware URL is not on the allowlist");
                err = ESP_ERR_INVALID_RESPONSE;
            } else {
                strlcpy(manifest->version, version->valuestring,
                        sizeof(manifest->version));
                strlcpy(manifest->firmware_url, url->valuestring,
                        sizeof(manifest->firmware_url));
                strlcpy(manifest->sha256, sha->valuestring,
                        sizeof(manifest->sha256));
                manifest->firmware_size = (size_t)size->valuedouble;
            }
            cJSON_Delete(root);
        }
    }

    free(stream.data);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Manifest request failed: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t calculate_partition_sha256(const esp_partition_t *partition,
                                             size_t image_size,
                                             unsigned char digest[32])
{
    unsigned char buffer[DOWNLOAD_BUFFER_SIZE];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);

    int mbed_err = mbedtls_sha256_starts(&ctx, 0);
    if (mbed_err != 0) {
        mbedtls_sha256_free(&ctx);
        return ESP_FAIL;
    }

    size_t offset = 0;
    while (offset < image_size) {
        size_t chunk = image_size - offset;
        if (chunk > sizeof(buffer)) {
            chunk = sizeof(buffer);
        }

        esp_err_t err = esp_partition_read(partition, offset, buffer, chunk);
        if (err != ESP_OK) {
            mbedtls_sha256_free(&ctx);
            return err;
        }

        mbed_err = mbedtls_sha256_update(&ctx, buffer, chunk);
        if (mbed_err != 0) {
            mbedtls_sha256_free(&ctx);
            return ESP_FAIL;
        }
        offset += chunk;
    }

    mbed_err = mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    return (mbed_err == 0) ? ESP_OK : ESP_FAIL;
}

static void digest_to_hex(const unsigned char digest[32], char output[65])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        output[i * 2] = hex[digest[i] >> 4];
        output[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    output[64] = '\0';
}

typedef struct {
    const esp_partition_t *partition;
    size_t expected_size;
    size_t received;
    esp_ota_handle_t ota_handle;
    bool ota_started;
    esp_err_t error;
} firmware_stream_t;

static esp_err_t firmware_http_event(esp_http_client_event_t *event)
{
    firmware_stream_t *stream = (firmware_stream_t *)event->user_data;

    if (event->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }

    if (esp_http_client_get_status_code(event->client) != 200) {
        stream->error = ESP_FAIL;
        return ESP_FAIL;
    }

    if (event->data_len < 0 ||
        (size_t)event->data_len > stream->expected_size - stream->received) {
        stream->error = ESP_ERR_INVALID_SIZE;
        return ESP_FAIL;
    }

    if (!stream->ota_started) {
        stream->error = esp_ota_begin(stream->partition,
                                      stream->expected_size,
                                      &stream->ota_handle);
        if (stream->error != ESP_OK) {
            return ESP_FAIL;
        }
        stream->ota_started = true;
    }

    stream->error = esp_ota_write(stream->ota_handle,
                                  event->data,
                                  (size_t)event->data_len);
    if (stream->error != ESP_OK) {
        return ESP_FAIL;
    }

    stream->received += (size_t)event->data_len;
    return ESP_OK;
}

static esp_err_t download_to_ota_partition(const ota_manifest_t *manifest,
                                            const esp_partition_t *partition)
{
    if (manifest->firmware_size > partition->size) {
        ESP_LOGE(TAG, "Firmware (%u) exceeds OTA slot (%u)",
                 (unsigned)manifest->firmware_size, (unsigned)partition->size);
        return ESP_ERR_INVALID_SIZE;
    }

    firmware_stream_t stream = {
        .partition = partition,
        .expected_size = manifest->firmware_size,
        .received = 0,
        .ota_handle = 0,
        .ota_started = false,
        .error = ESP_OK,
    };

    esp_http_client_config_t config = {
        .url = manifest->firmware_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = DOWNLOAD_BUFFER_SIZE,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = false,
        .max_redirection_count = 8,
        .event_handler = firmware_http_event,
        .user_data = &stream,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err == ESP_OK && stream.error != ESP_OK) {
        err = stream.error;
    }
    if (err == ESP_OK && status != 200) {
        ESP_LOGE(TAG, "Firmware HTTP status %d", status);
        err = ESP_FAIL;
    }
    if (err == ESP_OK && stream.received != manifest->firmware_size) {
        ESP_LOGE(TAG, "Firmware size mismatch (%u/%u)",
                 (unsigned)stream.received, (unsigned)manifest->firmware_size);
        err = ESP_ERR_INVALID_SIZE;
    }

    if (err != ESP_OK) {
        if (stream.ota_started) {
            esp_ota_abort(stream.ota_handle);
        }
        return err;
    }

    if (!stream.ota_started) {
        return ESP_ERR_INVALID_SIZE;
    }

    err = esp_ota_end(stream.ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Downloaded image failed ESP image validation: %s",
                 esp_err_to_name(err));
        return err;
    }

    unsigned char digest[32];
    char digest_hex[65];

    err = calculate_partition_sha256(partition, manifest->firmware_size, digest);
    if (err != ESP_OK) {
        return err;
    }
    digest_to_hex(digest, digest_hex);

    if (strcasecmp(digest_hex, manifest->sha256) != 0) {
        ESP_LOGE(TAG, "SHA-256 mismatch; refusing to boot downloaded image");
        return ESP_ERR_INVALID_CRC;
    }

    ESP_LOGI(TAG, "Firmware SHA-256 verified");
    return ESP_OK;
}

esp_err_t ota_check_and_update(bool *update_installed)
{
    if (update_installed == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *update_installed = false;

    ota_manifest_t manifest = {0};
    esp_err_t err = fetch_manifest(&manifest);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Unable to retrieve a valid release manifest: %s",
                 esp_err_to_name(err));
        return err;
    }

    const esp_app_desc_t *running = esp_app_get_description();
    ESP_LOGI(TAG, "Running firmware %s; latest release %s",
             running->version, manifest.version);

    if (compare_versions(manifest.version, running->version) <= 0) {
        ESP_LOGI(TAG, "Firmware is up to date");
        return ESP_OK;
    }

    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next == NULL) {
        ESP_LOGE(TAG, "No inactive OTA partition available");
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "Installing %s into partition %s",
             manifest.version, next->label);

    err = download_to_ota_partition(&manifest, next);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA download/verification failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = esp_ota_set_boot_partition(next);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not select new boot partition: %s",
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGW(TAG, "Firmware %s installed; restart required", manifest.version);
    *update_installed = true;
    return ESP_OK;
}
