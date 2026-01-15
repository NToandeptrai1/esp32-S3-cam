#include "provisioning.h"

#include "app_config.h"
#include "led_status.h"
#include "wifi_manager.h"
#include "esp_err.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

static const char *TAG_PROV = "provision";
static httpd_handle_t s_prov_server = NULL;
static bool s_provisioning_active = false;
static char s_prov_ssid[32];
static char s_prov_pass[64];

static void url_decode_inplace(char *s)
{
    if (!s) return;
    char *src = s;
    char *dst = s;
    while (*src) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hex[3] = { src[1], src[2], '\0' };
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 3;
        } else if (*src == '+') {
            *dst++ = ' ';
            src++;
        } else {
            *dst++ = *src++;
        }
    }
    *dst = '\0';
}

static void format_provisioning_ap_creds(void)
{
    uint8_t mac[6] = { 0 };
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) {
        memset(mac, 0xAA, sizeof(mac));
    }
    snprintf(s_prov_ssid, sizeof(s_prov_ssid), "cam_%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_prov_pass, sizeof(s_prov_pass), "cfg%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static esp_err_t start_provisioning_ap(void)
{
    if (s_provisioning_active) return ESP_OK;
    wifi_manager_init();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG_PROV, "WiFi init failed");

    format_provisioning_ap_creds();

    wifi_config_t ap_config = { 0 };
    strncpy((char *)ap_config.ap.ssid, s_prov_ssid, sizeof(ap_config.ap.ssid) - 1);
    ap_config.ap.ssid_len = strlen(s_prov_ssid);
    strncpy((char *)ap_config.ap.password, s_prov_pass, sizeof(ap_config.ap.password) - 1);
    ap_config.ap.channel = 6;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_config.ap.pmf_cfg = (wifi_pmf_config_t){ .required = false };

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG_PROV, "WiFi mode AP failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG_PROV, "WiFi set AP config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG_PROV, "WiFi start AP failed");

    ESP_LOGW(TAG_PROV, "Provisioning AP SSID:%s PASS:%s", s_prov_ssid, s_prov_pass);
    s_provisioning_active = true;
    return ESP_OK;
}

static esp_err_t provision_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 512) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content too large");
        return ESP_OK;
    }
    char buf[513];
    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r <= 0) {
            return ESP_FAIL;
        }
        received += r;
    }
    buf[received] = '\0';

    char ssid[33] = { 0 };
    char pass[65] = { 0 };
    char token[97] = { 0 };
    char prov_key[65] = { 0 };
    char prov_secret[65] = { 0 };

    char *saveptr;
    for (char *kv = strtok_r(buf, "&\n\r", &saveptr); kv; kv = strtok_r(NULL, "&\n\r", &saveptr)) {
        if (strncmp(kv, "ssid=", 5) == 0) {
            strncpy(ssid, kv + 5, sizeof(ssid) - 1);
            url_decode_inplace(ssid);
        } else if (strncmp(kv, "password=", 9) == 0 || strncmp(kv, "pass=", 5) == 0) {
            strncpy(pass, kv + (kv[4] == '=' ? 5 : 9), sizeof(pass) - 1);
            url_decode_inplace(pass);
        } else if (strncmp(kv, "token=", 6) == 0) {
            strncpy(token, kv + 6, sizeof(token) - 1);
            url_decode_inplace(token);
        } else if (strncmp(kv, "token=", 6) == 0) {
            strncpy(token, kv + 6, sizeof(token) - 1);
            url_decode_inplace(token);
        } else if (strncmp(kv, "prov_key=", 9) == 0) {
            strncpy(prov_key, kv + 9, sizeof(prov_key) - 1);
            url_decode_inplace(prov_key);
        } else if (strncmp(kv, "prov_secret=", 12) == 0) {
            strncpy(prov_secret, kv + 12, sizeof(prov_secret) - 1);
            url_decode_inplace(prov_secret);
        }
    }

    app_config_t cfg;
    app_config_set_defaults(&cfg);
    strncpy(cfg.ssid, ssid, sizeof(cfg.ssid) - 1);
    strncpy(cfg.password, pass, sizeof(cfg.password) - 1);
    strncpy(cfg.token, token, sizeof(cfg.token) - 1);
    strncpy(cfg.prov_key, prov_key, sizeof(cfg.prov_key) - 1);
    strncpy(cfg.prov_secret, prov_secret, sizeof(cfg.prov_secret) - 1);

    esp_err_t err = app_config_save(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_PROV, "Provision save failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Save failed");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "OK, rebooting");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return ESP_OK;
}

static esp_err_t provision_get_handler(httpd_req_t *req)
{
    static const char html[] =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Camera Setup</title>"
        "<style>"
        "body{font-family:Arial,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:24px;}"
        ".card{max-width:420px;margin:0 auto;padding:24px;background:#111827;border:1px solid #1f2937;border-radius:12px;box-shadow:0 12px 40px rgba(0,0,0,0.35);}"
        "h1{font-size:20px;margin:0 0 8px;}p{margin:6px 0 12px;color:#94a3b8;}"
        "label{display:block;margin-top:12px;font-weight:600;}"
        "input{width:100%%;padding:10px;margin-top:6px;border-radius:8px;border:1px solid #1f2937;background:#0b1220;color:#e2e8f0;}"
        "button{margin-top:18px;width:100%%;padding:12px;border:none;border-radius:10px;background:#22c55e;color:#0b1220;font-weight:700;font-size:15px;cursor:pointer;}"
        "button:hover{background:#16a34a;}"
        ".hint{font-size:12px;color:#94a3b8;margin-top:4px;}"
        "</style></head><body>"
        "<div class=\"card\">"
        "<h1>Wi-Fi & Token</h1>"
        "<p>Connect to the local AP, enter your Wi-Fi and token, then press Save.</p>"
        "<form method=\"POST\" action=\"/provision\">"
        "<label>Wi-Fi SSID<input name=\"ssid\" required maxlength=\"32\" placeholder=\"MyWiFi\"></label>"
        "<label>Password<input name=\"password\" type=\"password\" minlength=\"8\" maxlength=\"64\" placeholder=\"Required for WPA2\"></label>"
        "<label>Token (ThingsBoard)<input name=\"token\" maxlength=\"96\" placeholder=\"Access token\"></label>"
        "<label>Prov. Key<input name=\"prov_key\" maxlength=\"64\" placeholder=\"ThingsBoard provision key\"></label>"
        "<label>Prov. Secret<input name=\"prov_secret\" maxlength=\"64\" placeholder=\"ThingsBoard provision secret\"></label>"
        "<div class=\"hint\">AP SSID: %s<br>AP Password: %s</div>"
        "<button type=\"submit\">Save & Reboot</button>"
        "</form></div></body></html>";
    char page[2048];
    int n = snprintf(page, sizeof(page), html, s_prov_ssid, s_prov_pass);
    if (n < 0 || n >= (int)sizeof(page)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Render failed");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page, n);
    return ESP_OK;
}

static esp_err_t provision_redirect_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, "redirect", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static httpd_handle_t start_provisioning_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    if (httpd_start(&s_prov_server, &config) == ESP_OK) {
        httpd_uri_t prov_get = {.uri = "/", .method = HTTP_GET, .handler = provision_get_handler, .user_ctx = NULL};
        httpd_uri_t prov_post = {.uri = "/provision", .method = HTTP_POST, .handler = provision_post_handler, .user_ctx = NULL};
        httpd_uri_t prov_redirect1 = {.uri = "/generate_204", .method = HTTP_GET, .handler = provision_redirect_handler, .user_ctx = NULL};
        httpd_uri_t prov_redirect2 = {.uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = provision_redirect_handler, .user_ctx = NULL};
        httpd_uri_t prov_redirect3 = {.uri = "/ncsi.txt", .method = HTTP_GET, .handler = provision_redirect_handler, .user_ctx = NULL};
        httpd_register_uri_handler(s_prov_server, &prov_get);
        httpd_register_uri_handler(s_prov_server, &prov_post);
        httpd_register_uri_handler(s_prov_server, &prov_redirect1);
        httpd_register_uri_handler(s_prov_server, &prov_redirect2);
        httpd_register_uri_handler(s_prov_server, &prov_redirect3);
        ESP_LOGW(TAG_PROV, "Provisioning HTTP server started on port %d", config.server_port);
    } else {
        ESP_LOGE(TAG_PROV, "Failed to start provisioning server");
    }
    return s_prov_server;
}

void provisioning_run(void)
{
    if (s_provisioning_active) {
        ESP_LOGW(TAG_PROV, "Provisioning already active");
        return;
    }
    ESP_LOGW(TAG_PROV, "Entering provisioning mode");
    if (start_provisioning_ap() != ESP_OK) {
        ESP_LOGE(TAG_PROV, "Provisioning AP start failed");
        return;
    }
    start_provisioning_http_server();
    bool led_on = true;
    while (true) {
        led_status_set_rgb(0, 0, led_on ? 48 : 0); // blink blue
        led_on = !led_on;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
