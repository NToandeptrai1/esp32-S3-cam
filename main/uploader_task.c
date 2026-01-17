#include "task_manager.h"
#include "uploader_task.h"
#include "led_status.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "uploader_task";

// MinIO/S3 configuration (override via build_flags)
#ifndef MINIO_ENDPOINT
#define MINIO_ENDPOINT ""
#endif
#ifndef MINIO_ACCESS_KEY
#define MINIO_ACCESS_KEY ""
#endif
#ifndef MINIO_SECRET_KEY
#define MINIO_SECRET_KEY ""
#endif
#ifndef MINIO_BUCKET
#define MINIO_BUCKET "cam"
#endif
#ifndef MINIO_REGION
#define MINIO_REGION "us-east-1"
#endif
#ifndef MINIO_USE_TLS
#define MINIO_USE_TLS 1
#endif

static const char *s_minio_endpoint_default = MINIO_ENDPOINT;
static const char *s_minio_access_key_default = MINIO_ACCESS_KEY;
static const char *s_minio_secret_key_default = MINIO_SECRET_KEY;
static const char *s_minio_bucket_default = MINIO_BUCKET;
static const char *s_minio_region_default = MINIO_REGION;
static char s_minio_endpoint[128] = {0};
static char s_minio_access_key[96] = {0};
static char s_minio_secret_key[96] = {0};
static char s_minio_bucket[64] = {0};
static char s_minio_region[32] = {0};
static bool s_minio_use_tls = MINIO_USE_TLS ? true : false;
static uint32_t s_minio_upload_index = 0;
static uint32_t s_minio_sent_count = 0;
static bool s_minio_limit_logged = false;
static uint32_t s_frames_epoch_seen = 0;

// Server configuration (can be updated via MQTT commands)
static char s_server_host[128] = "http://103.249.117.210:3340";
static char s_auth_token[128] = {0};
static bool s_has_token = false;

// Statistics
static int s_fail_streak = 0;
static bool s_led_error_toggle = false;

// Set authentication token
void uploader_set_token(const char *token)
{
    if (token && strlen(token) > 0) {
        strncpy(s_auth_token, token, sizeof(s_auth_token) - 1);
        s_has_token = true;
    }
}

// Set server configuration
void uploader_set_server(const char *host, int camera_id)
{
    if (host && strlen(host) > 0) {
        strncpy(s_server_host, host, sizeof(s_server_host) - 1);
    }
    g_camera_id = camera_id;
}

static esp_err_t http_evt_handler(esp_http_client_event_t *evt)
{
    return ESP_OK;
}

static void copy_if_empty(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) return;
    if (dst[0] != '\0') return;
    if (!src || src[0] == '\0') return;
    strncpy(dst, src, dst_len - 1);
}

static void apply_minio_defaults(void)
{
    copy_if_empty(s_minio_endpoint, sizeof(s_minio_endpoint), s_minio_endpoint_default);
    copy_if_empty(s_minio_access_key, sizeof(s_minio_access_key), s_minio_access_key_default);
    copy_if_empty(s_minio_secret_key, sizeof(s_minio_secret_key), s_minio_secret_key_default);
    copy_if_empty(s_minio_bucket, sizeof(s_minio_bucket), s_minio_bucket_default);
    copy_if_empty(s_minio_region, sizeof(s_minio_region), s_minio_region_default);
    if (s_minio_bucket[0] == '\0') {
        strncpy(s_minio_bucket, "cam", sizeof(s_minio_bucket) - 1);
    }
    if (s_minio_region[0] == '\0') {
        strncpy(s_minio_region, "us-east-1", sizeof(s_minio_region) - 1);
    }
}

static void normalize_endpoint(const char *src, char *dst, size_t dst_len)
{
    if (!dst || dst_len == 0) return;
    dst[0] = '\0';
    if (!src) return;

    const char *p = src;
    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    } else if (strncmp(p, "https://", 8) == 0) {
        p += 8;
    }
    const char *slash = strchr(p, '/');
    size_t len = slash ? (size_t)(slash - p) : strlen(p);
    if (len >= dst_len) len = dst_len - 1;
    memcpy(dst, p, len);
    dst[len] = '\0';
}

void uploader_set_minio_config(const char *endpoint,
                               const char *access_key,
                               const char *secret_key,
                               const char *bucket,
                               const char *region,
                               int use_tls)
{
    if (endpoint) {
        if (endpoint[0] == '\0') {
            s_minio_endpoint[0] = '\0';
        } else {
            normalize_endpoint(endpoint, s_minio_endpoint, sizeof(s_minio_endpoint));
        }
    }
    if (access_key) {
        if (access_key[0] == '\0') {
            s_minio_access_key[0] = '\0';
        } else {
            strncpy(s_minio_access_key, access_key, sizeof(s_minio_access_key) - 1);
        }
    }
    if (secret_key) {
        if (secret_key[0] == '\0') {
            s_minio_secret_key[0] = '\0';
        } else {
            strncpy(s_minio_secret_key, secret_key, sizeof(s_minio_secret_key) - 1);
        }
    }
    if (bucket) {
        if (bucket[0] == '\0') {
            s_minio_bucket[0] = '\0';
        } else {
            strncpy(s_minio_bucket, bucket, sizeof(s_minio_bucket) - 1);
        }
    }
    if (region) {
        if (region[0] == '\0') {
            s_minio_region[0] = '\0';
        } else {
            strncpy(s_minio_region, region, sizeof(s_minio_region) - 1);
        }
    }
    if (use_tls >= 0) {
        s_minio_use_tls = (use_tls != 0);
    }

    apply_minio_defaults();
    s_minio_sent_count = 0;
    s_minio_upload_index = 0;
    s_minio_limit_logged = false;
    ESP_LOGI(TAG, "MinIO config: endpoint=%s bucket=%s region=%s tls=%s",
             s_minio_endpoint, s_minio_bucket, s_minio_region,
             s_minio_use_tls ? "on" : "off");
}

static void bytes_to_hex(const uint8_t *in, size_t len, char *out, size_t out_len)
{
    static const char hex[] = "0123456789abcdef";
    size_t max_len = (out_len - 1) / 2;
    if (len > max_len) len = max_len;
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = hex[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[in[i] & 0xF];
    }
    out[len * 2] = '\0';
}

static bool sha256_hex(const uint8_t *data, size_t len, char *out, size_t out_len)
{
    uint8_t hash[32];
    if (mbedtls_sha256(data, len, hash, 0) != 0) {
        return false;
    }
    bytes_to_hex(hash, sizeof(hash), out, out_len);
    return true;
}

static bool hmac_sha256(const uint8_t *key, size_t key_len,
                        const uint8_t *msg, size_t msg_len,
                        uint8_t out[32])
{
    mbedtls_md_context_t ctx;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) return false;

    mbedtls_md_init(&ctx);
    if (mbedtls_md_setup(&ctx, info, 1) != 0) {
        mbedtls_md_free(&ctx);
        return false;
    }
    if (mbedtls_md_hmac_starts(&ctx, key, key_len) != 0 ||
        mbedtls_md_hmac_update(&ctx, msg, msg_len) != 0 ||
        mbedtls_md_hmac_finish(&ctx, out) != 0) {
        mbedtls_md_free(&ctx);
        return false;
    }
    mbedtls_md_free(&ctx);
    return true;
}

static bool get_aws_date(char date[9], char amz_date[17])
{
    time_t now = 0;
    time(&now);
    struct tm utc = {0};
    if (!gmtime_r(&now, &utc)) {
        return false;
    }
    int year = utc.tm_year + 1900;
    if (year < 2020) {
        return false;
    }
    if (strftime(date, 9, "%Y%m%d", &utc) == 0) {
        return false;
    }
    if (strftime(amz_date, 17, "%Y%m%dT%H%M%SZ", &utc) == 0) {
        return false;
    }
    return true;
}

static bool send_frame_minio(const frame_msg_t *frame)
{
    apply_minio_defaults();

    if (s_minio_endpoint[0] == '\0' ||
        s_minio_access_key[0] == '\0' ||
        s_minio_secret_key[0] == '\0') {
        return false;
    }
    const char *bucket = s_minio_bucket;
    const char *region = s_minio_region;

    char date[9] = {0};
    char amz_date[17] = {0};
    if (!get_aws_date(date, amz_date)) {
        ESP_LOGE(TAG, "System time not set; S3 signing requires valid time");
        task_manager_report_event("minio_time_invalid", "System time not set");
        return false;
    }

    char object_key[128];
    snprintf(object_key, sizeof(object_key), "%d/%lu.jpg",
             g_camera_id,
             (unsigned long)(s_minio_upload_index + 1));

    char canonical_uri[256];
    if (snprintf(canonical_uri, sizeof(canonical_uri), "/%s/%s", bucket, object_key) >= (int)sizeof(canonical_uri)) {
        ESP_LOGE(TAG, "Canonical URI too long");
        return false;
    }

    char payload_hash[65];
    if (!sha256_hex(frame->data, frame->len, payload_hash, sizeof(payload_hash))) {
        ESP_LOGE(TAG, "Failed to compute payload hash");
        return false;
    }

    char canonical_headers[256];
    snprintf(canonical_headers, sizeof(canonical_headers),
             "host:%s\nx-amz-content-sha256:%s\nx-amz-date:%s\n",
             s_minio_endpoint, payload_hash, amz_date);
    const char *signed_headers = "host;x-amz-content-sha256;x-amz-date";

    char canonical_request[1024];
    snprintf(canonical_request, sizeof(canonical_request),
             "PUT\n%s\n\n%s\n%s\n%s",
             canonical_uri,
             canonical_headers,
             signed_headers,
             payload_hash);

    char canonical_request_hash[65];
    if (!sha256_hex((const uint8_t *)canonical_request, strlen(canonical_request),
                    canonical_request_hash, sizeof(canonical_request_hash))) {
        ESP_LOGE(TAG, "Failed to hash canonical request");
        return false;
    }

    char credential_scope[64];
    snprintf(credential_scope, sizeof(credential_scope),
             "%s/%s/s3/aws4_request", date, region);

    char string_to_sign[1024];
    snprintf(string_to_sign, sizeof(string_to_sign),
             "AWS4-HMAC-SHA256\n%s\n%s\n%s",
             amz_date,
             credential_scope,
             canonical_request_hash);

    uint8_t k_date[32];
    uint8_t k_region[32];
    uint8_t k_service[32];
    uint8_t k_signing[32];
    uint8_t signature_raw[32];

    char key_prefix[128];
    snprintf(key_prefix, sizeof(key_prefix), "AWS4%s", s_minio_secret_key);

    if (!hmac_sha256((const uint8_t *)key_prefix, strlen(key_prefix),
                     (const uint8_t *)date, strlen(date), k_date) ||
        !hmac_sha256(k_date, sizeof(k_date),
                     (const uint8_t *)region, strlen(region), k_region) ||
        !hmac_sha256(k_region, sizeof(k_region),
                     (const uint8_t *)"s3", 2, k_service) ||
        !hmac_sha256(k_service, sizeof(k_service),
                     (const uint8_t *)"aws4_request", 12, k_signing) ||
        !hmac_sha256(k_signing, sizeof(k_signing),
                     (const uint8_t *)string_to_sign, strlen(string_to_sign), signature_raw)) {
        ESP_LOGE(TAG, "Failed to compute signature");
        return false;
    }

    char signature_hex[65];
    bytes_to_hex(signature_raw, sizeof(signature_raw), signature_hex, sizeof(signature_hex));

    char auth_header[512];
    snprintf(auth_header, sizeof(auth_header),
             "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
             s_minio_access_key, credential_scope, signed_headers, signature_hex);

    char url[320];
    if (s_minio_use_tls) {
        if (snprintf(url, sizeof(url), "https://%s%s", s_minio_endpoint, canonical_uri) >= (int)sizeof(url)) {
            ESP_LOGE(TAG, "MinIO URL too long");
            return false;
        }
    } else {
        if (snprintf(url, sizeof(url), "http://%s%s", s_minio_endpoint, canonical_uri) >= (int)sizeof(url)) {
            ESP_LOGE(TAG, "MinIO URL too long");
            return false;
        }
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_PUT,
        .event_handler = http_evt_handler,
        .crt_bundle_attach = s_minio_use_tls ? esp_crt_bundle_attach : NULL,
        .timeout_ms = 10000,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "MinIO HTTP client init failed");
        return false;
    }

    esp_http_client_set_header(client, "x-amz-content-sha256", payload_hash);
    esp_http_client_set_header(client, "x-amz-date", amz_date);
    esp_http_client_set_header(client, "Authorization", auth_header);
    esp_http_client_set_header(client, "Content-Type", "image/jpeg");

    esp_http_client_set_post_field(client, (const char *)frame->data, frame->len);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    bool ok = (err == ESP_OK && status >= 200 && status < 300);

    if (ok) {
        s_minio_upload_index++;
        s_minio_sent_count++;
        ESP_LOGI(TAG, "MinIO upload ok seq=%lu status=%d key=%s",
                 (unsigned long)frame->sequence, status, object_key);
    } else {
        ESP_LOGE(TAG, "MinIO upload failed status=%d err=%s",
                 status, esp_err_to_name(err));
        task_manager_report_event("minio_upload_failed", "MinIO upload failed");
    }

    esp_http_client_cleanup(client);
    return ok;
}

static bool send_frame_http(const frame_msg_t *frame)
{
    static const char *boundary = "----EspCamBoundary";
    char url[256];
    snprintf(url, sizeof(url), "%s/ocr/kafka?camera_id=%d&save_img=%s",
             s_server_host, g_camera_id, g_save_img ? "true" : "false");

    const char *prefix_fmt =
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"capture.jpg\"\r\n"
        "Content-Type: image/jpeg\r\n"
        "\r\n";
    const char *suffix_fmt = "\r\n--%s--\r\n";

    int prefix_len = snprintf(NULL, 0, prefix_fmt, boundary);
    int suffix_len = snprintf(NULL, 0, suffix_fmt, boundary);

    if (prefix_len < 0 || suffix_len < 0) {
        ESP_LOGE(TAG, "snprintf failed to calculate sizes");
        return false;
    }

    size_t body_len = prefix_len + frame->len + suffix_len;

    char *body = malloc(body_len + 2);
    if (!body) {
        ESP_LOGE(TAG, "Malloc body failed len=%u", (unsigned)body_len);
        return false;
    }

    int n = sprintf(body, prefix_fmt, boundary);
    if (n != prefix_len) {
        ESP_LOGE(TAG, "Prefix sprintf mismatch");
        free(body);
        return false;
    }

    memcpy(body + n, frame->data, frame->len);

    int m = sprintf(body + n + frame->len, suffix_fmt, boundary);
    if (m != suffix_len) {
        ESP_LOGE(TAG, "Suffix sprintf mismatch");
        free(body);
        return false;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .event_handler = http_evt_handler,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed");
        free(body);
        return false;
    }

    char content_type[64];
    snprintf(content_type, sizeof(content_type), "multipart/form-data; boundary=%s", boundary);
    esp_http_client_set_header(client, "Content-Type", content_type);
    esp_http_client_set_header(client, "Accept", "application/json");

    if (s_has_token) {
        char auth[160];
        snprintf(auth, sizeof(auth), "Bearer %s", s_auth_token);
        esp_http_client_set_header(client, "Authorization", auth);
    }

    esp_http_client_set_post_field(client, body, body_len);

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    bool ok = (err == ESP_OK && status >= 200 && status < 300);

    if (ok) {
        ESP_LOGI(TAG, "Sent frame seq=%lu len=%u status=%d",
                 (unsigned long)frame->sequence, (unsigned)frame->len, status);
    }

    esp_http_client_cleanup(client);
    free(body);
    return ok;
}

static void update_led_status_ok(void)
{
    if (g_net_error) {
        g_net_error = false;
        led_status_white();
        ESP_LOGI(TAG, "Network send recovered");
    }
}

static void update_led_status_error(int fail_streak)
{
    if (fail_streak >= HTTP_MAX_RETRY_COUNT && !g_net_error) {
        g_net_error = true;
        ESP_LOGE(TAG, "Network send failing (streak=%d)", fail_streak);
    }
    // Blink amber/red when in error state
    s_led_error_toggle = !s_led_error_toggle;
    led_status_set_rgb(s_led_error_toggle ? 48 : 0, 8, 0);
}

void uploader_task(void *pvParameter)
{
    (void)pvParameter;
    frame_msg_t msg;

    ESP_LOGI(TAG, "Uploader task started");

    while (g_system_running) {
        // Block waiting for frames (100ms timeout to check for shutdown)
        if (xQueueReceive(g_frame_queue, &msg, pdMS_TO_TICKS(100)) == pdTRUE) {
            apply_minio_defaults();
            bool minio_active = (s_minio_endpoint[0] != '\0' &&
                                 s_minio_access_key[0] != '\0' &&
                                 s_minio_secret_key[0] != '\0');

            if (g_frames_upload_epoch != s_frames_epoch_seen) {
                s_frames_epoch_seen = g_frames_upload_epoch;
                s_minio_sent_count = 0;
                s_minio_upload_index = 0;
                s_minio_limit_logged = false;
                ESP_LOGI(TAG, "MinIO upload counter reset (frames_per_upload refresh)");
            }

            bool allow_minio = false;
            if (minio_active && g_frames_per_upload > 0) {
                if (s_minio_sent_count < g_frames_per_upload) {
                    allow_minio = true;
                    s_minio_limit_logged = false;
                } else if (!s_minio_limit_logged) {
                    ESP_LOGW(TAG, "MinIO upload limit reached (%u), skipping further uploads",
                             (unsigned)g_frames_per_upload);
                    s_minio_limit_logged = true;
                }
            }

            bool success = false;

            for (int retry = 0; retry < HTTP_MAX_RETRY_COUNT && !success; retry++) {
                success = send_frame_http(&msg);
                if (!success && retry < HTTP_MAX_RETRY_COUNT - 1) {
                    ESP_LOGW(TAG, "Upload failed, retrying (%d/%d)...",
                             retry + 1, HTTP_MAX_RETRY_COUNT);
                    vTaskDelay(pdMS_TO_TICKS(HTTP_RETRY_DELAY_MS));
                }
            }

            // Update statistics
            if (success) {
                g_send_success++;
                s_fail_streak = 0;
                update_led_status_ok();
            } else {
                g_send_fail++;
                s_fail_streak++;
                update_led_status_error(s_fail_streak);
                if (s_fail_streak == HTTP_MAX_RETRY_COUNT) {
                    task_manager_report_event("upload_failed", "HTTP upload failed after retries");
                }
            }

            if (allow_minio) {
                bool minio_ok = false;
                for (int retry = 0; retry < HTTP_MAX_RETRY_COUNT && !minio_ok; retry++) {
                    minio_ok = send_frame_minio(&msg);
                    if (!minio_ok && retry < HTTP_MAX_RETRY_COUNT - 1) {
                        vTaskDelay(pdMS_TO_TICKS(HTTP_RETRY_DELAY_MS));
                    }
                }
                if (!minio_ok) {
                    ESP_LOGW(TAG, "MinIO upload failed after retries");
                }
            }

            // Always free the frame data (PSRAM)
            heap_caps_free(msg.data);
        }

        // Check for configuration commands from MQTT
        mqtt_cmd_msg_t cmd;
        if (xQueuePeek(g_mqtt_cmd_queue, &cmd, 0) == pdTRUE) {
            if (cmd.cmd == MQTT_CMD_CAPTURE_INTERVAL) {
                // Remove from queue and apply
                if (xQueueReceive(g_mqtt_cmd_queue, &cmd, 0) == pdTRUE) {
                    g_capture_interval_ms = cmd.payload.interval.interval_ms;
                    ESP_LOGI(TAG, "Capture interval changed to %lu ms",
                             (unsigned long)g_capture_interval_ms);
                }
            }
        }
    }

    ESP_LOGI(TAG, "Uploader task exiting");
    vTaskDelete(NULL);
}
