/*
 * ESP32-S3 - CHỐNG MOTION BLUR cho xe 5cm/s
 *
 * Vấn đề: AEC tự động chọn shutter dài → ảnh nhòe khi xe di chuyển
 * Fix: Manual exposure thấp (shutter nhanh) + tăng gain bù sáng
 *
 * Nếu ảnh tối quá  → tăng AEC_VALUE lên (400, 500, 600...)
 * Nếu vẫn nhòe     → giảm AEC_VALUE xuống (100, 150...)
 * Nếu quá sáng     → giảm AEC_VALUE xuống
 */

#include <string.h>
#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_camera.h"
#include "esp_system.h"
#include "esp_psram.h"
#include "esp_timer.h"

static const char *TAG = "CAM";

#define WIFI_SSID "MUOI CA PHE CN2"
#define WIFI_PASS "68686868"

// ── Tune 2 giá trị này thôi ──────────────────────────────────
// AEC_VALUE: 0-1200. Thấp = shutter nhanh = ít blur, tối hơn
// AGC_GAIN:  0-30.  Cao = bù sáng khi shutter nhanh
#define AEC_VALUE   180    // bắt đầu ở đây, chỉnh dần
#define AGC_GAIN    5      // tăng nếu ảnh tối
// ─────────────────────────────────────────────────────────────

#define PART_BOUNDARY "123456789000000000000987654321"
static const char* _STREAM_CT  = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* _STREAM_BND = "\r\n--" PART_BOUNDARY "\r\n";
#define _STREAM_PART "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n"

// Pins ESP32-S3 Freenove
#define CAM_PIN_PWDN  -1
#define CAM_PIN_RESET -1
#define CAM_PIN_XCLK  15
#define CAM_PIN_SIOD  4
#define CAM_PIN_SIOC  5
#define CAM_PIN_D7 16
#define CAM_PIN_D6 17
#define CAM_PIN_D5 18
#define CAM_PIN_D4 12
#define CAM_PIN_D3 10
#define CAM_PIN_D2 8
#define CAM_PIN_D1 9
#define CAM_PIN_D0 11
#define CAM_PIN_VSYNC 6
#define CAM_PIN_HREF  7
#define CAM_PIN_PCLK  13

// ── Handlers ────────────────────────────────────────────────

static esp_err_t capture_handler(httpd_req_t *req) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) esp_camera_fb_return(fb);          // flush stale
    fb = esp_camera_fb_get();
    if (!fb) { httpd_resp_send_500(req); return ESP_FAIL; }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t r = httpd_resp_send(req, (char*)fb->buf, fb->len);
    esp_camera_fb_return(fb);
    return r;
}

static esp_err_t stream_handler(httpd_req_t *req) {
    char part[64];
    esp_err_t res = httpd_resp_set_type(req, _STREAM_CT);
    if (res != ESP_OK) return res;
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    int64_t t0 = esp_timer_get_time();
    int n = 0, total = 0;

    while (true) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) { res = ESP_FAIL; break; }

        res = httpd_resp_send_chunk(req, _STREAM_BND, strlen(_STREAM_BND));
        if (res != ESP_OK) { esp_camera_fb_return(fb); break; }

        size_t hl = snprintf(part, sizeof(part), _STREAM_PART, fb->len);
        res = httpd_resp_send_chunk(req, part, hl);
        if (res != ESP_OK) { esp_camera_fb_return(fb); break; }

        res = httpd_resp_send_chunk(req, (char*)fb->buf, fb->len);
        esp_camera_fb_return(fb);
        if (res != ESP_OK) break;

        total++; n++;
        int64_t now = esp_timer_get_time();
        if (now - t0 >= 1000000) {
            ESP_LOGI(TAG, "FPS: %.1f", n * 1000000.0f / (float)(now - t0));
            t0 = now; n = 0;
        }
    }
    ESP_LOGI(TAG, "Stream end, frames=%d", total);
    return res;
}

static esp_err_t root_handler(httpd_req_t *req) {
    char buf[256];
    snprintf(buf, sizeof(buf),
        "ESP32 Anti-Blur Mode\n"
        "AEC_VALUE=%d  AGC_GAIN=%d\n"
        "/stream  /capture\n",
        AEC_VALUE, AGC_GAIN);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, buf);
}

// ── Server ──────────────────────────────────────────────────

static void start_server(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_open_sockets = 7;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 16384;
    cfg.send_wait_timeout = 3;
    cfg.recv_wait_timeout = 3;
    cfg.core_id = 1;

    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) return;

    httpd_uri_t u0 = { "/",        HTTP_GET, root_handler,    NULL };
    httpd_uri_t u1 = { "/capture", HTTP_GET, capture_handler, NULL };
    httpd_uri_t u2 = { "/stream",  HTTP_GET, stream_handler,  NULL };
    httpd_register_uri_handler(srv, &u0);
    httpd_register_uri_handler(srv, &u1);
    httpd_register_uri_handler(srv, &u2);
    ESP_LOGI(TAG, "Server ready :80");
}

// ── WiFi ────────────────────────────────────────────────────

static void wifi_handler(void *arg, esp_event_base_t base,
                         int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START)
        esp_wifi_connect();
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED)
        esp_wifi_connect();
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "IP: " IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "http://" IPSTR "/stream", IP2STR(&e->ip_info.ip));
        start_server();
    }
}

static void init_wifi(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_handler, NULL);

    wifi_config_t wc = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .listen_interval = 1,
        }
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT40));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());
}

// ── Camera ──────────────────────────────────────────────────

static esp_err_t init_camera(void) {
    camera_config_t cfg = {
        .pin_pwdn=CAM_PIN_PWDN, .pin_reset=CAM_PIN_RESET,
        .pin_xclk=CAM_PIN_XCLK, .pin_sccb_sda=CAM_PIN_SIOD,
        .pin_sccb_scl=CAM_PIN_SIOC,
        .pin_d7=CAM_PIN_D7, .pin_d6=CAM_PIN_D6, .pin_d5=CAM_PIN_D5,
        .pin_d4=CAM_PIN_D4, .pin_d3=CAM_PIN_D3, .pin_d2=CAM_PIN_D2,
        .pin_d1=CAM_PIN_D1, .pin_d0=CAM_PIN_D0,
        .pin_vsync=CAM_PIN_VSYNC, .pin_href=CAM_PIN_HREF,
        .pin_pclk=CAM_PIN_PCLK,

        .xclk_freq_hz = 20000000,
        .ledc_timer   = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,

        .pixel_format = PIXFORMAT_JPEG,
        .frame_size   = FRAMESIZE_VGA,      // 640x480
        .jpeg_quality = 10,                 // 10 = tốt, nhỏ vừa
        .fb_count     = 2,
        .grab_mode    = CAMERA_GRAB_LATEST,
        .fb_location  = CAMERA_FB_IN_PSRAM,
    };

    esp_err_t err = esp_camera_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera init FAIL: 0x%x", err);
        return err;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (!s) return ESP_FAIL;

    // ════════════════════════════════════════════════════
    // CHỐNG MOTION BLUR: tắt AEC, set shutter thủ công
    // ════════════════════════════════════════════════════
    s->set_exposure_ctrl(s, 0);     // TẮT auto exposure
    s->set_aec2(s, 0);              // TẮT AEC algorithm
    s->set_aec_value(s, AEC_VALUE); // Shutter thủ công - THẤP = nhanh = ít blur

    s->set_gain_ctrl(s, 0);         // TẮT auto gain
    s->set_agc_gain(s, AGC_GAIN);   // Gain thủ công - bù sáng cho shutter nhanh
    s->set_gainceiling(s, GAINCEILING_8X); // ceiling cao để gain đủ

    // AWB vẫn bật để màu sắc đúng
    s->set_whitebal(s, 1);
    s->set_awb_gain(s, 1);
    s->set_wb_mode(s, 0);           // auto WB

    // Image quality
    s->set_brightness(s, 1);        // +1 bù cho shutter nhanh
    s->set_contrast(s, 2);          // tăng contrast giúp OCR
    s->set_saturation(s, 0);
    s->set_sharpness(s, 2);         // max
    s->set_denoise(s, 1);
    s->set_special_effect(s, 0);

    s->set_lenc(s, 1);
    s->set_bpc(s, 1);
    s->set_wpc(s, 1);
    s->set_raw_gma(s, 1);

    s->set_hmirror(s, 1);
    s->set_vflip(s, 0);
    s->set_framesize(s, FRAMESIZE_VGA);

    ESP_LOGI(TAG, "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
    ESP_LOGI(TAG, "Anti-blur mode:");
    ESP_LOGI(TAG, "  AEC OFF, aec_value = %d", AEC_VALUE);
    ESP_LOGI(TAG, "  AGC OFF, agc_gain  = %d", AGC_GAIN);
    ESP_LOGI(TAG, "Chỉnh nếu cần:");
    ESP_LOGI(TAG, "  Tối  → tăng AGC_GAIN (max 30)");
    ESP_LOGI(TAG, "  Nhòe → giảm AEC_VALUE");
    ESP_LOGI(TAG, "  Quá sáng → giảm AGC_GAIN");
    ESP_LOGI(TAG, "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");

    return ESP_OK;
}

// ── Main ────────────────────────────────────────────────────

void app_main(void) {
    ESP_LOGI(TAG, "START - Anti Motion Blur Mode");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase(); nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    if (init_camera() != ESP_OK) return;
    init_wifi();
}