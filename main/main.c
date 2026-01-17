#include "goouuu_board.h"
#include "goouuu_camera.h"
#include "app_config.h"
#include "led_status.h"
#include "wifi_manager.h"
#include "provisioning.h"
#include "mqtt_app.h"
#include "task_manager.h"
#include "uploader_task.h"

#include "esp_camera.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_psram.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_crt_bundle.h"
#include "esp_sntp.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <sys/time.h>
#include "nvs_flash.h"

static const char *TAG = "app";

static const char *DEFAULT_PROV_KEY = "qpkqf0hvt4mj608l9vlm";
static const char *DEFAULT_PROV_SECRET = "b4otyfgxt7pt4w6smvhj";

#ifndef THINGSBOARD_BASE_URL
#define THINGSBOARD_BASE_URL ""
#endif

static bool s_config_valid = false;
static bool s_has_token = false;
static bool s_has_prov_creds = false;
static app_config_t s_app_cfg;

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
        snprintf(dev_name, sizeof(dev_name), "cam-%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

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

    ESP_LOGI(TAG, "=== TB PROVISIONING ===");
    ESP_LOGI(TAG, "URL: %s", url);
    ESP_LOGI(TAG, "Device: %s", dev_name);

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

    ESP_LOGI(TAG, "HTTP Status: %d, Content-Length: %lld", status, (long long)clen);

    char resp[1024] = {0};
    int total_read = 0;
    while (total_read < (int)sizeof(resp) - 1) {
        int r = esp_http_client_read(client, resp + total_read, (sizeof(resp) - 1) - total_read);
        if (r <= 0) break;
        total_read += r;
    }
    resp[total_read] = '\0';

    if (ok && total_read > 0) {
        token_ok = parse_token_from_response(resp, s_app_cfg.token, sizeof(s_app_cfg.token));
        if (token_ok) {
            ESP_LOGI(TAG, "Token obtained successfully");
        }
    }
    esp_http_client_cleanup(client);

    if (!ok || !token_ok) {
        ESP_LOGE(TAG, "TB provisioning failed status=%d", status);
        return false;
    }
    ESP_LOGI(TAG, "TB provisioning succeeded");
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
    vTaskDelay(pdMS_TO_TICKS(10));
    return gpio_get_level(GOOUUU_GPIO_BOOT) == 0;
}

static void handle_factory_reset(void)
{
    ESP_LOGI(TAG, "Checking factory reset button...");
    bool pressed = factory_reset_button_pressed();
    ESP_LOGI(TAG, "BOOT button state: %s", pressed ? "PRESSED" : "NOT PRESSED");
    if (!pressed) return;

    ESP_LOGW(TAG, "BOOT button detected! Hold for 1.5 seconds to factory reset...");
    const int confirm_ms = 1500;
    int elapsed = 0;
    while (factory_reset_button_pressed() && elapsed < confirm_ms) {
        led_status_set_rgb(48, 0, 0);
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

    if (!s_has_prov_creds) {
        strncpy(s_app_cfg.prov_key, DEFAULT_PROV_KEY, sizeof(s_app_cfg.prov_key) - 1);
        strncpy(s_app_cfg.prov_secret, DEFAULT_PROV_SECRET, sizeof(s_app_cfg.prov_secret) - 1);
        s_has_prov_creds = true;
    }

    if (state == APP_CONFIG_STATE_VALID && ssid_len > 0) {
        s_config_valid = true;
    } else {
        s_config_valid = false;
        app_config_set_defaults(&s_app_cfg);
        s_has_token = false;
        if (state == APP_CONFIG_STATE_MIGRATE) {
            ESP_LOGW(TAG, "Stored config schema mismatch; no usable WiFi config found");
        } else {
            ESP_LOGW(TAG, "No stored WiFi config; provisioning required");
        }
    }

    if (s_app_cfg.frames_per_upload == 0) {
        s_app_cfg.frames_per_upload = APP_CONFIG_DEFAULT_FRAMES_PER_UPLOAD;
    }
    g_frames_per_upload = s_app_cfg.frames_per_upload;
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

    s->set_hmirror(s, 1);
    s->set_vflip(s, 0);
    s->set_quality(s, 4);
    s->set_framesize(s, FRAMESIZE_HVGA);

    ESP_LOGI(TAG, "Camera PID=0x%04X VER=0x%02X (%s)",
             s->id.PID, s->id.VER, camera_sensor_name(s->id.PID));
}

static int month_from_str(const char *mon)
{
    static const char *months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    for (int i = 0; i < 12; ++i) {
        if (strncmp(mon, months[i], 3) == 0) {
            return i;
        }
    }
    return -1;
}

static bool sync_time_from_http_date(const char *url)
{
    if (!url || url[0] == '\0') {
        return false;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_HEAD,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 5000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return false;
    }

    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return false;
    }

    char *date_hdr = NULL;
    if (esp_http_client_get_header(client, "Date", &date_hdr) != ESP_OK || !date_hdr) {
        esp_http_client_cleanup(client);
        return false;
    }

    char wkday[4] = {0};
    char mon[4] = {0};
    char tz[4] = {0};
    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    int n = sscanf(date_hdr, "%3s, %d %3s %d %d:%d:%d %3s",
                   wkday, &day, mon, &year, &hour, &min, &sec, tz);
    if (n != 8) {
        esp_http_client_cleanup(client);
        return false;
    }

    int month = month_from_str(mon);
    if (month < 0) {
        esp_http_client_cleanup(client);
        return false;
    }

    struct tm tm_time = {0};
    tm_time.tm_year = year - 1900;
    tm_time.tm_mon = month;
    tm_time.tm_mday = day;
    tm_time.tm_hour = hour;
    tm_time.tm_min = min;
    tm_time.tm_sec = sec;
    tm_time.tm_isdst = 0;

    setenv("TZ", "UTC0", 1);
    tzset();

    time_t t = mktime(&tm_time);
    if (t <= 0) {
        esp_http_client_cleanup(client);
        return false;
    }

    struct timeval tv = { .tv_sec = t, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    esp_http_client_cleanup(client);
    return true;
}

static void sync_time_with_sntp(void)
{
    time_t now = 0;
    struct tm timeinfo = {0};

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_init();

    int retry = 0;
    const int retry_count = 10;
    while (timeinfo.tm_year < (2020 - 1900) && ++retry <= retry_count) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        time(&now);
        gmtime_r(&now, &timeinfo);
    }

    if (timeinfo.tm_year >= (2020 - 1900)) {
        ESP_LOGI(TAG, "Time synced: %04d-%02d-%02d %02d:%02d:%02dZ",
                 timeinfo.tm_year + 1900,
                 timeinfo.tm_mon + 1,
                 timeinfo.tm_mday,
                 timeinfo.tm_hour,
                 timeinfo.tm_min,
                 timeinfo.tm_sec);
    } else {
        ESP_LOGW(TAG, "SNTP sync failed, trying HTTP Date");
        if (sync_time_from_http_date(THINGSBOARD_BASE_URL)) {
            time(&now);
            gmtime_r(&now, &timeinfo);
            ESP_LOGI(TAG, "Time synced via HTTP: %04d-%02d-%02d %02d:%02d:%02dZ",
                     timeinfo.tm_year + 1900,
                     timeinfo.tm_mon + 1,
                     timeinfo.tm_mday,
                     timeinfo.tm_hour,
                     timeinfo.tm_min,
                     timeinfo.tm_sec);
        } else {
            ESP_LOGW(TAG, "HTTP Date sync failed");
        }
    }
}

// HTTP server handler for /latest.jpg - uses global frame buffer from task_manager
static esp_err_t latest_jpeg_handler(httpd_req_t *req)
{
    if (!g_latest_frame_mutex) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    if (xSemaphoreTake(g_latest_frame_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    if (!g_latest_buf || g_latest_len == 0) {
        xSemaphoreGive(g_latest_frame_mutex);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "No frame available");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    esp_err_t res = httpd_resp_send(req, (const char *)g_latest_buf, g_latest_len);
    xSemaphoreGive(g_latest_frame_mutex);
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

void app_main(void)
{
    ESP_LOGW(TAG, "========== APP_MAIN STARTED (Multi-Task) ==========");

    // Phase 1: Essential initialization
    init_nvs();
    ESP_LOGI(TAG, "NVS initialized, checking factory reset...");
    handle_factory_reset();
    load_config_or_defaults();

    // Phase 2: LED feedback
    led_status_set_rgb(32, 32, 0);  // Yellow: starting

    // Phase 3: Network connection or provisioning
    if (!s_config_valid) {
        provisioning_run();
        return;
    }

    if (!wifi_connect_with_retry(s_app_cfg.ssid, s_app_cfg.password, 3)) {
        led_status_set_rgb(48, 0, 0);
        ESP_LOGE(TAG, "WiFi failed; hold BOOT for 1.5s at boot to reset and reconfigure");
        return;
    }
    sync_time_with_sntp();

    // Phase 4: ThingsBoard provisioning (if needed)
    if (!s_has_token && s_has_prov_creds) {
        tb_provision_and_store();
    }

    // Phase 5: Hardware initialization
    print_wifi_mac();
    init_and_print_camera();

    // Phase 6: Configure uploader with token and server
    uploader_set_token(s_app_cfg.token);
    uploader_set_server("http://103.249.117.210:3340", 1);

    // Phase 7: Start HTTP server (before tasks so it's ready)
    start_http_server();

    // Phase 8: Initialize and start all tasks
    esp_err_t err = task_manager_init(s_app_cfg.token);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize task manager: %s", esp_err_to_name(err));
        led_status_set_rgb(48, 0, 0);
        return;
    }

    // Ready - show white LED
    led_status_white();
    ESP_LOGI(TAG, "========== SYSTEM READY ==========");
    ESP_LOGI(TAG, "Tasks: camera, uploader, mqtt, health");
    ESP_LOGI(TAG, "HTTP server: port 8080");
    ESP_LOGI(TAG, "MQTT: %s", s_has_token ? "enabled" : "disabled (no token)");
}
