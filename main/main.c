#include "goouuu_board.h"
#include "goouuu_camera.h"
#include "app_config.h"
#include "led_status.h"
#include "wifi_manager.h"
#include "provisioning.h"
#include "mqtt_app.h"

#include "esp_camera.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_psram.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_crt_bundle.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "nvs_flash.h"
#include "mqtt_client.h"

static const char *TAG = "app";

static const char *serverHost = "http://103.249.117.210:3340";
static const int cameraId = 1;
static const int captureIntervalMs = 1000;
static const char *DEFAULT_PROV_KEY = "qpkqf0hvt4mj608l9vlm";
static const char *DEFAULT_PROV_SECRET = "b4otyfgxt7pt4w6smvhj";

static SemaphoreHandle_t s_latest_mutex;
static uint8_t *s_latest_buf = NULL;
static size_t s_latest_len = 0;
static bool s_config_valid = false;
static bool s_has_token = false;
static bool s_has_prov_creds = false;
static app_config_t s_app_cfg;
static int s_http_fail_streak = 0;
static const int s_http_fail_threshold = 3;
static bool s_net_error = false;
static bool s_led_error_toggle = false;

static void turn_on_led_white(void)
{
    led_status_white();
}

static bool parse_token_from_response(const char *resp, char *out_token, size_t out_len)
{
    if (!resp || !out_token || out_len == 0) return false;
    const char *keys[] = { "credentialsValue", "accessToken" };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        const char *p = strstr(resp, keys[i]);
        if (!p) continue;
        p = strchr(p, ':');
        if (!p) continue;
        p++;
        while (*p && (*p == ' ' || *p == '\"')) p++;
        const char *end = p;
        while (*end && *end != '\"' && *end != '\n' && *end != '\r') end++;
        size_t len = end - p;
        if (len > 0 && len < out_len) {
            memcpy(out_token, p, len);
            out_token[len] = '\0';
            return true;
        }
    }
    return false;
}

static bool tb_provision_and_store(void)
{
    if (!s_has_prov_creds) {
        ESP_LOGW(TAG, "No provisioning credentials configured");
        return false;
    }
    char dev_name[48];
    uint8_t mac[6] = { 0 };
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        snprintf(dev_name, sizeof(dev_name), "cam-unknown");
    } else {
        // Use MAC (uppercase, hex) as deviceName
        snprintf(dev_name, sizeof(dev_name), "cam-%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }


    // HTTP provisioning
    const char *url = "https://tcm-iot.imespro.ai/api/v1/provision";
    char body[256];
    int body_len = snprintf(body, sizeof(body),
                            "{\"deviceName\":\"%s\",\"provisionDeviceKey\":\"%s\",\"provisionDeviceSecret\":\"%s\",\"credentialsType\":\"ACCESS_TOKEN\"}",
                            dev_name, s_app_cfg.prov_key, s_app_cfg.prov_secret);
    if (body_len <= 0 || body_len >= (int)sizeof(body)) {
        ESP_LOGE(TAG, "Provision body too long");
        return false;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed for TB provision");
        return false;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, body_len);

    // Log raw request
    ESP_LOGI(TAG, "=== RAW REQUEST ===");
    ESP_LOGI(TAG, "URL: %s", url);
    ESP_LOGI(TAG, "Body: %s", body);
    ESP_LOGI(TAG, "===================");

    // Use open/write/fetch/read instead of perform to capture response body
    esp_err_t err = esp_http_client_open(client, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP client open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    int wlen = esp_http_client_write(client, body, body_len);
    if (wlen < 0) {
        ESP_LOGE(TAG, "HTTP client write failed");
        esp_http_client_cleanup(client);
        return false;
    }

    int64_t clen = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    bool ok = (status == 200);
    bool token_ok = false;

    // Log raw response
    ESP_LOGI(TAG, "=== RAW RESPONSE ===");
    ESP_LOGI(TAG, "HTTP Status: %d", status);
    ESP_LOGI(TAG, "Content-Length: %lld", (long long)clen);

    char resp[1024] = {0};
    int total_read = 0;
    while (total_read < (int)sizeof(resp) - 1) {
        int r = esp_http_client_read(client, resp + total_read, (sizeof(resp) - 1) - total_read);
        if (r <= 0) break;
        total_read += r;
    }
    resp[total_read] = '\0';
    ESP_LOGI(TAG, "Read bytes: %d", total_read);
    ESP_LOGI(TAG, "Response Body: %s", resp);
    ESP_LOGI(TAG, "====================");

    if (ok && total_read > 0) {
        token_ok = parse_token_from_response(resp, s_app_cfg.token, sizeof(s_app_cfg.token));
        ESP_LOGI(TAG, "Token parsed: %s", token_ok ? "YES" : "NO");
        if (token_ok) {
            ESP_LOGI(TAG, "Token value: %s", s_app_cfg.token);
        }
    }
    esp_http_client_cleanup(client);

    if (!ok || !token_ok) {
        ESP_LOGE(TAG, "TB provisioning failed status=%d err=%s", status, esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "TB provisioning via HTTP succeeded, token saved");
    s_has_token = true;
    app_config_save(&s_app_cfg);
    return true;
}
static void init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static size_t safe_strlen_limit(const char *str, size_t max_len)
{
    if (!str) return 0;
    size_t len = 0;
    while (len < max_len && str[len] != '\0') {
        len++;
    }
    return len;
}

static bool factory_reset_button_pressed(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << GOOUUU_GPIO_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    vTaskDelay(pdMS_TO_TICKS(10)); // allow level to settle
    return gpio_get_level(GOOUUU_GPIO_BOOT) == 0;
}

static void handle_factory_reset(void)
{
    ESP_LOGI(TAG, "Checking factory reset button...");
    bool pressed = factory_reset_button_pressed();
    ESP_LOGI(TAG, "BOOT button state: %s", pressed ? "PRESSED" : "NOT PRESSED");
    if (!pressed) return;

    ESP_LOGW(TAG, "BOOT button detected! Hold for 1.5 seconds to factory reset...");
    // Require hold for 1.5 seconds to confirm reset
    const int confirm_ms = 1500;
    int elapsed = 0;
    while (factory_reset_button_pressed() && elapsed < confirm_ms) {
        led_status_set_rgb(48, 0, 0); // red while holding
        vTaskDelay(pdMS_TO_TICKS(100));
        elapsed += 100;
        if (elapsed % 500 == 0) {
            ESP_LOGI(TAG, "Holding... %d/%d ms", elapsed, confirm_ms);
        }
    }
    if (elapsed >= confirm_ms) {
        ESP_LOGW(TAG, "Factory reset confirmed, clearing stored config and rebooting");
        esp_err_t err = app_config_clear();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to clear config: %s", esp_err_to_name(err));
        }
        led_status_set_rgb(64, 0, 0);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else {
        ESP_LOGW(TAG, "Button released too early (%d ms), factory reset cancelled", elapsed);
        led_status_off();
    }
}

static void load_config_or_defaults(void)
{
    app_config_state_t state = APP_CONFIG_STATE_EMPTY;
    esp_err_t err = app_config_load(&s_app_cfg, &state);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Config load error: %s", esp_err_to_name(err));
        app_config_set_defaults(&s_app_cfg);
    }
    size_t ssid_len = safe_strlen_limit(s_app_cfg.ssid, sizeof(s_app_cfg.ssid));
    s_has_token = safe_strlen_limit(s_app_cfg.token, sizeof(s_app_cfg.token)) > 0;
    s_has_prov_creds = safe_strlen_limit(s_app_cfg.prov_key, sizeof(s_app_cfg.prov_key)) > 0 &&
                       safe_strlen_limit(s_app_cfg.prov_secret, sizeof(s_app_cfg.prov_secret)) > 0;
    // Auto-fill provisioning credentials if none provided
    if (!s_has_prov_creds) {
        strncpy(s_app_cfg.prov_key, DEFAULT_PROV_KEY, sizeof(s_app_cfg.prov_key) - 1);
        strncpy(s_app_cfg.prov_secret, DEFAULT_PROV_SECRET, sizeof(s_app_cfg.prov_secret) - 1);
        s_has_prov_creds = true;
    }

    if (state == APP_CONFIG_STATE_VALID && ssid_len > 0) {
        s_config_valid = true;
    } else {
        s_config_valid = false;
        memset(&s_app_cfg, 0, sizeof(s_app_cfg));
        s_app_cfg.version = APP_CONFIG_VERSION;
        s_app_cfg.magic = 0;
        s_has_token = false;
        if (state == APP_CONFIG_STATE_MIGRATE) {
            ESP_LOGW(TAG, "Stored config schema mismatch; no usable WiFi config found");
        } else {
            ESP_LOGW(TAG, "No stored WiFi config; provisioning required");
        }
    }
}


static void print_wifi_mac(void)
{
    uint8_t mac[6] = { 0 };
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Read WiFi MAC failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "WiFi STA MAC: %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static const char *camera_sensor_name(uint16_t pid)
{
    switch (pid) {
    case 0x2642:
        return "OV2640";
    case 0x3660:
        return "OV3660";
    case 0x5640:
        return "OV5640";
    default:
        return "Unknown";
    }
}

static void init_and_print_camera(void)
{
    camera_config_t config = goouuu_camera_config_default();
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera init failed: %s", esp_err_to_name(err));
        return;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        ESP_LOGE(TAG, "Camera sensor not available");
        return;
    }

    s->set_hmirror(s, 1);     // mirror horizontal
    s->set_quality(s, 12);    // JPEG quality 12 (0..63, lower = better but larger)
    s->set_framesize(s, FRAMESIZE_HVGA);  // 480x320 - balanced quality/size

    ESP_LOGI(TAG, "Camera PID=0x%04X VER=0x%02X (%s)",
             s->id.PID, s->id.VER, camera_sensor_name(s->id.PID));
}

static esp_err_t http_evt_handler(esp_http_client_event_t *evt)
{
    return ESP_OK;
}

static esp_err_t latest_jpeg_handler(httpd_req_t *req)
{
    if (!s_latest_mutex) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    if (xSemaphoreTake(s_latest_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    if (!s_latest_buf || s_latest_len == 0) {
        xSemaphoreGive(s_latest_mutex);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "No frame available");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    esp_err_t res = httpd_resp_send(req, (const char *)s_latest_buf, s_latest_len);
    xSemaphoreGive(s_latest_mutex);
    return res;
}

static httpd_handle_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t latest = {
            .uri = "/latest.jpg",
            .method = HTTP_GET,
            .handler = latest_jpeg_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &latest);
        ESP_LOGI(TAG, "HTTP server started on port %d", config.server_port);
    } else {
        ESP_LOGE(TAG, "Failed to start HTTP server");
    }
    return server;
}

static void send_frame(camera_fb_t *fb)
{
    static const char *boundary = "----EspCamBoundary";
    char url[160];
    snprintf(url, sizeof(url), "%s/ocr/kafka?camera_id=%d",
             serverHost, cameraId);

    const char *prefix_fmt =
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"capture.jpg\"\r\n"
        "Content-Type: image/jpeg\r\n"
        "\r\n";
    const char *suffix_fmt = "\r\n--%s--\r\n";

    // Calculate actual size needed using snprintf with NULL buffer
    int prefix_len = snprintf(NULL, 0, prefix_fmt, boundary);
    int suffix_len = snprintf(NULL, 0, suffix_fmt, boundary);

    if (prefix_len < 0 || suffix_len < 0) {
        ESP_LOGE(TAG, "snprintf failed to calculate sizes");
        return;
    }

    // HTTP body doesn't need null terminators, but we allocate extra space for safety
    size_t body_len = prefix_len + fb->len + suffix_len;

    // Allocate with extra space for temporary null terminators during snprintf
    char *body = malloc(body_len + 2);  // +2 for safety margin
    if (!body) {
        ESP_LOGE(TAG, "Malloc body failed len=%u", (unsigned)body_len);
        return;
    }

    // Build prefix
    int n = sprintf(body, prefix_fmt, boundary);
    if (n != prefix_len) {
        ESP_LOGE(TAG, "Prefix sprintf mismatch: expected %d, got %d", prefix_len, n);
        free(body);
        return;
    }

    // Copy image data
    memcpy(body + n, fb->buf, fb->len);

    // Build suffix
    int m = sprintf(body + n + fb->len, suffix_fmt, boundary);
    if (m != suffix_len) {
        ESP_LOGE(TAG, "Suffix sprintf mismatch: expected %d, got %d", suffix_len, m);
        free(body);
        return;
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
        return;
    }
    char content_type[64];
    snprintf(content_type, sizeof(content_type), "multipart/form-data; boundary=%s", boundary);
    esp_http_client_set_header(client, "Content-Type", content_type);
    esp_http_client_set_header(client, "Accept", "application/json");
    if (s_has_token) {
        char auth[128];
        int auth_len = snprintf(auth, sizeof(auth), "Bearer %s", s_app_cfg.token);
        if (auth_len > 0 && auth_len < (int)sizeof(auth)) {
            esp_http_client_set_header(client, "Authorization", auth);
        }
    }
    esp_http_client_set_post_field(client, body, body_len);

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    bool ok = (err == ESP_OK && status >= 200 && status < 300);
    if (!ok) {
        s_http_fail_streak++;
        if (s_http_fail_streak >= s_http_fail_threshold && !s_net_error) {
            s_net_error = true;
            ESP_LOGE(TAG, "Network send failing (status=%d, err=%s)", status, esp_err_to_name(err));
        }
    } else {
        s_http_fail_streak = 0;
        if (s_net_error) {
            s_net_error = false;
            turn_on_led_white();
            ESP_LOGI(TAG, "Network send recovered");
        }
        ESP_LOGI(TAG, "Sent frame len=%d, status=%d", fb->len, status);
    }
    esp_http_client_cleanup(client);
    free(body);
}

static void update_latest_frame(const camera_fb_t *fb)
{
    if (!s_latest_mutex || !fb) return;
    if (xSemaphoreTake(s_latest_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        free(s_latest_buf);
        s_latest_buf = NULL;
        s_latest_len = 0;
        s_latest_buf = malloc(fb->len);
        if (s_latest_buf) {
            memcpy(s_latest_buf, fb->buf, fb->len);
            s_latest_len = fb->len;
        }
        xSemaphoreGive(s_latest_mutex);
    }
}

static void capture_task(void *pvParameter)
{
    (void)pvParameter;
    ESP_LOGI(TAG, "Capture task started");

    while (true) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGE(TAG, "Camera capture failed");
        } else {
            update_latest_frame(fb);
            send_frame(fb);
            esp_camera_fb_return(fb);
        }
        if (s_net_error) {
            s_led_error_toggle = !s_led_error_toggle;
            led_status_set_rgb(s_led_error_toggle ? 48 : 0, 8, 0); // amber/red blink
        }
        vTaskDelay(pdMS_TO_TICKS(captureIntervalMs));
    }
}

void app_main(void)
{
    ESP_LOGW(TAG, "========== APP_MAIN STARTED ==========");
    init_nvs();
    ESP_LOGI(TAG, "NVS initialized, checking factory reset...");
    handle_factory_reset();
    load_config_or_defaults();
    if (s_config_valid) {
        if (!wifi_connect_with_retry(s_app_cfg.ssid, s_app_cfg.password, 3)) {
            led_status_set_rgb(48, 0, 0); // solid red to signal WiFi failure
            ESP_LOGE(TAG, "WiFi failed; hold BOOT for 3s at boot to reset and reconfigure");
            return;
        }
    } else {
        provisioning_run();
        return;
    }
    if (!s_has_token && s_has_prov_creds) {
        tb_provision_and_store();
    }
    print_wifi_mac();
    init_and_print_camera();
    s_latest_mutex = xSemaphoreCreateMutex();
    start_http_server();
    turn_on_led_white();
    mqtt_app_start(s_app_cfg.token);

    // Create capture task with 8KB stack to avoid stack overflow
    BaseType_t ret = xTaskCreate(
        capture_task,
        "capture",
        8192,  // 8KB stack size
        NULL,
        5,     // Priority
        NULL
    );
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create capture task");
    } else {
        ESP_LOGI(TAG, "Capture task created successfully");
    }
}
