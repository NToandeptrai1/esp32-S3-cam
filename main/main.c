#include "goouuu_board.h"
#include "goouuu_camera.h"
#include "app_config.h"

#include "esp_camera.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_psram.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "led_strip_encoder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <string.h>
#include "nvs_flash.h"

static const char *TAG = "app";

#ifndef DEFAULT_WIFI_SSID
#define DEFAULT_WIFI_SSID "iMES"
#endif
#ifndef DEFAULT_WIFI_PASSWORD
#define DEFAULT_WIFI_PASSWORD "Imes@2025"
#endif
#ifndef DEFAULT_SERVER_HOST
#define DEFAULT_SERVER_HOST "http://103.249.117.210:3340"
#endif
#ifndef DEFAULT_CAMERA_ID
#define DEFAULT_CAMERA_ID 1
#endif

static const char *serverHost = DEFAULT_SERVER_HOST;
static const int cameraId = DEFAULT_CAMERA_ID;
static const int captureIntervalMs = 1000;

static EventGroupHandle_t s_wifi_event_group;
static const int WIFI_CONNECTED_BIT = BIT0;
static SemaphoreHandle_t s_latest_mutex;
static uint8_t *s_latest_buf = NULL;
static size_t s_latest_len = 0;
static bool s_config_valid = false;
static bool s_using_fallback = false;
static bool s_has_token = false;
static app_config_t s_app_cfg;

static rmt_channel_handle_t s_led_chan = NULL;
static rmt_encoder_handle_t s_led_encoder = NULL;
static rmt_transmit_config_t s_led_tx_cfg = { .loop_count = 0 };
static bool s_led_ready = false;

static void status_led_init(void)
{
    if (s_led_ready) {
        return;
    }
    const uint32_t resolution = 10 * 1000 * 1000; // 10MHz
    rmt_tx_channel_config_t tx_conf = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .gpio_num = GOOUUU_GPIO_RGB,
        .mem_block_symbols = 64,
        .resolution_hz = resolution,
        .trans_queue_depth = 4,
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&tx_conf, &s_led_chan));
    led_strip_encoder_config_t enc_conf = {
        .resolution = resolution,
    };
    ESP_ERROR_CHECK(rmt_new_led_strip_encoder(&enc_conf, &s_led_encoder));
    ESP_ERROR_CHECK(rmt_enable(s_led_chan));
    s_led_ready = true;
}

static void status_led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led_ready) {
        status_led_init();
    }
    uint8_t grb[3] = { g, r, b }; // WS2812 expects GRB order
    esp_err_t err = rmt_transmit(s_led_chan, s_led_encoder, grb, sizeof(grb), &s_led_tx_cfg);
    if (err == ESP_OK) {
        rmt_tx_wait_all_done(s_led_chan, pdMS_TO_TICKS(100));
    } else {
        ESP_LOGW(TAG, "LED transmit failed: %s", esp_err_to_name(err));
    }
}

static void turn_on_led_white(void)
{
    status_led_set_rgb(32, 32, 32); // soft white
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
    if (factory_reset_button_pressed()) {
        ESP_LOGW(TAG, "Factory reset requested via BOOT button, clearing stored config");
        esp_err_t err = app_config_clear();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to clear config: %s", esp_err_to_name(err));
        }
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
    size_t pass_len = safe_strlen_limit(s_app_cfg.password, sizeof(s_app_cfg.password));
    s_has_token = safe_strlen_limit(s_app_cfg.token, sizeof(s_app_cfg.token)) > 0;

    if (state == APP_CONFIG_STATE_VALID && ssid_len > 0) {
        s_config_valid = true;
        s_using_fallback = false;
    } else {
        s_config_valid = false;
        s_using_fallback = true;
        memset(&s_app_cfg, 0, sizeof(s_app_cfg));
        strncpy(s_app_cfg.ssid, DEFAULT_WIFI_SSID, sizeof(s_app_cfg.ssid) - 1);
        strncpy(s_app_cfg.password, DEFAULT_WIFI_PASSWORD, sizeof(s_app_cfg.password) - 1);
        s_app_cfg.version = APP_CONFIG_VERSION;
        s_app_cfg.magic = 0; // not marked as configured
        s_has_token = false;
        if (state == APP_CONFIG_STATE_MIGRATE) {
            ESP_LOGW(TAG, "Stored config schema mismatch; using built-in defaults");
        } else {
            ESP_LOGW(TAG, "No stored WiFi config; using built-in defaults");
        }
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(const char *wifi_ssid, const char *wifi_password)
{
    if (!wifi_ssid || wifi_ssid[0] == '\0') {
        ESP_LOGE(TAG, "Cannot connect: SSID not set");
        return;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = { 0 };
    strncpy((char *)wifi_config.sta.ssid, wifi_ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, wifi_password ? wifi_password : "", sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to WiFi (using %s credentials)", s_config_valid ? "stored" : "default");
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
    ESP_LOGI(TAG, "WiFi connected");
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
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP POST failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Sent frame len=%d, status=%d", fb->len, esp_http_client_get_status_code(client));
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
        vTaskDelay(pdMS_TO_TICKS(captureIntervalMs));
    }
}

void app_main(void)
{
    init_nvs();
    handle_factory_reset();
    load_config_or_defaults();
    wifi_init_sta(s_app_cfg.ssid, s_app_cfg.password);
    print_wifi_mac();
    init_and_print_camera();
    s_latest_mutex = xSemaphoreCreateMutex();
    start_http_server();
    turn_on_led_white();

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
