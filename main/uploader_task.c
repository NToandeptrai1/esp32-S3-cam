#include "task_manager.h"
#include "led_status.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "uploader_task";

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
